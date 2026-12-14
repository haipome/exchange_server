# WebSocket push service design (draft)

Push market data, and each user's own orders, trades and balances, to clients (browsers, apps, API programs) in real time. It consists of two services:

- **ws service:** based on asnw's `nw_ws`, multithreaded, can be deployed as multiple instances.
- **cachecenter:** receives depth notifications from the matching engine, fetches depth in one place, and broadcasts it to all ws instances.

Status: **in design, not implemented**. Numbers marked "estimate" have not been measured. Benchmark them to confirm after implementation.

---

## 1. Scope

**In scope**

- Public channels: depth, latest trades.
- Private channels (authentication required first): your own orders, trades, balances.
- Depth has two tiers by user level: VIP connections get it pushed as soon as it arrives, regular connections get it after a delay of `delay_time` (section 5.3).

**Out of scope**

- Place an order, cancel an order: these go through the gateway and the matching engine's rpc, not through the ws service.
- History queries: these go to the history database.

---

## 2. Overall structure

```
                 output                   ┌───────────── ws service (each instance) ──────────────────────────────────────┐
matching engine ───────▶ Kafka ──────────▶│ Kafka thread: read a batch, compress, nw_hub_post                             │
   │  ▲                                   │ main thread: receive depth from cachecenter, nw_hub_post;                     │
   │  │ depth notification → order.depth  │              query online users' balances every second                        │
   │  └──── cachecenter ── broadcast ────▶│        ▼                                                                      │
   │        (one result for all instances)│ worker threads 0 … N-1 (on_hub_post)                                          │
   │                                      │   own connections, own subscription table, send to this thread's subscribers  │──▶ clients
   └──── asset.query ◀────────────────────│                                                                               │
                                          └───────────────────────────────────────────────────────────────────────────────┘
```

Three inputs:

| Input | Content | Source |
|---|---|---|
| Events | Trades, finished orders, balance history | Matching engine output, via Kafka |
| Depth | Top N levels for each market and each merge precision | cachecenter broadcast (section 5) |
| Balances | Available and frozen for each asset of online users | The ws service queries the matching engine every second (section 6) |

The matching engine's output is currently local files (`orders`, `trades`, `balances`). First add Kafka output, or write a bridge program that forwards the files to Kafka.

---

## 3. Thread model of the ws service

### 3.1 Threads

| Thread | What it does |
|---|---|
| Worker threads 0 … N-1 | There are `thread_count` of them, from `nw_ws_svr_cfg`. Connections are spread across these threads, and all callbacks of a connection run in the thread it belongs to. Each thread maintains the subscription table of its own connections. Only that thread reads and writes it, with no locks |
| Kafka thread | Reads Kafka. For each batch it reads, it encodes and compresses once, and hands the batch to all worker threads with `nw_hub_post` |
| Main thread | Creates the ws server. Connects to cachecenter and, on receiving depth, hands it to all worker threads with `nw_hub_post`. Every second, collects online users and queries balances (section 6) |

### 3.2 asnw interfaces used

| Task | Interface (`nw_ws.h`, `nw_hub.h`) | Runs in which thread |
|---|---|---|
| Each thread builds its own subscription table | `on_thread_start(svr, index)`, freed in `on_thread_stop` | Worker thread |
| Each connection remembers its user, level, and what it subscribed to | `on_privdata_alloc`, `on_privdata_free`, read with `nw_ws_privdata(ses)` | The connection's thread |
| Authenticate, subscribe, unsubscribe | `on_message` | The connection's thread |
| On disconnect, clear its subscriptions | `on_close`; privdata is still valid at this point | The connection's thread |
| Hand one piece of data to all worker threads | `nw_hub_post(svr->hub, data, size)`: copied once, shared by all threads | Called from any thread |
| A worker thread receives this data | `on_hub_post(svr, index, data, size)`: called once in each worker thread; `data` is valid only during the callback | Worker thread |
| Send to this thread's subscribers | `nw_ws_send_deflated(ses, ...)`, with both the original and the compressed data; it picks one based on whether the connection negotiated compression | Worker thread |
| Collect data from all threads | `nw_hub_run(svr->hub, on_job, on_finish, on_cleanup, privdata)`: `on_job` runs once in each worker thread; after all are done, `on_finish` is called in the main thread | Called from the main thread |

### 3.3 Push flow

1. The publisher (the Kafka thread or the main thread) encodes a batch of messages as JSON, compresses it once with `nw_ws_deflate`, puts the original and the compressed data into one buffer, and calls `nw_hub_post` once. One call per batch, not one call per message.
2. In each worker thread, `on_hub_post` looks up the subscribers in this thread's subscription table and calls `nw_ws_send_deflated` for each one.
3. If `nw_hub_post` returns -1, some worker thread did not receive the data (its queue is over `queue_limit`, or memory ran out). The other threads have already received it. In this case, log it and count it, and do not resend. Otherwise the threads that did receive it would receive it twice.

Skeleton:

```c
/* one per worker: only its own thread touches it */
static __thread dict_t *topics;     /* topic -> the connections of this thread on it */

/* the Kafka thread: a batch, compressed once */
nw_hub_post(svr->hub, buf, size);

/* every worker */
static void on_hub_post(nw_ws_svr *worker, uint32_t index, const void *data, size_t size)
{
    /* the subscribers of this thread, one send each */
}
```

---

## 4. Channels

| Channel | Authentication | Subscription key | Data source |
|---|---|---|---|
| Depth | No | Market id, merge precision, number of levels | cachecenter broadcast (section 5) |
| Latest trades | No | Market id | Kafka `trades` |
| My orders | Yes | user_id | Kafka: `au` (ask user) and `bu` (bid user) in `trades`, finished orders in `orders` |
| My trades | Yes | user_id | Kafka `trades` |
| My balances | Yes | user_id | Queried from the matching engine every second (section 6) |

- Private channels require authentication first. The connection's privdata records its user_id and level (VIP or regular). The subscription table is indexed by user_id.
- The matching engine's `orders` records only finished orders (fully filled, or canceled after a partial fill). For an order that is partially filled and still rests in the book, track its progress by accumulating `trades`, or query `order.pending_detail`.

---

## 5. Depth: the matching engine notifies, cachecenter fetches and broadcasts

For each market, the matching engine generates a depth snapshot every `depth_interval_ms` (default 200 ms), only if the order book has changed, and tells downstream on the depth notification port (`matchengine_design.md` section 13). On a notification, cachecenter fetches the depth and broadcasts the same result to all ws instances at once. All ws instances push the same depth at the same time. The query load on the matching engine does not depend on the number of ws instances.

### 5.1 cachecenter

- **Standalone service:** based on asnw and ut_rpc. The rpc server accepts subscriptions from ws instances. The rpc client connects to the matching engine.
- **Subscription:** ws instances use long-lived rpc connections and subscribe by (market, merge precision). cachecenter records which ws instances are on each subscription key.
- **Receive notifications, fetch:** It stays connected to the matching engine's depth notification port. On a notification for a market, it calls `order.depth` once for each merge precision of that market that has subscribers. The notifications of different markets are spread across the interval, so the fetches are spread too.
- **Version:** The `version` in the reply should equal the version in the notification. Broadcast only if the results for all precisions of the same market have the same version. A larger version means the matching engine has already switched to the next snapshot. Discard this batch of results and wait for the next notification.
- **Connect and reconnect:** After connecting to the depth notification port, first fetch once for every subscribed key, then update on notifications. If the notification connection drops, after reconnecting, likewise fetch everything once first.
- **Broadcast:** Encode the result once, and send the same bytes to all ws instances subscribed to this key. When there is no new notification, also resend the latest copy every `depth_resend_timeout`, so that instances that just connected or lost messages can catch up.
- **Cache:** Keep the latest copy for each key. When a ws instance subscribes, send it one copy immediately.

### 5.2 ws instance

- When the main thread receives depth from cachecenter, it hands it to all worker threads with `nw_hub_post` (section 3.3).
- Each worker thread keeps the latest copy for each subscription key. When a client subscribes, push this copy to it immediately.
- Push the complete top N levels to the client. The client replaces its copy directly.

### 5.3 VIP and regular connections

- **VIP connections:** The worker thread pushes depth as soon as it receives it.
- **Regular connections:** Push after a delay of `delay_time` (default 10 ms). The data in `on_hub_post` is valid only during the callback, so the worker thread copies this depth into its own delay queue, and when the time is up, pushes it to this thread's regular subscribers. If a new copy for the same subscription key arrives during the delay, push only the latest one.
- A connection's level is set at authentication and recorded in privdata. Unauthenticated connections are treated as regular.

---

## 6. Balances: refresh online users every second

Every second, the ws service queries the balances of all online users, and pushes only the ones that changed.

1. **Collect online users:** The main thread calls `nw_hub_run` once per second. In `on_job`, each worker thread writes the user ids and connection ids of its authenticated users into its own slot (separated by `index`). In `on_finish`, the main thread merges them.
2. **Query:** The main thread calls `asset.query` once for each online user, without asset ids. It returns all assets for which this user has a balance. The queries are spread over the second, not sent all at the same moment.
3. **Push only changes:** The main thread records the balances last pushed to each user. If the query result is the same as last time, it does not push.
4. **Send:** For changes, send to each of this user's connections by connection id with `nw_ws_send_text_id`.
5. **Immediate refresh (optional):** When the main thread sees in Kafka `trades` or `balances` that an online user has a change, it queries once immediately, without waiting for the next second.

Scale (estimate): 50,000 users online, about 50,000 `asset.query` calls per second. `asset.query` is handled by the matching engine's reader threads and does not take the market lock.

After placing an order, the client can first deduct the available balance locally with the `frozen` in the place-order reply. The push is authoritative.

---

## 7. Slow clients

- In `nw_ws_svr_cfg`, `buf_limit` limits the send buffer of each connection, and `queue_limit` limits the queue handed to each worker thread.
- A connection over the limit is disconnected right away. The client reconnects and subscribes again.

---

## 8. Compression

With permessage-deflate enabled, each message is compressed only once, by the publisher (the Kafka thread or the main thread, with `nw_ws_deflate`). The original and the compressed data are handed to the worker threads together. Worker threads send with `nw_ws_send_deflated`: connections that negotiated compression get the compressed data, other connections get the original.

---

## 9. Kafka

- Every ws instance needs all messages: each instance uses its own consumer group, or manually assigns all partitions. On startup, it reads from the latest offset.
- The Kafka thread is a separate thread, so its blocking reads do not affect the event loop.
- The matching engine writes an event to its output only after the binlog holds its request (matchengine_design.md 9.5), so an event pushed to clients is not undone by a process crash. With `binlog_fsync` off (the default), a power loss can still lose the last binlog writes, and with them events already pushed. For balances, the periodic query in section 6 is authoritative.

---

## 10. To be decided

- Message format: the JSON structure of authentication, subscribe, unsubscribe and push messages.
- Depth: cachecenter's resend interval, the maximum number of levels, the allowed merge precisions; whether to split it into multiple processes by market.
- Where the user level comes from; whether `delay_time` has multiple tiers by level.
- Whether latest trades and market status also go through cachecenter.
- cachecenter is a single point of failure; whether to add a primary and a standby.
- Matching engine output to Kafka: add Kafka output directly, or write a file bridge program.
- Benchmark: the cost of each batch `nw_hub_post`, how many connections a single worker thread can push to, the memory limit for slow clients.
