# K-line service design (draft)

K-lines (candlesticks) of every market, from the trades of the matching engine, and with them the market data that comes from the same trades: the 24-hour statistics (the ticker), the last price and the recent trades. It consists of two programs:

- **kline writer:** one process. It reads the trades, keeps the bars, tickers and recent trades of every market, and writes them to Redis, and the bars to a columnar database.
- **kline reader:** any number of processes, with no state of their own. They answer queries from Redis, and from Redis only.

There is no push of K-lines. A client gets the bars once from a query, and then keeps the last bar up to date itself, from the trades it already receives from the WebSocket service (section 7).

Status: **in design, not implemented**. Numbers marked "estimate" have not been measured.

---

## 1. Scope

**In scope**

- Bars of every market: open, high, low, close, volume, value and number of trades.
- Intervals: 1s; 1m, 3m, 5m, 15m, 30m; 1h, 2h, 4h, 6h, 12h, aligned to a time zone of whole hours; 1d, 1w and 1M in UTC.
- Queries of a range of bars, the last bar included, with the id of the last trade that is counted in them (`last_id`).
- History as far back as Redis keeps each interval (section 8). The database keeps every bar, for analysis and to fill Redis again; queries never read it.
- The ticker of every market: the last 24 hours, rolling, and the last price (section 4.6).
- The recent trades of every market, the last 100 (section 4.7).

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

Every `flush_interval` (1 s, say), for each market with dirty bars, the writer runs one Lua script with:

- the dirty bars, by stored interval;
- the `last_id` of the market.

One script changes all the keys of a market at once. They share a hash tag, which changes nothing on one primary, and would keep them in one slot of a Cluster:

```
k:{<market id>}:last_id          the id of the last trade counted
k:{<market id>}:1m               hash: start of the bar -> the bar
k:{<market id>}:15m ...
k:{<market id>}:ticker           the ticker (section 4.6)
k:{<market id>}:trades           list: the recent trades, newest first (section 4.7)
```

The script writes the bars, the ticker, the new recent trades and `last_id` only if the new `last_id` is greater than the stored one, and changes nothing otherwise. So all of a market is written together: a reader never sees bars, a ticker or recent trades that count a trade beyond `last_id`, nor the other way round. And a writer that is behind can't overwrite one that is ahead: a standby writer, or two writers, can run at the same time (section 4.8).

**Asynchronous, with `as_redis`.** The main thread also reads the trades and updates the bars: it must never wait for Redis, as one call at a time would take a round trip for each market (100 ms for 1000 markets at 0.1 ms), and a slow Redis would stop the trades. A flush is one batch on one connection (`as_redis_batch_send`): the scripts of the dirty markets (`EVALSHA`), then `WAIT 1 <ms>`, which answers once a replica has them all. The main thread goes on with the trades meanwhile:

- A market is clean only once its flush is answered and `WAIT` says a replica has it. A failed script, a timeout (done or not, nobody knows), a lost connection, or a `WAIT` with no replica: its markets stay dirty, and the next flush sends them again. A script sent twice is no harm: the second finds its `last_id` stored, and changes nothing.
- One flush at a time: the next waits for the answer of the one before. While Redis is slow, the trades still come, the dirty bars are changed in memory, and the next flush carries their latest state. What waits is bounded by the markets and intervals, not by the trades.
- Two flushes, or a writer and a standby, can't undo each other in any order: the script writes only a greater `last_id`.

After a flush is answered, the writer saves the place it has read the input to (the Kafka offset). It is only a place to start from: the place can be older than the bars, never ahead of them, and step 1 of section 4.2 skips what is counted already.

### 4.4 The columnar database

When a bar closes (a trade of a later bar comes, or its end has passed by `close_delay`), the writer adds it to a batch, and writes the batch to the database every few seconds, on a thread of its own (`nw_job`), not to hold up the trades.

The database is the archive of the bars, for analysis and to fill Redis again (section 4.8); readers never read it. The table is keyed by (market, interval, start). A bar can be written twice, after a restart; it is the same bar then, and the database keeps one copy: a ReplacingMergeTree in ClickHouse, or a merge from a staging table in Redshift.

### 4.5 Start

1. Read the markets and their precisions (`market.list`).
2. Read from Redis the `last_id` of each market and its last bars, as many as section 4.2 needs (the last bar of each stored interval).
3. Read the input from the saved place, or from an earlier one; trades already counted are skipped.

Redis keeps each stored interval for a limited time (section 8). The writer keeps in memory the last bar of each stored interval of each market, and the 1m bars of the last 24 hours (section 4.6), read from Redis at start.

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

- **From the 1m bars:** the writer keeps, for each market, the 1m bars of the last 24 hours in a ring of 1440 slots (1000 markets: 1.44 million slots, about 90 MB). The window is the 1440 whole minutes before the current one, and the current one: so it is between 24 hours and 24 hours and a minute long. Finer than that is not worth its cost.
- **When:** at every flush, for the markets with dirty bars; and at every new minute, for all markets, as the window moves on even with no trade (a bar of 24 hours ago leaves it). A ticker is a scan of 1440 slots: all markets at once are about 1.4 million slots a minute (estimate: well below a second of the thread).
- It goes to Redis in the script of its market (section 4.3).

### 4.7 Recent trades

For each market, the last 100 trades, newest first: id, time, price, amount, side of the taker. A new trade goes to the head of `k:{<market id>}:trades` in the script of the flush, and the list is cut to 100 (`LPUSH`, `LTRIM`). The trades skipped by step 1 of section 4.2 are skipped here too, so a trade is never in the list twice.

### 4.8 Failures

- **The writer stops:** bars stop changing, queries still answer, clients keep their last bar up to date from the trades. On restart it catches up from the saved place.
- **A standby writer:** it reads the same trades and runs the same script. While the first writer is ahead, its writes change nothing; if the first one stops, its writes take over, with no switch and no double count.
- **The Redis primary lost, a replica made primary:** `as_redis` connects again to the name of the primary, looked up on each connect (`nw_dns`), which the failover points to the new one. A write that the old primary took and had not copied is lost with it: replication is asynchronous. Every write the writer took as done had reached a replica (`WAIT`, section 4.3), and the rest is still dirty and sent again, so the new primary is missing nothing, unless the replica that answered `WAIT` is not the one made primary: then the writer checks `last_id` of every market after the switch, and a market behind is filled as when Redis is lost.
- **Redis lost:** the writer stops, fills Redis from the database with the bars that begin before 00:00 UTC of today, as far back as section 8 keeps them, clears `last_id`, and reads the trades again from the first one of today (a trade of an earlier day is skipped): the bars of today, closed or not, are counted again from the trades, so none is counted twice. Kafka (or the archive of the trades) must keep at least the trades of a day.
- **Bars made again:** clear the bars of a market (or all) and `last_id`, and read the trades again from the archive.

---

## 5. Threads of the writer

| Thread | What it does |
|---|---|
| Main | Reads the trades (Kafka), updates the bars, runs the flush timer and writes to Redis, with `as_redis`: never waits for Redis (section 4.3) |
| `nw_job` thread | Writes the closed bars to the columnar database |

One thread for the trades is enough: a trade updates five bars, with additions and comparisons on integers. Tens of thousands to hundreds of thousands of trades a second fit in one core (estimate).

---

## 6. The readers

Asynchronous too, with `as_redis`: a reader is a server of many small queries, each a call to Redis. On each worker thread of its `nw_hub`, a pool of a few connections to a replica, pipelined. A query waits for Redis without holding its thread, each call has a timeout, and a slow replica slows only its queries, which are answered with an error past the timeout, not every query of the thread.

### 6.1 A query

`kline.query(market, interval, start, end, limit, tz)`, `tz` for 2h to 12h only:

1. Pick the stored interval it is derived from (sections 3.2 and 3.3).
2. Read the bars of the range from Redis, and one bar more before it to fill a gap at the start; a range that begins before what Redis keeps of that interval is cut to it (section 8). With them, read `last_id` in the same call (one script, or a `MULTI` batch), so that the two agree. On a replica they agree too: a script is copied to the replicas as one transaction. A reader reads nothing else: a query costs one call to Redis, whatever its range.
3. Merge them into the bars of the interval asked for, and fill each gap with a bar of no trades: open = high = low = close = the close of the bar before, `v` = `m` = `n` = 0. A gap before the first trade of the market stays empty.
4. Reply with the bars and `last_id`.

### 6.2 Tickers and recent trades

- `ticker.query(market)`: the ticker of a market. `ticker.all()`: of every market; a reader reads them all once a second, in a pipeline, keeps them, and answers this one from memory, rather than reading a thousand keys for each query.
- `trades.query(market, limit)`: the newest `limit` trades, at most 100, with `last_id`. A client keeps the list up to date from the trades of the WebSocket service, adding those with an id greater than `last_id`, as for the bars (section 7).
- The ticker moves without trades (section 4.6): a client that shows it asks again every few seconds, or the WebSocket service polls the tickers once a second and pushes those that changed.

### 6.3 Caching

A closed bar never changes. A reader caches the closed bars it reads, and only the last bar of a query comes from Redis each time. The reply to a query whose range is closed can be cached by HTTP and a CDN.

---

## 7. Clients

The client builds the last bar from the trades of the WebSocket service:

1. Subscribe to the trades of the market, and keep them in a buffer.
2. Query the bars. The reply carries `last_id`.
3. Drop the buffered trades with an id not greater than `last_id`, and add the others to the bars, as the writer does (section 4.2); then keep adding the trades as they come.
4. When the time of the server passes the end of the last bar with no trade, start a bar of no trades. Bars begin by the time of the server, not of the client: the client keeps the offset between the two.
5. After a reconnect, query the last bars again and start over from step 1: trades missed while disconnected can't be added.

This needs every trade in the trade channel. If the WebSocket service merges trades to send less, a merged message must carry the high, the low, the volume, the value and the count of what it merges, and the id of its last trade, not just the last trade.

---

## 8. Sizes

Readers read Redis only, so what Redis keeps of a stored interval is how far back it and the intervals merged from it can be queried: 3m and 5m as far as 1m, 30m as 15m, 2h to 12h as 1h, 1w and 1M as 1d. Redis keeps (estimate, to be set by use):

| Interval | Kept in Redis, so queried back to | Bars, 1000 markets |
|---|---|---|
| 1s | 6 hours | up to 21.6 million, fewer for quiet markets |
| 1m | 7 days | up to 10 million |
| 15m | 90 days | 8.6 million |
| 1h | 1 year | 8.8 million |
| 1d UTC | for ever | 0.37 million a year |

At about 100 bytes a bar in a Redis hash, that is a few GB (estimate). Bars of no trade are not stored, and most markets are quiet most of the time.

The database keeps every closed bar of every stored interval but 1s, for ever: for 1000 markets, about 36 GB a year at 64 bytes a bar before compression, most of it the 1m bars (estimate).

---

## 9. To be decided

- The 1s interval: whether it is worth its size, or only kept for a few markets.
- Where the trades are archived for making bars again: the database, or object storage.
- `flush_interval` and `close_delay`.
- How many recent trades a market keeps (100 above).
- How far back Redis keeps each interval: it is how far back clients can see it.
- A Redis Cluster, if what Redis keeps outgrows one instance: `as_redis` would have to follow its redirections, with a pool for each node.
