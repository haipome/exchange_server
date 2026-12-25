# accessws

Market data to clients over WebSocket, as it comes: the depth, the trades and the tickers of the markets. The design is in [`doc/websocket_design.md`](../doc/websocket_design.md). Any number of them may run, each on its own.

## Build and run

Needs libev, librdkafka and zlib (`apt-get install libev-dev librdkafka-dev zlib1g-dev`).

```
make                                # builds ../asnw and ../utils first; SAN=1 or TSAN=1 for the sanitizers
./accessws config.json
```

It gets the depth from the matching engine, the trades from Kafka and the tickers from [`klinereader`](../klinereader/README.md). It listens once it has the markets of the engine; without the K-line reader there are no tickers, and the rest works. **Markets that are added to the engine need a restart of accessws too** (the log says so). There is no TLS: put a reverse proxy in front.

## Protocol

Text messages of JSON. A request, and its reply:

```
{"id": 1, "method": "depth.subscribe", "params": [1, 20, "0.1"]}
{"error": null, "result": "success", "id": 1}
```

| Method | Parameters | |
|---|---|---|
| `depth.subscribe`, `depth.unsubscribe` | `market_id, levels, step` | `levels` of each side: 10, 20 or 50, or what `depth_levels` of the config has; `step` is `"0"` for the depth as it is, or one of the `depth_steps` of the market (`market.list` of the engine) |
| `trades.subscribe`, `trades.unsubscribe` | `market_id, ...` | One market or several |
| `ticker.subscribe`, `ticker.unsubscribe` | `[market_id, ...]` | One market or several; none: all markets, as one topic |
| `server.ping` | — | `"pong"` |

A connection can be on many topics, by one request or several; each request does all it names, or nothing. What is pushed is a message for each market, but for the tickers of all, which come together.

Errors: 1 invalid argument, 4 method not found, 9 too many subscriptions. A message that is not JSON closes the connection (1007).

What is pushed has a `method`, and `id` null.

**The depth:** at once the whole of it, the best `levels` of each side, then what changes, at most once in `depth_interval_ms` of the engine:

```
{"id": null, "method": "depth.update", "params": [1, 20, "0.1", {"full": true, "version": 105, "time": …, "asks": [["100.5", "2"], …], "bids": […]}]}
{"id": null, "method": "depth.update", "params": [1, 20, "0.1", {"full": false, "version": 108, "time": …, "prev_version": 105, "asks": [["100.5", "2.1"], ["100.9", "0"]], "bids": []}]}
```

- `full`: true: put it in place of what you have. False: set the amount of each price; the amount `"0"` takes the price away.
- `prev_version` is the `version` you have. If it ever is not, subscribe again, which brings the whole depth. It also comes by itself, when it is shorter than what has changed.

**The trades:** every trade, those of `trades_interval` (0.1 s) in one message, the oldest first:

```
{"id": null, "method": "trades.update", "params": [1, [{"id": 7, "time": …, "side": 2, "price": "100.5", "amount": "0.1"}, …]]}
```

For those before: subscribe first, then ask `kline.trades`, or `kline.query` for bars, and go on with the trades whose `id` is above its `last_id`.

**The tickers:** at once those of the topic, then each second those that have changed, as `kline.ticker` has them:

```
{"id": null, "method": "ticker.update", "params": [[{"market_id": 1, "last": "100.5", …}, …]]}
```

A client that reads too slowly is closed, and has to connect and subscribe again: none ever misses a message in silence. Send something, or answer the pings, at least once in `idle_timeout`; browsers do.

## Config

| Key | |
|---|---|
| `log` | As the engine's |
| `svr` | `bind`, `thread_count` (at least 1), `max_message_size` (of a request), `buf_limit` (× `max_message_size` is what may wait for a client before it is closed), `idle_timeout`, `ping_interval`, `origin`, `deflate`, `deflate_level`, `deflate_min_size`, `queue_limit` …: see `ut_config.h` and `nw_ws_svr.h` |
| `matchengine`, `depth_notify` | The rpc port of the engine, and the one that tells of new depth |
| `klinereader` | The K-line reader |
| `kafka.brokers`, `kafka.topic` | Required; the topic `trades` of the engine |
| `depth_levels` | The numbers of levels of a side that a client may choose from: 8 at most, from few to many, each 1 to 1000; default `[10, 20, 50]`. The engine is asked once for all of them, for the most |
| `trades_interval`, `ticker_interval` | Seconds, default 0.1 and 1 |
| `max_subscriptions` | Of a connection, default 100 |

On 4 cores with everything on them: 10,000 clients on the depth of a market, 50,000 messages a second, take 0.4 of a core; half of the messages are there 20 ms after the engine made the depth, 99% after 43 ms, the client that counts them included. A message is 500 bytes compressed.

## Test

```
python3 ../test/ws_test.py ../matchengine/matchengine ../klinewriter/klinewriter ../klinereader/klinereader ../accesshttp/accesshttp ./accessws ../test/me_bench
```

All of it with real programs, a real Kafka (as for `me_test.py`) and a Redis of its own. Clients come and go under load; the depth that each builds from the updates has to be that of the engine, the trades all those in Kafka, once and in order, and the last bar built from them that of the K-line reader. Then the engine is killed and started, and a client does not read. Needs the Python packages `websockets`, `redis` and `confluent_kafka`.
