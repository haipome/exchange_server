# Gateway design (draft)

The HTTP entries of the backend services (the matching engine, the K-line readers, the history readers, …): they take HTTP JSON-RPC and turn it into the rpc of the services, by a table of methods. There are three programs:

- **web gateway:** HTTP, on asnw's `nw_http_svr`. For the backend of the website, inside the network: no authentication; the website has logged the user in and says who it is. **Implemented:** `accesshttp/`, with the matching engine, the history reader and the K-line reader as its services.
- **API gateway:** HTTP, on `nw_http_svr`. For customers, from the internet, with the API keys they make on the website (for programs that trade). It limits by IP, checks the signature, and finds the user of the key.
- **user limiter:** rpc, on `rpc_svr` (`nw_hub`). Between the API gateway and the services: each user always reaches the same instance, which limits the user exactly and forwards the request.

Status: **in design**; of the three, only the web gateway is implemented, with its table of methods (name, service and command only) in the code; a service is added with its lines there and its section in the config. Numbers marked "estimate" have not been measured.

---

## 1. Scope

**In scope**

- HTTP JSON-RPC to the rpc of the services, by a table of methods, both ways.
- The API: signatures, permissions of keys, limits by IP and by user, names of markets and assets turned into ids.
- Pools of connections spread over the IO threads of each service; routing of users to the limiters, and what happens when one stops.

**Out of scope**

- TLS and HTTP/2: a reverse proxy in front (nginx …), as `nw_http_svr` asks.
- Pushing data to clients: the WebSocket service (`doc/websocket_design.md`).
- Making API keys: the website does it, and stores them (section 4.3).

---

## 2. Overall structure

```
website backend ─HTTP─▶ web gateway ─rpc pools─────────────────────────────────────────────────▶ services
(inside)                (no auth, no limit by user)

customers ─HTTPS─▶ proxy ─HTTP─▶ API gateway ─rpc pools, by user─▶ user limiter ─rpc pools─▶ services
(internet)         (TLS)        (N instances)                    (M instances)
                                limit by IP; signature;          limit by user and method;
                                key → user; names → ids          forward
```

Services: the matching engine (writes and its own readers, one rpc port), the K-line readers, the history readers. The website backend needs no limit by user: it limits its users itself, and the services protect themselves (section 7).

---

## 3. The table of methods

Both gateways and the limiter share one table, from a file (`accesshttp` has its own for now, in the code, with the first three fields):

```json
[
    {
        "method": "order.put_limit",
        "service": "matchengine",
        "command": 201,
        "params": ["user", "market", "int", "str", "str", "str"],
        "weight": 1,
        "kind": "order",
        "permission": "trade",
        "timeout": 5
    },
    {
        "method": "order.pending",
        "service": "matchengine",
        "command": 206,
        "params": ["user", "market", "int", "int"],
        "weight": 2,
        "kind": "query",
        "permission": "read",
        "timeout": 5
    },
    {
        "method": "kline.query",
        "service": "klinereader",
        "command": 501,
        "params": ["market", "str", "int", "int", "int"],
        "weight": 1,
        "kind": "query",
        "permission": "read",
        "timeout": 5
    }
]
```

| Field | Meaning |
|---|---|
| `method` | The name in the JSON-RPC request |
| `service`, `command` | Where it goes: the pool of that service, and the rpc command (`utils/ut_define.h`) |
| `params` | What each parameter is: `user` (the user id, section 4.2), `market` and `asset` (a name from the API, an id to the service), or a plain JSON value passed on as is |
| `weight` | What it costs against the limit of a user (section 5.2): more for a query of all markets, of the history, of a long range of bars |
| `kind` | `order` (place, cancel: a limit of their own) or `query` |
| `permission` | What an API key needs: `read` or `trade` |
| `timeout` | Seconds to wait for the service |

A method that is not in the table is refused: the API gateway's table holds only what customers may call (no `asset.update`, no `order.book`, which tells whose the orders are, no command of operations).

The request is HTTP `POST /` with a JSON-RPC body, `{"id": …, "method": …, "params": […]}`. The params, once checked and turned into ids, become the body of the rpc request; the reply of the service, already `{"error": …, "result": …, "id": …}`, goes back as it is, the id of the client put back. A gateway does not parse what a service returns.

---

## 4. The API gateway

### 4.1 Threads

An `nw_http_svr` with `thread_count` worker threads (it runs on a `nw_hub`): a connection belongs to one worker, and its requests are handled there, from the parse to the reply.

Each worker, in its `on_thread_start`, makes its own rpc clients to the limiters (section 6). A reply comes back on the same thread, where `nw_http_reply_id` answers at once: a request never leaves its thread, and the workers share nothing but the tables of keys and of IPs, which are read-mostly or locked by entry.

### 4.2 A request

1. **Limit by IP** (section 5.1); over it: HTTP 429.
2. **Signature.** Headers `X-API-KEY`, `X-API-TIMESTAMP` (ms) and `X-API-SIGN`: `HMAC-SHA256(secret, timestamp + body)`, in hex. Refused if the key is unknown or disabled, the IP not in the key's list (if it has one), the time more than `recv_window` (5 s, say) from the gateway's, or the signature wrong: HTTP 401.
3. **Method and permission:** from the table; a key without the permission of the method: HTTP 403.
4. **Parameters, by the table:** the parameter `user` is **set to the user of the key**, whatever the request says, so that no one acts for another user; a `market` or an `asset` name becomes its id (from `market.list` and `asset.list`, read at start and every minute); the others are passed on. A missing or wrong one: the JSON-RPC error 1 (invalid argument).
5. **Forward** to the limiter of the user (section 6), with the user id in the rpc request, and wait up to the method's `timeout`. The reply goes back to the client; a limiter that is down is the JSON-RPC error 3 (service unavailable: not sent, it can be sent again), a timeout the error 5 (service timeout: done or not, nobody knows).

### 4.3 Keys

Keys are made on the website and stored in its database: the key, its secret, its user, its permissions, its IPs, its state, its tier of limits, and the time of its last change. Each gateway keeps all of them in memory, and every few seconds reads the keys changed since the last read: a key disabled or deleted stops working within seconds. The secret is kept as the website keeps it, encrypted with a key the gateways have.

---

## 5. Limits

### 5.1 By IP, in the API gateway

Against floods, before the signature is checked. The load balancer in front hashes on the source IP, so that an IP always reaches the same gateway, and the count of an IP is exact in its gateway. The counts are in one table of the gateway, shared by its workers (a `dict_mt`, a short lock by entry), as the connections of one IP can be on several workers.

### 5.2 By user, in the limiter

A token bucket for each user and each kind:

- **orders:** place and cancel, a count a second and a count a day (100 and 200,000, say);
- **queries:** the weights of the methods, a total a minute (6,000, say).

The tiers of users (VIP …) have their own sizes. All keys of a user count together, as the limiter works by user, not by key. Over a limit: the JSON-RPC error 9 (too many requests), which the API gateway answers with HTTP 429 and `Retry-After`; under it, every reply carries what is left, in headers.

The connections of one user can reach several IO threads of its limiter (section 6.3), so the buckets are in a `dict_mt` of the limiter, a short lock by user.

### 5.3 What is not limited here

The website goes to the services without the limiter: it limits its own users, and the services refuse what they can't take (section 7).

---

## 6. Routing and connections

### 6.1 A user to its limiter

There are M limiters. The limiter of a user is `user_id % M`; all gateways compute the same, so a user always meets the same buckets.

When that one is down, the user goes to `alive[(user_id / M) % alive_count]`, `alive` being the limiters that are up, in order. Only the users of the limiter that is down move, and they spread evenly over the others (for them, `user_id / M` is spread evenly), not all onto one neighbor. When it is up again, they go back.

- **Down:** for a gateway, a limiter is down when all its connections to it are down (`ut_rpc_clt` sees a lost connection, and its heartbeat one that hangs). It is up again once connected for a few seconds, so that a limiter that flaps does not move users back and forth.
- **What it costs:** a user who moves starts with full buckets on the new limiter, and can go over the limit for a moment; gateways that see the change a little apart send a user to two limiters for that moment. Both for seconds, and accepted.
- **Requests already sent** to a limiter that goes down are answered with error 5 and never sent again: placing an order twice is worse than failing once. A query could be sent again; it is not, to keep one rule.

### 6.2 Pools

`nw_hub` hands the connections it accepts to its IO threads in turn (`hub->turn++ % thread_count` in `nw_hub.c`). So the connections from a gateway to a limiter, if there are as many as the IO threads of the limiter or more (best a multiple), spread over all of them; with one connection, every request of that gateway would go to one IO thread of the limiter.

- Each worker of a gateway holds its own connections to each limiter, `pool_size` of them, run by its own loop: no lock between workers. `rpc_pool` (`utils/ut_rpc_pool.h`) is that, with the timeouts and the lost connections; accesshttp uses it. The connections of all workers of a gateway to one limiter add up to at least the limiter's IO threads.
- The same holds from the limiters, and the web gateway, to the services: to the matching engine as many connections as its `svr.thread_count` or more, and so to each reader.
- A lost connection connects again, and lands on an IO thread in turn: the spread comes back by itself.

### 6.3 Which connection

A request goes on connection `user_id % pool_size` of the pool, not on the next one in turn: the requests spread over the connections as evenly, and two requests of one user sent at once (place, then cancel at once) go on one connection, so they reach the limiter, and the service, in the order they were sent. (`accesshttp`, which knows no user, takes the connections in turn.)

---

## 7. Protection of the services

The limits are about fairness: how much each user takes. The services protect themselves from what is too much for them, whatever comes:

- the matching engine refuses changes with "busy" (error 8) when its binlog or its output falls behind, and when a queue is full (`doc/matchengine_design.md`, section 4);
- the readers of K-lines and history let only so many queries wait for Redis or MySQL, and refuse with error 3 past that.

A gateway and the limiter pass both on as they are, and never send the request again.

---

## 8. The user limiter

An `rpc_svr` on a `nw_hub`, with IO threads. A request from a gateway carries the user, the method and its params as the service takes them:

1. Take the cost from the buckets of the user (section 5.2); over: error 9.
2. Forward on its own pool to the service of the method (section 6.2), on the connection of the user (section 6.3); the reply comes back on the same thread, and goes to the gateway on the connection the request came on.

It keeps nothing but the buckets, in memory: after a restart they are full again.

---

## 9. Deployment

Two servers are enough: the second is there to take over, not for load. Each runs an API gateway and a user limiter (and a web gateway); each is sized to carry all the traffic alone.

- **Two limiters, M = 2:** a user goes to limiter `user_id % 2`, and when one server is down all users go to the other (section 6.1).
- **On the same server, a Unix socket; to the other, TCP.** A limiter listens on both: a unix bind for the gateway of its server and a tcp bind for the other one (an `rpc_svr` takes several binds). A gateway's pool to the limiter of its own server uses the unix address, its pool to the other the tcp one: half of the requests stay on their server, and skip the TCP/IP stack of the loopback (about 30% to 40% faster for small requests in public tests of databases; not measured here).
- The same for the services on the server, if any: a unix bind for the programs beside them.

## 10. Errors

| Where | HTTP | JSON-RPC error | When |
|---|---|---|---|
| API gateway | 429 | 9 | over the limit of the IP |
| API gateway | 401 | — | key unknown or disabled, IP not allowed, time out of the window, signature wrong |
| API gateway | 403 | — | the key lacks the permission of the method |
| API gateway | 200 | 4 | method not in the table |
| either gateway | 200 | 1 | a parameter missing or wrong |
| limiter | 429 | 9 | over the limit of the user |
| any | 200 | 3 | a limiter or a service down: the request was not sent |
| any | 200 | 5 | sent, and no reply in time, or the connection lost before it |
| service | 200 | 8, 3 | busy, or too much waits already: passed on |
| service | 200 | other | the error of the service, passed on |

Error 9 is `ERR_TOO_MANY` of `utils/ut_define.h`, which `accessws` has for too many subscriptions.

---

## 11. To be decided

- The sizes of the buckets, by tier, and the weights of the methods.
- `recv_window`, and whether a request also carries a nonce, to refuse one sent twice within the window.
- How the website tells the gateways of a key changed: polling every few seconds (above), or a message.
- Whether the web gateway needs a limit by user too, or only the services' protection.
