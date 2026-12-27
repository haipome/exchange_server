# accesshttp

HTTP JSON-RPC to the rpc of the services: it finds the service and the command of a method by its name, sends the params on, and gives the service's reply back as it is. The services are the matching engine, the history reader and the K-line reader. It is the web gateway of [`doc/gateway_design.md`](../doc/gateway_design.md), for the programs inside the network.

**It checks no one, and passes on `asset.update`, which gives a user money. Never open it to the internet.** The shipped config listens on 127.0.0.1 only.

## Build and run

Needs libev (`apt-get install libev-dev`).

```
make            # builds ../asnw and ../utils first; SAN=1 or TSAN=1 for the sanitizers
./accesshttp config.json
```

`SIGTERM` stops it in a second: no more connections and requests are taken, those on their way get their answers, with `Connection: close`. One that a service has not answered by then gets none.

## Requests

```
curl -d '{"id": 7, "method": "order.put_limit", "params": [1, 1, 2, "0.5", "60000"]}' http://127.0.0.1:8080/
{"error":null,"result":{"id":1,...},"id":7}
```

- `POST` with a JSON-RPC 1.0 request: `id` an integer of 0 or more, `method` a name, `params` an array. The path is not looked at. A `GET` answers `ok`, for the check of a load balancer.
- Methods of the matching engine: `asset.list`, `asset.query`, `asset.update`, `order.put_limit`, `order.put_market`, `order.cancel`, `order.book`, `depth.query`, `order.pending`, `order.pending_detail`, `market.list`, `market.status`. Their params and results are those of the engine, see [`matchengine/README.md`](../matchengine/README.md), section rpc. Of the history reader: `order.finished`, `order.finished_detail`, `trade.query_user`, `trade.query_order`, `asset.history`, see [`historyreader/README.md`](../historyreader/README.md). Of the K-line reader: `kline.query`, `ticker.query`, `ticker.list`, `trade.query`, see [`klinereader/README.md`](../klinereader/README.md).
- One request at a time on a connection; keep connections open, and use several for requests at once. Requests on different connections can reach a service in any order: when one depends on another, wait for the reply of the first.

## Errors

| Answer | When |
|---|---|
| HTTP 400 | Not a JSON-RPC request |
| HTTP 405 | Neither `GET` nor `POST` |
| HTTP 413 | The body is bigger than `svr.max_request_size` |
| Error 4, method not found | |
| Error 3, service unavailable | No connection to the service: **the request was not sent**, and can be sent again. The matching engine answers 3 too, when its binlog or its output is broken (then some of a request may have been done, see its README) |
| Error 5, service timeout | The request was sent, and no reply came in `timeout` seconds, or the connection was lost first: **it may have been done or not**. Look before sending an order again; `asset.update` can be sent again with the same `business_id` |
| Any other | The service's, passed on |

accesshttp never sends a request twice.

## Config

| Key | |
|---|---|
| `log` | As the engine's; see "Logs" |
| `svr.bind` | Address to listen on, or an array of them |
| `svr.thread_count` | Worker threads, 1 to 256, required |
| `svr.max_request_size` | Bytes of a request, default 65536. The `svr.max_pkg_size` of every service has to be 4 times as much or more: a request can be longer when it is passed on (`1e15` becomes `1000000000000000.0`), and a service closes the connection of one that is bigger, with the requests of others on it |
| `svr.request_timeout`, `svr.keep_alive_timeout` | Seconds a client may take to send a request (10), and an idle connection is kept (60) |
| `services` | A section for each service, under its name: |
| … `addr` | Its address, or an array of servers that can stand in for each other (readers, say; never two matching engines). Each connection takes them in a random order: the connections spread over them, and those of one that fails go to the others at once |
| … `max_pkg_size` | Bytes of the biggest reply it may send |
| … `pool_size` | Connections to it of each thread, default 1. A service spreads connections over its IO threads in turn, so `thread_count` × `pool_size` should be at least its `svr.thread_count` |
| … `timeout` | Seconds to wait for a reply, default 5 |

With several servers in `addr`, give each thread several connections (`pool_size`): the spread is random, not even, and a few connections can all be on one. A server that comes back gets none of the connections there are, only new ones: restart accesshttp to spread them again.

## One more service

1. Its commands in `utils/ut_define.h`.
2. Its methods in `method_list` of `ah_server.c`, a line each: `{ "index.query", "indexreader", CMD_INDEX_QUERY, 0 }`.
3. Its section in `services` of the config, under the name the lines have: `"indexreader": { "addr": …, "max_pkg_size": … }`.

accesshttp does not start when a service of `method_list` is not in the config. One that is down, or not there at all, or slow, holds up only its own requests: each has its own connections and its own timeout. What a service has to do is what the engine does: take the params as the body of the request, and answer with a JSON-RPC response whose `id` is the `req_id`.

## Test

```
python3 ../test/ah_test.py ../matchengine/matchengine ./accesshttp
```

Every method, the errors, many clients at once, and the engine frozen, killed and started again. It needs no Kafka.

## Logs

The levels are those of the engine (`matchengine/README.md`); `log.levels` sets them.

| Level | What |
|------|------|
| `error`, `fatal` | A connection to a service that is lost or can't be made, a request that got no reply |
| `warn` | Requests that were not sent, as their service is away or too many wait for it, and replies that took 1 s or more: a line a second at most, with how many. A request that is not JSON-RPC |
| `info` | The start, with the services, and the stop; connections to the services |
| `debug` | Each request with its error code and time, each one refused with the reason, connections of clients |
| `trace` | Each request as it comes |
