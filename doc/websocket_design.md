# WebSocket push service design

Push market data, and later each user's own orders, trades and balances, to clients (browsers, apps, API programs) in real time.

- **accessws:** based on asnw's `nw_ws_svr`, multithreaded, can be deployed as multiple instances, each on its own.

Status: the public channels are **implemented** in `accessws/`: depth, trades, tickers. *Not yet:* the private channels (section 6), and the two tiers of users (section 5.5). Numbers marked "estimate" have not been measured.

---

## 1. Scope

**In scope**

- Public channels: depth (whole, then what changes), every trade, tickers.
- *Not yet:* private channels (authentication required first): your own orders, trades, balances.

**Out of scope**

- Place an order, cancel an order: these go through the gateway and the matching engine's rpc, not through accessws.
- History queries: these go to the history reader; bars and the trades of before to the K-line reader.

---

## 2. Overall structure

```
matching engine ── depth notification, order.depth ──┐
Kafka (trades) ──────────────────────────────────────┼─▶ main thread ── nw_hub_post ──▶ worker threads 0 … N-1 ──▶ clients
K-line reader ── kline.tickers ──────────────────────┘   writes each message once,      own connections, own table
                                                         compresses it once             of who is on which topic
```

| Input | Content | Source |
|---|---|---|
| Depth | The best levels of a market, merged by a price step | The matching engine: a notification of what is new, then `order.depth` |
| Trades | Every trade | The matching engine's output, via Kafka |
| Tickers | The last 24 hours of every market | `kline.tickers` of the K-line reader, every second |

Any thing that can be subscribed to is a **topic**: the depth of a market, a number of levels and a step, the trades of a market, the ticker of a market, the tickers of all. The list is made at the start, from `market.list` of the engine, with the `depth_steps` of each market, and does not change: so a topic is a number, and tables are arrays. A market can be added only with a restart of the engine, and accessws is restarted with it.

---

## 3. Threads

| Thread | What it does |
|---|---|
| Main thread | Accepts. Gets all three inputs, asynchronously: `as_kafka`, `rpc_clt` and `rpc_pool` all run on its loop, so no input needs a thread of its own. Writes each message as JSON, compresses it, and hands it to the workers |
| Worker threads 0 … N-1 | Each has its own connections, and its own table of who is on which topic, which only it reads and writes: no lock |

### 3.1 From a worker to the main thread: who is on what

The main thread gets only the depth of topics that somebody is on. The workers do not tell it with messages; there is an array of counts, one for each topic: **how many workers have connections on it.** A worker adds one when it gets its first connection on a topic, and takes one off when it has lost the last: atomic, and rare, as the second client on a topic changes nothing. The main thread:

- looks at the counts of a market when a notification comes for it;
- looks at all of them every 0.1 s, for a topic that has got its first user, which it asks for at once, and for one that has lost the last, which it lets go. A few thousand integers.

So the first on a topic waits up to 0.1 s longer for the first depth.

### 3.2 From the main thread to the workers: the messages

`nw_hub_post` hands one block to every worker: copied once, shared by all. It has the update, the same compressed, and the whole state, for who comes later. In `on_hub_post`, each worker sends it to its connections on the topic: `nw_ws_send_deflated` picks the compressed form for those that agreed to it.

---

## 4. Channels

| Channel | Topic | Pushed |
|---|---|---|
| Depth | Market, levels, step | At once the whole; then what changes, at most every `depth_interval_ms` of the engine (200 ms) |
| Trades | Market (a request may name several) | Every trade, gathered for `trades_interval` (100 ms) |
| Ticker | Market (a request may name several), or all | At once; then every `ticker_interval` (1 s) those that have changed |
| *Not yet:* my orders, my trades | User | From Kafka: `au` (ask user) and `bu` (bid user) in `trades`, finished orders in `orders` |
| *Not yet:* my balances | User | Section 6 |

The protocol is in `accessws/README.md`.

- **No trade is left out or merged**, as clients build the last bar of a K-line from them (`doc/kline_design.md`, section 7). accessws reads Kafka as a broadcast consumer, from its start on; a client has the trades of before from `kline.trades`, and goes on from its `last_id`.
- **The engine's `orders` records only finished orders** (fully filled, or canceled after a partial fill). For an order that is partially filled and still rests in the book, track its progress by accumulating `trades`, or query `order.pending_detail`.

---

## 5. Depth

### 5.1 Getting it

The matching engine makes the depth of a market anew every `depth_interval_ms`, if its book has changed, and says so on its depth notification port (`matchengine_design.md`, section 13). accessws then asks `order.depth` once for each step of that market that somebody is on. One query of a step runs at a time; if a notification comes meanwhile, one more follows. After the port is connected again, all topics in use are asked for.

**The number of levels** is the client's to choose, of those in the config (`depth_levels`, 10, 20 and 50): few levels are less traffic. The engine is asked for the most, once, and the topics of fewer take the first of them: so the choice costs the engine nothing. For each number that is in use, accessws compares, writes and compresses once.

Only `"0"` (not merged) and the `depth_steps` of a market can be subscribed to: any other step would be one more query of the engine for each depth, and a client could ask for thousands.

### 5.2 Whole, and what changes

The main thread keeps the depth of each topic as it was published last, and compares: both are in the order of the price, so it is one walk over the two. A level that is new or has another amount is sent, one that is gone, or has fallen out of the levels that are shown, with the amount `"0"`. Nothing is sent if none has changed, as when the book changed only below them. If the whole is shorter than what has changed, it is sent instead.

How much smaller an update is depends on how much of the book moves in 200 ms. Measured with 2000 orders and cancels a second all over the book of one market, 5 updates a second, for one client, compressed:

| Levels | Whole | Update, not merged | Update, merged so far that nearly every level changes | Traffic |
|---|---|---|---|---|
| 10 | 276 bytes | 269 | 267 | 1.4 KB/s |
| 20 | 415 | 334 | 395 | 1.7 to 2.0 KB/s |
| 50 | 847 | 484 | 756 | 2.5 to 3.8 KB/s |

So fewer levels save more than the updates do, when the whole book moves. A real market changes mostly near the best prices, which is not measured here.

### 5.3 No update is ever lost

- Each update has its `version` and the `prev_version` it follows.
- **A worker keeps the state** of each topic, as it was told last. A client that subscribes gets it at once, and after it the updates. So all clients on a topic, on one worker, have the version that the worker has: nothing has to be kept for each connection.
- **A worker that missed a message** (its queue was over `queue_limit`) sees that `prev_version` is not what it has, and sends the whole state, which comes with every message, in place of the update. A message of trades has no state: there the clients of the topic are closed, and connect again.
- **A client that reads too slowly** is closed (section 7), not passed over.
- A topic that nobody is on is forgotten by the workers: who comes next does not get an old state.

### 5.4 Why there is no service between the engine and accessws

A service that gets the depth once and gives it to all instances (a "cachecenter") would keep the load of the engine the same for any number of them. It is not needed for a few: `order.depth` costs the engine about 30 microseconds of a core (measured, the network included) and takes no lock of the market. 100 busy markets with 4 steps each, 5 times a second, are 0.06 of a core for each instance. It would be one more thing that can fail, for all clients at once, and one more hop.

When there are ten instances or more, it can be put between without a change here: if it offers the two interfaces of the engine, the notification port and `order.depth`, only the addresses in the config of accessws change.

### 5.5 VIP and regular connections

*Not yet.*

- **VIP connections:** The worker thread pushes depth as soon as it receives it.
- **Regular connections:** Push after a delay of `delay_time` (default 10 ms): the worker keeps the message until then. Its level is set at authentication; unauthenticated connections are regular.

---

## 6. Balances: refresh online users every second

*Not yet.*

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

- `buf_limit` of `nw_ws_svr_cfg` limits what waits for each connection, and `queue_limit` what waits for each worker thread.
- A connection over the limit is disconnected right away. The client reconnects and subscribes again.

---

## 8. Compression

With permessage-deflate, each update is compressed once, by the main thread (`nw_ws_deflate`), for all. The whole state is compressed for each client that gets it (by `nw_ws_send_text`), as that is rare. Measured: an update of the depth is 1425 bytes, and 500 compressed.

---

## 9. Failures

- **The engine is away:** no depth comes. When it is back, all topics in use are asked for, and the clients get what has changed since: they notice a pause and nothing else. The trades and tickers go on as far as there are any.
- **The K-line reader is away:** no tickers; **Kafka is away:** no trades. The rest goes on.
- **accessws is restarted:** the clients connect again, to any instance, and subscribe again.
- The matching engine writes an event to its output only after the binlog holds its request (`matchengine_design.md`, section 9.5), so an event pushed to clients is not undone by a process crash. With `binlog_fsync` off (the default), a power loss can still lose the last binlog writes, and with them events already pushed.

---

## 10. Measured

On 4 cores, with the engine, Kafka and the clients on them too, 2 worker threads, 2000 orders and cancels a second in one market, all clients on its depth:

| Clients | Messages a second | accessws | From the depth of the engine to the client |
|---|---|---|---|
| 1,000 | 5,000 | 0.04 of a core | 3 ms (half), 6 ms (99%) |
| 10,000 | 50,000 | 0.35 of a core, 0.41 with compression | 19 ms (half), 43 ms (99%) |

---

## 11. To be decided

- Authentication, for the private channels: a token of the web login, or a signature with an API key.
- Where the user level comes from; whether `delay_time` has multiple tiers by level.
- Limits by address: connections, and requests a second.
