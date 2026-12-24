# accesshttp

HTTP JSON-RPC to the rpc of the matching engine: it turns the name of a method into a command, sends the params on, and gives the engine's reply back as it is. It is the web gateway of [`doc/gateway_design.md`](../doc/gateway_design.md), for the programs inside the network.

**It checks no one, and passes on `asset.update`, which gives a user money. Never open it to the internet.** The shipped config listens on 127.0.0.1 only.

## Build and run

Needs libev (`apt-get install libev-dev`).

```
make            # builds ../asnw and ../utils first; SAN=1 or TSAN=1 for the sanitizers
./accesshttp config.json
```

`SIGTERM` stops it at once: a request that waits for the engine gets no answer.

## Requests

```
curl -d '{"id": 7, "method": "order.put_limit", "params": [1, 1, 2, "0.5", "60000"]}' http://127.0.0.1:8080/
{"error":null,"result":{"id":1,...},"id":7}
```

- `POST` with a JSON-RPC 1.0 request: `id` an integer of 0 or more, `method` a name, `params` an array. The path is not looked at. A `GET` answers `ok`, for the check of a load balancer.
- Methods: `asset.list`, `asset.query`, `asset.update`, `order.put_limit`, `order.put_market`, `order.cancel`, `order.depth`, `order.pending`, `order.pending_detail`, `market.list`, `market.status`. Their params and results are those of the engine, see [`matchengine/README.md`](../matchengine/README.md), section rpc.
- One request at a time on a connection; keep connections open, and use several for requests at once. Requests on different connections can reach the engine in any order: when one depends on another, wait for the reply of the first.

## Errors

| Answer | When |
|---|---|
| HTTP 400 | Not a JSON-RPC request |
| Error 4, method not found | |
| Error 3, service unavailable | No connection to the engine: **the request was not sent**, and can be sent again. The engine answers 3 too, when its binlog or its output is broken (then some of a request may have been done, see its README) |
| Error 5, service timeout | The request was sent, and no reply came in `timeout` seconds, or the connection was lost first: **it may have been done or not**. Look before sending an order again; `asset.update` can be sent again with the same `business_id` |
| Any other | The engine's, passed on |

accesshttp never sends a request twice.

## Config

| Key | |
|---|---|
| `log` | As the engine's |
| `svr.bind` | Address to listen on, or an array of them |
| `svr.thread_count` | Worker threads, default 4 |
| `svr.max_request_size` | Bytes of a request, default 65536. Keep it well below the `svr.max_pkg_size` of the engine, which closes the connection of a request that is bigger |
| `svr.request_timeout`, `svr.keep_alive_timeout` | Seconds a client may take to send a request (10), and an idle connection is kept (60) |
| `matchengine` | The engine: `name` for the log, `addr`, and `max_pkg_size`, the biggest reply it may send |
| `pool_size` | Connections to the engine of each thread, default 1. The engine spreads connections over its IO threads in turn, so `thread_count` × `pool_size` should be at least its `svr.thread_count` |
| `timeout` | Seconds to wait for a reply, default 5 |

## Test

```
python3 ../test/ah_test.py ../matchengine/matchengine ./accesshttp
```

Every method, the errors, many clients at once, and the engine frozen, killed and started again. It needs no Kafka.
