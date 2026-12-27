# WebSocket push service design

Push market data, and each user's own orders, trades and balances, to clients (browsers, apps, API programs) in real time.

- **accessws:** based on asnw's `nw_ws_svr`, multithreaded, can be deployed as multiple instances, each on its own.

Status: **implemented** in `accessws/`: depth, trades, tickers, and a user's own balances, orders and trades. *Not yet:* the two tiers of users (section 5.5), and programs with an API key. Numbers marked "estimate" have not been measured.

---

## 1. Scope

**In scope**

- Public channels: depth (whole, then what changes), every trade, tickers.
- Private channels (authentication required first): your own orders, trades, balances.

**Out of scope**

- Place an order, cancel an order: these go through the gateway and the matching engine's rpc, not through accessws.
- What is there already: balances and open orders from the engine, history from the history reader; bars and the trades of before to the K-line reader.

---

## 2. Overall structure

```
matching engine ── depth notification, depth.query ──┐
Kafka (trades, orders) ──────────────────────────────┼─▶ main thread ── nw_hub_post ──▶ worker threads 0 … N-1 ──▶ clients
K-line writer ── the tickers, each second ──────────┘   writes each message once,      own connections, own table
                                                         compresses it once             of who is on which topic
```

| Input | Content | Source |
|---|---|---|
| Depth | The best levels of a market, merged by a price step | The matching engine: a notification of what is new, then `depth.query` |
| Trades, orders | Every trade, every order that has ended | The matching engine's output, via Kafka |
| Balances | Which have changed | The matching engine, on the port that tells of new depth; then `asset.query` |
| Tickers | The last 24 hours of every market | The K-line writer, which pushes all of them right after each second |

Any thing that can be subscribed to is a **topic**: the depth of a market, a number of levels and a step, the trades of a market, the ticker of a market, the tickers of all. The list is made at the start, from `market.list` of the engine, with the `depth_steps` of each market, and does not change: so a topic is a number, and tables are arrays. A market can be added only with a restart of the engine, and accessws is restarted with it.

---

## 3. Threads

| Thread | What it does |
|---|---|
| Main thread | Accepts. Gets all the inputs, asynchronously: `as_kafka`, `rpc_clt` and `rpc_pool` all run on its loop, so no input needs a thread of its own; of the balances only which have changed (section 6.3). Writes each message as JSON, compresses it, and hands it to the workers |
| Worker threads 0 … N-1 | Each has its own connections, and its own table of who is on which topic, which only it reads and writes: no lock |

### 3.1 From a worker to the main thread: who is on what

The main thread gets the depth of those topics only that somebody is on, and makes no message for the others. The workers do not tell it with messages; there is an array of counts, one for each topic: **how many workers have connections on it.** A worker adds one when it gets its first connection on a topic, and takes one off when it has lost the last: atomic, and rare, as the second client on a topic changes nothing. The main thread:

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
| Ticker | Market (a request may name several), or all | At once; then right after each second those that have changed |
| Balances, orders, trades of the user | User | What is new: section 6 |

The protocol is in `accessws/README.md`.

- **No trade is left out or merged**, as clients build the last bar of a K-line from them (`doc/kline_design.md`, section 7). accessws reads Kafka as a broadcast consumer, from its start on; a client has the trades of before from `trade.query`, and goes on from its `last_id`.

---

## 5. Depth

### 5.1 Getting it

The matching engine makes the depth of a market anew every `depth_interval_ms`, if its book has changed, and says so on its depth notification port (`matchengine_design.md`, section 13). accessws then asks `depth.query` once for each step of that market that somebody is on. One query of a step runs at a time; if a notification comes meanwhile, one more follows. After the port is connected again, all topics in use are asked for.

**The whole again, once a minute** (`depth_full_interval`): a client that follows the versions misses nothing. But one that does not look at them, or that has a bug in the way it puts the changes in, keeps a wrong level until its price changes. So each topic is sent whole again with the first change after 60 s. It is a few KB for each connection in a minute, and a client has nothing to do for it: a whole depth takes the place of what it has. A book that does not change is not sent.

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
- **A worker that missed a message** (its queue was over `queue_limit`) sees that `prev_version` is not what it has, and sends the whole state, which comes with every message, in place of the update. A message of trades has no state: there the clients of the topic are closed, and connect again. The main thread is told that a post did not come to all: if no other of the topic follows in half a second, it posts the same again, and who has it passes over it. So the last message before a quiet time is not missing until the next.
- **A client that reads too slowly** is closed (section 7), not passed over.
- A topic that nobody is on is forgotten by the workers: who comes next does not get an old state.

### 5.4 Why there is no service between the engine and accessws

A service that gets the depth once and gives it to all instances (a "cachecenter") would keep the load of the engine the same for any number of them. It is not needed for a few: `depth.query` costs the engine about 30 microseconds of a core (measured, the network included) and takes no lock of the market. 100 busy markets with 4 steps each, 5 times a second, are 0.06 of a core for each instance. It would be one more thing that can fail, for all clients at once, and one more hop.

When there are ten instances or more, it can be put between without a change here: if it offers the two interfaces of the engine, the notification port and `depth.query`, only the addresses in the config of accessws change.

### 5.5 VIP and regular connections

*Not yet.*

- **VIP connections:** The worker thread pushes depth as soon as it receives it.
- **Regular connections:** Push after a delay of `delay_time` (default 10 ms): the worker keeps the message until then. Its level is set at authentication; unauthenticated connections are regular.

---

## 6. What is a user's own

### 6.1 Who a client is

A client sends a token (`server.auth`), and the web site says whose it is: a GET of `auth_url` with the token as its `Authorization`. What a token is, and how long it is good, is the web site's matter. Each worker thread has a HTTP client of its own (`nw_http_clt`), which does not wait: many are checked at a time, over connections that are kept.

*Not yet:* programs with an API key.

### 6.2 Only what is new

accessws pushes changes, and never what is there already: that comes from HTTP (`asset.query`, `order.pending`, `order.finished`, `trade.query_user`). A client subscribes first and asks then, so that nothing falls between the two.

| Channel | Pushed | Source |
|---|---|---|
| `asset` | A balance that has changed, as it is now | The engine says which, `asset.query` what it is |
| `order` | An order that has ended and had a trade | Kafka `orders` |
| `trade`, of the user | Each trade of the user, with its role and fee | Kafka `trades`: `au` (ask user) and `bu` (bid user) |

An order that is placed, or cancelled without a trade, is in no output of the engine, and is not told: the client that did it knows from the reply. Another client of the same user, on another device, does not; it asks again when it comes to the front. An order filled in part is followed by adding up its trades.

### 6.3 Balances

Nothing in Kafka tells that a balance was frozen, and to ask for all users who are online every second would be mostly in vain. So the engine tells which balances have changed, every `balance_notify_interval_ms` (1 s), on the port that tells which depth is new (`matchengine_design.md`, section 13): the user and the asset, not the value. Each worker thread asks `asset.query` for those of its own users, on a connection of its own. Nothing is compared or remembered.

When the port, or a worker's connection to the engine, was away, notices may be missing: the workers then ask for all balances of all their users. A query that fails, as the engine is busy or gives no answer, is made again a second later, for all balances of that user.

### 6.4 The user's own thread

The main thread does not know who is connected. It writes the message for each event of Kafka (two for a trade), and hands them to every worker in one post for each `trades_interval`; each worker looks up the user in a table of its own, and passes over those it does not have. That is a look-up for every worker and event, in return for no shared table and no lock. If nobody at all is on a channel, nothing is written (the counts of section 3.1).

A worker that has missed such a post (its queue was full) sees a gap in the numbers of the posts, half a second later at most, as the main thread posts an empty one then. What was in it is not known: it closes the connections that are on the orders or trades of a user, which connect again and ask, and asks for all balances of its users.

### 6.5 Measured

10,000 clients of 10,000 users, who all trade, 20,000 orders and cancels a second, on 4 cores with everything on them: 27,000 messages a second, half of them balances. accessws takes 0.3 of a core, 0.09 with nobody there; the engine 0.90, and 0.88 with nobody there. A trade is there after 63 ms (half), 133 ms (99%), most of it the 100 ms that they are gathered for.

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
- **The K-line writer is away:** the tickers stay as they were; **Kafka is away:** no trades. The rest goes on.
- **accessws is restarted:** the clients are told (close code 1001), connect again, to any instance, and subscribe again.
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

- Authentication of programs with an API key: a token from the API gateway, say, that the same `auth_url` knows.
- Where the user level comes from; whether `delay_time` has multiple tiers by level.
- Limits by address: connections, and requests a second.
