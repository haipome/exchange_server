# accessws

To clients over WebSocket, as it comes: the depth, the trades and the tickers of the markets; and to a user its own balances, finished orders and trades. The design is in [`doc/websocket_design.md`](../doc/websocket_design.md). Any number of them may run, each on its own.

## Build and run

Needs libev, librdkafka, zlib and libcurl (`apt-get install libev-dev librdkafka-dev zlib1g-dev libcurl4-openssl-dev`).

```
make                                # builds ../asnw and ../utils first; SAN=1 or TSAN=1 for the sanitizers
./accessws config.json
```

It gets the depth and the balances from the matching engine, the trades and orders from Kafka and the tickers from [`klinewriter`](../klinewriter/README.md). It listens once it has the markets of the engine; without the K-line writer there are no tickers, or those it pushed last, and the rest works. **Markets that are added to the engine need a restart of accessws too** (the log says so). There is no TLS: put a reverse proxy in front.

## Protocol

Text messages of JSON. A request, and its reply:

```
{"id": 1, "method": "depth.subscribe", "params": [1, 20, "0.1"]}
{"error": null, "result": "success", "id": 1}
```

| Method | Parameters | |
|---|---|---|
| `depth.subscribe`, `depth.unsubscribe` | `market_id, levels, step` | `levels` of each side: 10, 20 or 50, or what `depth_levels` of the config has; `step` is `"0"` for the depth as it is, or one of the `depth_steps` of the market (`market.list` of the engine) |
| `trade.subscribe`, `trade.unsubscribe` | `market_id, ...` | One market or several |
| `ticker.subscribe`, `ticker.unsubscribe` | `[market_id, ...]` | One market or several; none: all markets, as one topic |
| `server.auth` | `token` | Who the client is; see below |
| `asset.subscribe`, `asset.unsubscribe` | — | Of the user |
| `order.subscribe`, `order.unsubscribe` | — | Of the user |
| `trade.subscribe_user`, `trade.unsubscribe_user` | — | Of the user |
| `server.ping` | — | `"pong"` |
| `server.time` | — | The time of the server, seconds since the epoch with decimals: for the start of the bars that a client makes |

A connection can be on many topics, by one request or several; each request does all it names, or nothing; it may name `max_subscriptions` at most, and one that is named twice counts once. What is pushed is a message for each market, but for the tickers of all, which come together.

Errors: 1 invalid argument, 2 internal error, 3 service unavailable, 4 method not found, 5 service timeout, 6 authentication required, 7 authentication failed, 8 service busy (a token is being checked already), 9 too many subscriptions. A message that is not JSON closes the connection (1007), and so does a binary one (1003).

What is pushed has a `method`, and `id` null.

### Of the markets

**The depth:** at once the whole of it, the best `levels` of each side, then what changes, at most once in `depth_interval_ms` of the engine:

```
{"id": null, "method": "depth.notify", "params": [1, 20, "0.1", {"full": true, "version": 105, "time": …, "asks": [["100.5", "2"], …], "bids": […]}]}
{"id": null, "method": "depth.notify", "params": [1, 20, "0.1", {"full": false, "version": 108, "time": …, "prev_version": 105, "asks": [["100.5", "2.1"], ["100.9", "0"]], "bids": []}]}
```

- `full`: true: put it in place of what you have. False: set the amount of each price; the amount `"0"` takes the price away.
- `prev_version` is the `version` you have. If it ever is not, subscribe again, which brings the whole depth. It also comes by itself: when it is shorter than what has changed, and after `depth_full_interval` (60 s) with the next change, so that a client that has made a mistake is right again.

**The trades:** every trade, those of `trades_interval` (0.1 s) in one message, the oldest first:

```
{"id": null, "method": "trade.notify", "params": [1, [{"id": 7, "time": …, "side": 2, "price": "100.5", "amount": "0.1"}, …]]}
```

For those before: subscribe first, then ask `trade.query`, or `kline.query` for bars, and go on with the trades whose `id` is above its `last_id`.

**The tickers:** at once those of the topic, then right after each second those that have changed, as `ticker.query` has them:

```
{"id": null, "method": "ticker.notify", "params": [[{"market_id": 1, "last": "100.5", …}, …]]}
```

### Of a user

`server.auth` has the web site check the token, once:

```
GET <auth_url>
Authorization: <token>

{"code": 0, "message": "", "data": {"user_id": 1001}}
```

A `code` other than 0 is a token that is not good (error 7). The client stays that user until it disconnects, or sends another token; if that is of another user, it is off the channels of the first.

**Only what is new is pushed.** What is there already comes from HTTP: subscribe first, then ask `asset.query`, `order.pending`, `order.finished`, `trade.query_user`, then go on with what is pushed.

**`asset.notify`:** the balances that have changed, with what they are now, frozen and unfrozen too. Up to `balance_notify_interval_ms` of the engine (1 s) late. The same may come twice.

```
{"id": null, "method": "asset.notify", "params": [{"asset_id": 2, "asset": "USDT", "available": "90.00000000", "frozen": "10.00000000"}]}
```

**`order.notify`:** an order that has ended, and had a trade, with the fields of `order.finished`. An order that is placed, or cancelled with no trade, is not told: who did it has the reply. An order that is filled in part and still in the book: add up its trades, by `order_id`.

**`trade.notify_user`:** each trade of the user, with the fields of `trade.query_user`. A trade of a user with itself comes twice, once for each side.

### What to count on

A client that reads too slowly is closed, and has to connect and subscribe again: none ever misses a message in silence. Send something, or answer the pings, at least once in `idle_timeout`; browsers do.

**When accessws stops** (`SIGTERM`), each client gets a close frame with the code 1001, going away: connect again, to any other instance, after a moment at random, as all clients are told at the same time. 1011 is that messages for it were lost inside accessws: connect again, and begin anew. No close frame at all (1006) is a fault of the network, or a client that read too slowly.

## Config

| Key | |
|---|---|
| `log` | As the engine's; see "Logs" |
| `svr` | `bind`, `thread_count` (at least 1), `max_message_size` (of a request), `buf_limit` (× `max_message_size`, or × 8192 if that is more, is what may wait for a client before it is closed), `idle_timeout`, `ping_interval`, `origin`, `deflate`, `deflate_level`, `deflate_min_size`, `queue_limit` …: see `ut_config.h` and `nw_ws_svr.h` |
| `matchengine`, `depth_notify` | The rpc port of the engine, and the one that tells of new depth and of changed balances. `matchengine.pool_size` is of the main thread, for the depth; each worker thread has one more connection, for the balances |
| `ticker_notify` | The port of the K-line writer that pushes the tickers. `max_pkg_size` has to hold all of them, about 200 bytes for each market |
| `kafka.brokers`, `kafka.config` | Required; more properties of librdkafka |
| `auth_url` | Of the web site, to check a token; without it nobody can log in |
| `auth_timeout`, `auth_connections` | Seconds, default 5; connections of each worker thread to the web site, default 32: when accessws was restarted, all users come at once, and those that wait too long get error 5 |
| `depth_levels` | The numbers of levels of a side that a client may choose from: 8 at most, from few to many, each 1 to 1000; default `[10, 20, 50]`. The engine is asked once for all of them, for the most |
| `depth_full_interval` | Seconds after which the whole depth is sent again, with the next change, to those who have it already; default 60, 0 for never |
| `trades_interval` | Seconds that trades and orders are gathered, default 0.1 |
| `max_subscriptions` | Of a connection, default 100 |

On 4 cores with everything on them: 10,000 clients on the depth of a market, 50,000 messages a second, take 0.4 of a core; half of the messages are there 20 ms after the engine made the depth, 99% after 43 ms, the client that counts them included. A message is 500 bytes compressed. 10,000 users who all trade (20,000 orders and cancels a second), each on its three channels: 27,000 messages a second, 0.3 of a core, and no more than 0.02 of a core of the engine.

## Test

```
python3 ../test/ws_test.py ../matchengine/matchengine ../klinewriter/klinewriter ../klinereader/klinereader ../accesshttp/accesshttp ./accessws ../test/me_bench
```

All of it with real programs, a real Kafka (as for `me_test.py`) and a Redis of its own. Clients come and go under load; the depth that each builds from the updates has to be that of the engine, the trades all those in Kafka, once and in order, and the last bar built from them that of the K-line reader; and what a user gets, its balances in the engine, and its orders and trades in Kafka. The web site is made up by the test. Then the engine is killed and started, and a client does not read. Needs the Python packages `websockets`, `redis` and `confluent_kafka`.

## Logs

The levels are those of the engine (`matchengine/README.md`); `log.levels` sets them.

| Level | What |
|------|------|
| `error`, `fatal` | A connection to the engine or the K-line writer that is lost or can't be made; a depth or balances that can't be had; no answer of the web site; messages that did not come to a worker thread |
| `warn` | No `auth_url`: nobody can log in |
| `info` | The start, with the config, and the stop; connections to the engine and the K-line writer; connections of clients that failed, those closed for reading too slowly too; the balances of all users asked for again |
| `debug` | Connections of clients, with their user and subscriptions; who has logged in; each request refused, with the reason |
| `trace` | Each request as it comes, but no token; each message to a topic; each event of Kafka |
