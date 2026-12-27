# klinereader

Answers the queries of market data that comes from trades: bars (K-lines), the 24-hour ticker, the last trades, from the Redis that [`klinewriter`](../klinewriter/README.md) writes, and from nothing else. The design is in [`doc/kline_design.md`](../doc/kline_design.md). It has no state: any number of them may run, on replicas of Redis.

## Build and run

Needs libev and hiredis (`apt-get install libev-dev libhiredis-dev`).

```
make                                # builds ../asnw and ../utils first; SAN=1 or TSAN=1 for the sanitizers
./klinereader config.json
```

## rpc

The protocol of the matching engine: the body of a request is a JSON array, the reply `{"error", "result", "id"}`. [`accesshttp`](../accesshttp/README.md) has the methods.

| Method | Command | Parameters | Result |
|---|---|---|---|
| `kline.query` | 501 | `market_id, interval, end_time, limit[, tz]` | `{"last_id", "bars": [bar, ...]}`, the oldest first |
| `ticker.query` | 502 | `market_id` | A ticker, `null` for a market with no trade |
| `ticker.list` | 503 | — | The tickers of all markets |
| `trade.query` | 504 | `market_id, limit` | `{"last_id", "trades": [trade, ...]}`, the newest first, `trades_max` at most |

- **`kline.query`** gives `limit` bars (1 to 1000), the last of which begins before `end_time` (seconds since the epoch, 0 for now). For the bars before those, ask again with the start of the first one as `end_time`.
- `interval`: `1s`, `1m`, `3m`, `5m`, `15m`, `30m`, `1h`, `2h`, `4h`, `6h`, `12h`, `1d`, `1w`, `1M`. `tz` is a time zone, in whole hours east of UTC (-12 to 14): it moves the bars of 2h to 12h, which begin at a multiple of their length from its midnight. Days, weeks (from Monday) and months are always of UTC.
- **A bar** is `[start, "open", "high", "low", "close", "volume", "value", count]`: volume in stock, value in money, count of trades. A time with no trade has a bar with the last price and no volume; before the first trade of a market, and before what Redis keeps, there are none, so there can be fewer than `limit`.
- How far back: `1s` a day, `1m` to `5m` 7 days, `15m` and `30m` 90 days, `1h` to `12h` a year, days and longer all there is.
- **A ticker:** `market_id, open, high, low, last, change, volume, value, count, last_id`, of the last 24 hours. `open` is the price 24 hours ago, `change` is `last / open - 1`. It follows the trades each second; what is older than 24 hours leaves it second by second. The reader keeps the tickers for `ticker_cache`, so one can be up to 2 seconds old, with the second between two writes.
- **A trade:** `id, time, side, price, amount`; the side is the taker's, 1 ask, 2 bid.
- **What was asked for is kept** for `kline_cache`: the same bars asked for again in that time come from the reader. So the last bar can be up to 2 seconds old, with the second between two writes. `last_id` and the bars always agree.
- `last_id` is the id of the last trade that is counted: a client that gets the trades as they come adds those with a greater id by itself.

Errors: 1 invalid argument; 3 service unavailable (Redis is away, or too many queries wait for it); 5 service timeout; 2 internal error. Any of them can be asked again.

On 4 cores with everything on them, over HTTP: 17,000 queries of 100 bars a second, 1,700 of 1000 bars, all of them read from Redis (one that is kept takes about a tenth of the CPU or less), 130,000 tickers, 16,000 lists of 1000 tickers.

## Config

| Key | |
|---|---|
| `log` | As the engine's; see "Logs" |
| `svr` | As the engine's; `thread_count` at least 1 |
| `redis.host`, `port`, `password`, `db` | A replica, or the primary |
| `redis.pool_size` | Connections of each thread, default 2 |
| `redis.max_pending` | Queries of a thread that may wait, default 100000: more are refused |
| `trades_max` | The last trades of a market that a query may ask for, default 1000. There are as many as the writer keeps (its `trades_max`) |
| `kline_cache` | Seconds that the bars of a query are kept, before Redis is asked for them again, default 1; 0: asked again for each query, but for those that come while it is asked. There is no limit of memory: 1000 bars are 90 KB, for each range that was asked for in that time |
| `ticker_cache` | Seconds that the tickers are kept, before Redis is asked for them again, default 1; 0: asked again for each query, but for those that come while it is asked |
| `redis.timeout` | Seconds a query may take, default 5: set it to less than its caller waits, 2 say |

The test is that of [`klinewriter`](../klinewriter/README.md).

## Logs

The levels are those of the engine (`matchengine/README.md`); `log.levels` sets them.

| Level | What |
|------|------|
| `error`, `fatal` | Redis away, a query that failed or took too long, with its command |
| `warn` | A query that took 0.1 s or more, the wait for a connection included; queries refused, as Redis is away or too many wait for it: a line a second at most, with how many |
| `info` | The start, with the config, and the stop; connections |
| `debug` | Each query, with its command and time; each request refused, with the reason |
| `trace` | Each request as it comes |
