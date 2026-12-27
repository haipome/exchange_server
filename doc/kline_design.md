# K-line service design

K-lines (candlesticks) of every market, from the trades of the matching engine, and with them the market data that comes from the same trades: the 24-hour statistics (the ticker), the last price and the recent trades. It consists of two programs:

- **kline writer:** one process. It reads the trades, keeps the bars, tickers and recent trades of every market, and writes them to Redis (*not yet:* and the bars to a columnar database).
- **kline reader:** any number of processes, with no state of their own. They answer queries from Redis, and from Redis only.

The writer also pushes the tickers of all markets, right after each second (section 4.6). There is no push of K-lines. A client gets the bars once from a query, and then keeps the last bar up to date itself, from the trades it already receives from the WebSocket service (section 7).

Status: the writer (`klinewriter/`) and the reader (`klinereader/`) are **implemented**, without what is marked *not yet*: the columnar database. Numbers marked "estimate" have not been measured.

---

## 1. Scope

**In scope**

- Bars of every market: open, high, low, close, volume, value and number of trades.
- Intervals: 1s; 1m, 3m, 5m, 15m, 30m; 1h, 2h, 4h, 6h, 12h, aligned to a time zone of whole hours; 1d, 1w and 1M in UTC.
- Queries of a range of bars, the last bar included, with the id of the last trade that is counted in them (`last_id`).
- History as far back as Redis keeps each interval (section 8). *Not yet:* a database that keeps every bar, for analysis and to fill Redis again; queries never read it.
- The ticker of every market: the last 24 hours, rolling, and the last price (section 4.6).
- The recent trades of every market, the last 1000 (section 4.7).

**Out of scope**

- Pushing bars: clients build the last bar from the trades (section 7).
- Index prices, aggregates over several markets, statistics of users (volumes by user, for tiers of fees).
- The best bid and ask: they come from the depth of the engine, not from trades.

---

## 2. Overall structure

```
matching engine ── trades ──▶ Kafka ──▶ kline writer (one thread: a trade updates the bars of its market)
                                             │ bars and last_id, every flush_interval
                                             ├──────────────────────────────▶ Redis primary (recent bars)
                                             │ the tickers of all markets, each second
                                             ├──────────────────────────────▶ WebSocket service (accessws)
                                             │ closed bars, in batches
                                             └──────────────────────────────▶ columnar database (archive, not queried)

clients ◀── bars and last_id ── gateway ◀── kline readers (no state) ◀── Redis replicas only
clients ◀── trades ──────────── WebSocket service (doc/websocket_design.md)
```

The matching engine sends its trades to Kafka, topic `trades` (see `matchengine/README.md`), keyed by market: the trades of a market are in one partition, in the order of their ids.

**Redis: one primary, with replicas, not a Cluster.** What Redis keeps is a few GB (section 8), which one instance holds. The writer writes the primary, the readers read the replicas, and Sentinel (or the cloud's own failover) makes a replica the primary when the primary is lost (section 4.8). Both talk to Redis with asnw's `as_redis`, asynchronously (sections 4.3 and 6), which connects to one server and does not follow the redirections of a Cluster. The keys still carry a hash tag (section 4.3), so that a Cluster stays possible later, with a client that follows them.

**The trades are the only source.** The bars are derived from them, and can be made again from them at any time: after a bug, for a new interval, or on a new machine. So the trades must be kept for as long as the bars may have to be made again, longer than the retention of the Kafka topic: in the columnar database the history writer fills (`doc/history_design.md`).

---

## 3. Data

### 3.1 A bar

| Field | Meaning |
|---|---|
| `t` | Start of the bar, in seconds since the epoch |
| `o`, `h`, `l`, `c` | Open, high, low, close: prices, with the `price_prec` of the market |
| `v` | Volume: the sum of the trade amounts, in the stock |
| `m` | Value: the sum of the trade values, in the money |
| `n` | Number of trades |

Numbers are int64 fixed-point (`sdec`) with the precision of the market, as in the engine. The sums `v` and `m` are kept as `__int128`: an order is limited to 10^18 at the precision of its asset, but the value of a month of a busy market is not (10^18 is 10 billion at precision 8). They are written as decimal strings.

In Redis and in the replies a bar is a JSON array: `[t, "o", "h", "l", "c", "v", "m", n]`. The precision comes with the numbers of the trades: the writer needs no list of the markets.

A bar exists only if its market had trades in it. A gap is filled when bars are read (section 6.1).

### 3.2 Stored and derived intervals

The writer stores a few intervals, the readers derive the others from them:

| Stored | Derived from it when read |
|---|---|
| 1s | — |
| 1m | 3m, 5m |
| 15m | 30m |
| 1h | 2h, 4h, 6h, 12h, in the time zone of the query |
| 1d UTC | 1w UTC (weeks begin on Monday), 1M UTC (calendar months) |

Every stored interval is updated by every trade (section 4.2): it costs a few comparisons and additions each, and the readers merge few bars.

### 3.3 Time zones

Only what is simple to keep right:

- **A time zone is a fixed offset of whole hours**, from `-12:00` to `+14:00` (`tz`, UTC if none): no names of the time zone database, no daylight saving time, no offsets such as `+05:30`. A client with daylight saving time sends its offset of the day.
- **It moves only the bars of 2h to 12h.** A bar of 1h or less begins at the same instant in every such time zone. A bar of 2h to 12h begins at a multiple of its length from midnight of the time zone: a 6h bar of `+08:00` begins at 00:00, 06:00, ... there, at 16:00, 22:00, ... UTC, where a 6h bar of UTC begins at 00:00, 06:00, ... (a 4h bar of `+08:00` is the same as of UTC, as 8 is a multiple of 4). It is merged from the 1h bars, at most 12 of them.
- **Days, weeks and months are of UTC only**: a day begins at 00:00 UTC, a week on Monday, a month on the 1st. They are stored (1d) or merged from the stored days (1w, 1M), and need no time zone. This is on purpose: everyone sees the same long-term bars, so the close of a day, the candle of a week or the high of a month is one number for every user, in every chart, report and discussion.

---

## 4. The writer

### 4.1 The order of the trades, and `last_id`

Trade ids come from one counter of the engine, shared by its writer threads. **Within a market they increase**: a market has one writer thread, which makes its trades one after the other, and the output keeps their order. **Across markets they do not**: two writer threads interleave in the output. So the writer keeps, for each market, the id of the last trade it has counted, `last_id`, and counts a trade only if its id is greater than the `last_id` of its market. This makes reading a trade twice harmless: after a restart, or when the input is read again from an earlier place.

### 4.2 A trade

1. If its id is not greater than the `last_id` of its market, skip it.
2. For each stored interval: find the bar of the trade's time, start it if there is none (open = high = low = close = the price), and add the trade: high and low, close, `v`, `m`, `n`.
3. Set `last_id` of the market to the trade's id, and mark the changed bars as dirty.

Trade times come from the clock of the engine, which can step back a little (an NTP correction). A trade whose time falls before the start of the last bar of its market goes into that last bar, so that a bar never changes once a later one has started.

### 4.3 Writing to Redis

Every `flush_interval` (1 s), for each market that has new trades or another ticker than before, the writer runs one Lua script with:

- the dirty bars, by stored interval;
- the ticker (section 4.6), and the new recent trades (section 4.7);
- the `last_id` of the market.

One script changes all of a market at once. Its keys share a hash tag, which changes nothing on one primary, and would keep them in one slot of a Cluster (the tickers, which are of all markets, would have to be split then):

```
k:{<market id>}:last_id          the id of the last trade counted
k:{<market id>}:1s               sorted set: the bars, scored by their start
k:{<market id>}:1m ...
k:{<market id>}:trades           list: the recent trades, newest first (section 4.7)
k:tickers                        hash: market id -> its ticker (section 4.6)
```

**A sorted set, not a hash,** which would only find a bar by its exact start. Two things need more: the last bar before a time, however long ago it was, whose close fills a gap (section 6.1); and to drop the bars that are older than an interval is kept. Each is one command on a sorted set. A bar is replaced by removing the one with its score and adding the new one. It takes a quarter more memory than a hash (measured: 185 and 147 bytes a bar, for a day of 1m bars).

**`last_id` is checked.** The script is given the `last_id` that the write before left, and the new one:

- What is stored is the one before: it writes the bars, the ticker, the new recent trades, and `last_id`. So all of a market is written together: a reader never sees bars, a ticker or recent trades that count a trade beyond `last_id`, nor the other way round.
- It is the new one: the write was done already, and its answer was lost. Nothing is changed.
- It is another: a second writer runs, or Redis has lost writes. What the writer has in memory is not what is there: it ends, and at its next start goes on from what Redis has.

**Asynchronous, with `as_redis`.** The main thread also reads the trades and updates the bars: it must never wait for Redis, as one call at a time would take a round trip for each market (100 ms for 1000 markets at 0.1 ms), and a slow Redis would stop the trades. A flush is one batch on one connection (`as_redis_batch_send`), with the script of each market that has changed. The main thread goes on with the trades meanwhile:

- One flush at a time: the next waits for the answer of the one before. While Redis is slow, the trades still come, the bars are changed in memory, and the next flush carries their latest state.
- A flush that failed, or has no answer (done or not, nobody knows), is sent again as it is, until it is done.
- What waits is bounded by the markets and intervals, not by the trades, but for bars that closed: when the writer catches up with a long time, there may be many. At 50,000 of them it reads Kafka no further, until the flush under way is answered.

**The place in Kafka is acked late.** Redis can lose what it has taken: a restart loses what was not on its disk yet, and a replica that is made primary may not have had it, as replication is asynchronous. The trades of it must then still come from Kafka. So the place of a flush is acked only `ack_delay` (120 s) after it was answered. It costs nothing: what is read twice is passed over by its id (section 4.1). The loss is found in time, as every market is written at least once a minute, changed or not, and each write checks `last_id`.

### 4.4 The columnar database

*Not yet.* Until it is there, Redis has the only copy of the bars that are older than the trades in Kafka.

When a bar closes (a trade of a later bar comes, or its end has passed by `close_delay`), the writer adds it to a batch, and writes the batch to the database every few seconds, on a thread of its own (`nw_job`), not to hold up the trades.

The database is the archive of the bars, for analysis and to fill Redis again (section 4.8); readers never read it. The table is keyed by (market, interval, start). A bar can be written twice, after a restart; it is the same bar then, and the database keeps one copy: a ReplacingMergeTree in ClickHouse, or a merge from a staging table in Redshift.

### 4.5 Start

1. Read from Redis the markets there are (those with a ticker), and of each its `last_id`, the last bar of each stored interval, and for the ticker the 1s bars of the last 24 hours, with the price before them (section 4.6).
2. Read the trades from the place the group has acked; those already counted are skipped. A group that has acked nothing begins with the oldest trade.

A market that is new begins with its first trade. Redis keeps each stored interval for a limited time (section 8): with a new bar, the script drops those that are too old, but for the last of them. Its close is the price until the next bar, however long after it that is: for the bars of no trades that a reader fills in, and for the `open` of the ticker.

### 4.6 The ticker

For each market, over the last 24 hours, rolling:

| Field | Meaning |
|---|---|
| `open` | The price 24 hours ago: the close of the last bar before the window, or the open of the first one in it |
| `high`, `low` | Of the bars in the window |
| `last` | The price of the last trade; it stays when 24 hours pass with no trade |
| `v`, `m`, `n` | Volume, value and number of trades in the window |
| `change` | `last / open - 1`, with 8 decimals |
| `last_id` | The id of the last trade counted, as for the bars |

- **To the second:** the window is the 86400 whole seconds before the current one, and what the current one has so far. The writer keeps, for each market, a bar of each second of the last 24 hours that had a trade. When a second has passed, the window moves on, and the bars that have left it are taken out, also of a market that has no new trade.
- **What it costs:** nothing is a look at all the bars. Volume, value and count are sums that a bar is added to when it comes, and taken off when it leaves. For the highest and the lowest price there is a queue each, of the prices that are or will become the highest: a new price removes those before it that are not higher, as it stays longer; the first is the highest of all (`kw_window.c`). Measured, 1000 markets with 20,000 trades a second, and a bar of each leaving in every second: 0.06 of a core for all the writer does.
- **Memory:** a bar is 144 bytes, about 170 with the queues and the room to grow (measured). A market with a trade in every second of the day takes 15 MB, up to twice that while its arrays grow; most markets have trades in few of the seconds.
- **After a restart** the writer reads the 1s bars of the last 24 hours back from Redis, of a few markets at a time, and the window is right to the second at once. The price at its start may be of a bar that Redis no longer has as 1s: it comes from the 1m bars.
- **Pushed right after the second:** the ticks of the writer follow the clock, not its start: one comes 20 ms after each whole second (`TICK_DELAY`), by when the last trades of the second before have arrived. It makes the tickers that have changed, pushes all of them, and then writes to Redis, which takes longer. Measured: the push of 1000 tickers is with its receiver 24 ms after the second; from a trade to the ticker at a WebSocket client it takes 0.5 s on average and 1 s at most, as the trade waits for the end of its second, and none missed the push of its second.
- **All tickers, each time** (`CMD_TICKER_NOTIFY`, a JSON array, on the port `ticker_notify`; about 200 KB for 1000 markets): who gets them replaces what it has. There is no order to keep, nothing to ask for after a gap, and a new connection gets them at once. The receiver, accessws, finds out what has changed, and sends its clients only that.
- It goes to Redis in the script of its market (section 4.3), into one hash of all markets, which a reader reads whole for all tickers.

### 4.7 Recent trades

For each market, the last `trades_max` trades (1000), newest first: id, time, price, amount, side of the taker. A new trade goes to the head of `k:{<market id>}:trades` in the script of the flush, and the list is cut to `trades_max` (`LPUSH`, `LTRIM`). The trades skipped by step 1 of section 4.2 are skipped here too, so a trade is never in the list twice.

### 4.8 Failures

- **The writer stops:** bars stop changing, queries still answer, clients keep their last bar up to date from the trades. On restart it catches up from the acked place.
- **Redis is away for a while:** the writer sends its flush again until it is taken, and counts the trades meanwhile.
- **Redis has lost its last writes** (a restart, a replica made primary): `last_id` is not what the writer left. It ends, is started again (by systemd, say), loads what Redis has, and counts the missing trades again, which are not acked yet (section 4.3). `as_redis` connects to the name of the primary, looked up on each connect (`nw_dns`), which the failover points to the new one.
- **Redis is read only,** as another has become the primary while the connection stayed: the writer ends too. The connection is good, so the name is not looked up again before the next start.
- **A second writer:** the one that comes second finds a `last_id` that is not its own, and ends. A standby has to be started, not to run along.
- **Redis lost, with all it has:** *not yet* more than this: delete what is left, give the writer a new group, and it counts again all trades that Kafka still has. Older bars are gone, unless Redis was backed up. With the columnar database: the writer stops, fills Redis from the database with the bars that begin before 00:00 UTC of today, as far back as section 8 keeps them, clears `last_id`, and reads the trades again from the first one of today.

---

## 5. Threads of the writer

| Thread | What it does |
|---|---|
| Main | Reads the trades (Kafka) and updates the bars; each second pushes the tickers (`rpc_svr`) and writes to Redis, with `as_redis`: never waits for Redis (section 4.3) |
| `nw_job` thread (*not yet*) | Writes the closed bars to the columnar database |

One thread for the trades is enough: a trade updates five bars, with additions and comparisons on integers. Measured: a million trades take 1.5 s of a core, most of it to parse them.

---

## 6. The readers

Asynchronous too, with `as_redis`: a reader is a server of many small queries, each a call to Redis. On each worker thread of its `nw_hub`, a pool of a few connections to a replica, pipelined. A query waits for Redis without holding its thread, each call has a timeout, and a slow replica slows only its queries, which are answered with an error past the timeout, not every query of the thread.

### 6.1 A query

`kline.query(market, interval, end_time, limit, tz)`: `limit` bars, the last of which begins before `end_time`, or is that of now. A chart asks like this: first for the newest bars, then, as it is moved back, for those before the first it has. `tz` for 2h to 12h only.

1. Pick the stored interval it is derived from (sections 3.2 and 3.3), and go back `limit` bars from the last one.
2. Read, in one `MULTI`, so that they agree: `last_id`, the last stored bar before the range, and the stored bars in it. On a replica they agree too: a script is copied to the replicas as one transaction. A query costs one round trip to Redis, whatever its range.
3. Merge them into the bars of the interval asked for (but leave out one at the old end of what Redis keeps, of which only a part is there still), and fill each gap with a bar of no trades: open = high = low = close = the close of the bar before, `v` = `m` = `n` = 0. A gap before the first trade of the market stays empty.
4. Reply with the bars and `last_id`.

### 6.2 Tickers and recent trades

- `ticker.query(market)`: the ticker of a market. `ticker.list()`: of every market, one hash read whole. Both are answered from memory for a second (section 6.3).
- `trade.query(market, limit)`: the newest `limit` trades, at most 1000 (`trades_max` of the reader), with `last_id`. A client keeps the list up to date from the trades of the WebSocket service, adding those with an id greater than `last_id`, as for the bars (section 7).
- The ticker moves without trades (section 4.6): a client that shows it gets it from the WebSocket service, or asks again every few seconds. What a query gives is older than what is pushed: by up to a second in Redis, and one in the reader.

### 6.3 Caching

**The tickers** are kept for `ticker_cache` (1 s): everybody asks for the same, and the writer makes them anew once a second. Each worker thread has all of them, read whole by the first query that finds them older. The queries that come while they are read wait for that one answer, so Redis is asked once by each thread in a second, however many ask.

**The results of `kline.query`** are kept for `kline_cache` (1 s), each worker thread its own. Most of the work of a query is to parse the stored bars, to merge them (1,500 for 300 bars of 5m) and to write them as JSON, and most queries are for the last bars of a few markets: so what is kept is the text of the result. It is known by the market, the interval and its first and last bar, not by `end_time`: clients that ask at another time for the same bars share it. The queries that come while it is read wait for the one answer. There is no limit of memory: a result goes after `kline_cache`, so what is kept is what was asked for in that time.

There is one rule for all bars. That a closed bar never changes is not used: who goes back in time asks for a range that few others ask for.

One thread, 1 core, Redis on the same machine (300 bars): 0.2 ms of CPU for 1m, 0.7 for 5m, 1.5 for 12h when they are read, and 0.02 for each when they are kept.

---

## 7. Clients

The client builds the last bar from the trades of the WebSocket service:

1. Subscribe to the trades of the market, and keep them in a buffer.
2. Query the bars. The reply carries `last_id`.
3. Drop the buffered trades with an id not greater than `last_id`, and add the others to the bars, as the writer does (section 4.2); then keep adding the trades as they come.
4. When the time of the server passes the end of the last bar with no trade, start a bar of no trades. Bars begin by the time of the server, not of the client: the client keeps the offset between the two, from `server.time` of the WebSocket service.
5. After a reconnect, query the last bars again and start over from step 1: trades missed while disconnected can't be added.

This needs every trade in the trade channel. If the WebSocket service merges trades to send less, a merged message must carry the high, the low, the volume, the value and the count of what it merges, and the id of its last trade, not just the last trade.

---

## 8. Sizes

Readers read Redis only, so what Redis keeps of a stored interval is how far back it and the intervals merged from it can be queried: 3m and 5m as far as 1m, 30m as 15m, 2h to 12h as 1h, 1w and 1M as 1d. Redis keeps (estimate, to be set by use):

| Interval | Kept in Redis, so queried back to | Bars, 1000 markets |
|---|---|---|
| 1s | 1 day | up to 86.4 million, far fewer as most markets are quiet |
| 1m | 7 days | up to 10 million |
| 15m | 90 days | 8.6 million |
| 1h | 1 year | 8.8 million |
| 1d UTC | for ever | 0.37 million a year |

At about 200 bytes a bar in a sorted set (measured), that is up to 6 GB without the 1s bars, if every market has a trade in every minute. The 1s bars of a market take up to 17 MB, if it has a trade in every second: 1.7 GB for 1000 markets that have one in every tenth second on average (estimate). Bars of no trade are not stored, and most markets are quiet most of the time. The last 1000 trades of a market take 90 KB (measured), 90 MB for 1000 markets.

The database keeps every closed bar of every stored interval but 1s, for ever: for 1000 markets, about 36 GB a year at 64 bytes a bar before compression, most of it the 1m bars (estimate).

---

## 9. To be decided

- Where the trades are archived for making bars again: the database, or object storage.
- How far back Redis keeps each interval: it is how far back clients can see it.
- A Redis Cluster, if what Redis keeps outgrows one instance: `as_redis` would have to follow its redirections, with a pool for each node.
