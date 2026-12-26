# matchengine

A spot matching engine demo: limit orders and market orders, user balances (available, frozen), per-user fee rates, and persistence through a binlog of state changes plus local snapshots. For the design, see [`doc/matchengine_design.md`](../doc/matchengine_design.md).

## Build

Depends on libev, jemalloc, zlib and librdkafka (`apt-get install libev-dev libjemalloc-dev zlib1g-dev librdkafka-dev`). The normal build links jemalloc; the `SAN=1` and `TSAN=1` builds use the sanitizer's own malloc.

```
make            # builds ../asnw and ../utils first, then matchengine
make SAN=1      # AddressSanitizer + UBSan
make TSAN=1     # ThreadSanitizer
```

Before you switch the build type, run `make clean`, and clean `../asnw` and `../utils` too.

## Run

```
./matchengine config.json
```

The output goes to Kafka (`kafka.brokers` in `config.json`, `127.0.0.1:9092` in the shipped one). For a try on one machine, a single Kafka node in KRaft mode (no ZooKeeper since Kafka 4.0; it needs Java 17 or later) is enough, from the directory of a Kafka release:

```
bin/kafka-storage.sh format --standalone -t $(bin/kafka-storage.sh random-uuid) -c config/server.properties
bin/kafka-server-start.sh config/server.properties
```

Create the topics, or let the broker create them (`auto.create.topics.enable`, on by default). To run without Kafka, for tests and benchmarks, set `kafka.enable` to false: the engine makes its messages as usual, then drops them.

Run it under systemd: use `Restart=` to restart after a crash, and `LimitCORE=` / `LimitNOFILE=` for the core and file limits. `SIGTERM` stops it in order: it stops accepting requests, finishes the requests in the queues, writes the last round of binlog, then exits.

| File | Content |
|------|------|
| `config.json` | Logging, rpc service, cli, depth notification service (`depth_notify`) and depth interval (`depth_interval_ms`), thread counts, default fee rates (`default_taker_fee`, `default_maker_fee`), price protection for market orders (`market_order_protect`), data directory, binlog and snapshot parameters, Kafka (`kafka`: on or off, brokers, the wait at the stop, librdkafka settings, except the limits of its queue, which the engine sets: the output is bounded by `message_queue`). Every key, with its default and limits, is listed in section 3 of the design doc, those of `log`, `svr` and `cli` in `utils/ut_config.h` |
| `assets.json` | Assets: `id`, `name`, `prec` (0 to 18) |
| `markets.json` | Markets: `id`, `name`, `stock`, `money`, `price_prec`, `amount_prec` (not more than the precision of stock), `min_amount` (at most `amount_prec` decimal places); optional `writer`: the name of a writer group (1 to 11 characters); each group has a writer thread of its own for all its markets, and markets with no group are spread evenly over the `writer_num` shared writers; optional `market_order_protect`: price protection for market orders in this market, defaults to the value in `config.json`; optional `depth_steps`: the price steps clients may merge the depth by, 7 at most, from small to big, as strings (`["0.1", "1", "10", "100"]`); none if it is not given. The engine only gives them out (`market.list`), for who offers the depth to clients and draws the choice; `depth.query` takes any step |
| `fee.json` | Special fee rates: `user_id`, `taker`, `maker`; users not in the table use the default fee rates |

All fee rates are in [0, 1), with at most 8 decimal places. Write values with decimals as strings (`"0.001"`), not as JSON numbers, so they never turn into floating-point numbers along the way; integers can be written directly.

Under `data_dir`: `binlog/` (state changes), `snapshot/` (snapshots, named by the time they were taken in UTC, `YYYYMMDD-HHMMSS.snap`, each with a summary `<time>.summary.json`: the total of each asset over all users, a check of the frozen balances against the orders, and the book of each market in figures, for reconciliation and statistics; see the design, section 10.2).

Output: three Kafka topics, `orders`, `trades` and `balances` (the names are in `utils/ut_define.h`, not in the config: every program has the same), one JSON object per message; fields are described below. Trades are keyed by market id, orders and balance history by user id (the id as decimal text), so Kafka keeps the order of a market's trades and of a user's orders and balances. A message is never written twice. If Kafka refuses a message for good, write requests get "service unavailable" (error code 3) until a restart; queries work as usual. Messages given to Kafka but not yet taken when the process is killed are lost (design, section 11).

## Logs

The log is asnw's `nw_log`: a thread that logs copies the line into a buffer, and a thread of the log writes the files every 10 ms. The `log` section of `config.json` is read into a `nw_log_cfg` with the names of its fields (`path`, `rotate`, `max_file_size`, `max_file_count`, `keep`, `buffer_size`, `thread_id`; see `ut_config.h`), and `levels`. `log.levels` sets the levels (`fatal, error, warn, info` in the shipped config, `fatal, error` if it is not given); cli `log <levels>` changes them while running. What each level has:

| Level | What |
|------|------|
| `error`, `fatal` | Faults of the engine or the system: a binlog or snapshot that can't be written, a bug found by a check, memory that ran out |
| `warn` | Running, but behind: write requests refused because the binlog or the output lags, a binlog write slower than 100 ms, a writer waiting for the output queue, an order that stops at the largest total it may add up |
| `info` | The start (the config, the writer of each market, each thread), the stop step by step, rpc and depth notify connections, binlog files opened, snapshots, cli commands that change something (but not `log`), business ids expired |
| `debug` | Each `asset.update`, and every request refused, with its reason (invalid argument, busy, balance not enough, order not found, ...) |
| `trace` | Each request as it comes (command, connection, ids, the body), each order placed or cancelled with its result, each trade, each binlog segment written, each depth tick |

A level that is off costs one load and one branch, so `trace` can stay in the code on the hot path; turned on, it writes several lines per request.

## rpc

The rpc protocol of asnw (`utils/ut_rpc_pkg.h`). The request body is a JSON array of parameters; the reply is `{"error": null | {"code", "message"}, "result": ..., "id": ...}`. For command numbers and error codes, see [`utils/ut_define.h`](../utils/ut_define.h).

The command is the `command` number of the rpc header, so the request body holds only the parameters. The reply copies `command`, `sequence` and `req_id` from the request, puts `req_id` in its `id` too, and has the error code in the header's `result` (0 on success). In front of the matching engine there is usually a gateway that takes JSON-RPC 1.0 style requests over HTTP (`{"id", "method", "params"}`), turns the method into a command number and `id` into `req_id`, and sends the reply body back to the client as it is: what the client gets is a JSON-RPC 1.0 response.

| Command | No. | Parameters |
|------|----|------|
| `asset.list` | 101 | — |
| `asset.query` | 103 | `user_id[, asset_id ...]` |
| `asset.update` | 104 | `user_id, asset_id, business, business_id, change[, detail]` |
| `order.put_limit` | 201 | `user_id, market_id, side (1 ask, 2 bid), amount, price[, source[, option]]` |
| `order.put_market` | 202 | `user_id, market_id, side (1 ask, 2 bid), amount[, source[, option]]`; for an ask, `amount` is the stock to sell; for a bid, it is the money to spend |
| `order.cancel` | 203 | `user_id, market_id, order_id` |
| `order.book` | 204 | `market_id, side (1 ask, 2 bid), limit (1 to 100)[, price[, order_id]]`; the orders of all users, from `price` on, and with `order_id` those after that order |
| `depth.query` | 205 | `market_id, limit (1 to 1000)[, interval[, version]]` |
| `order.pending` | 206 | `user_id, market_id, offset, limit (1 to 100)`; when `market_id` is 0, it returns the open orders of all markets |
| `order.pending_detail` | 207 | `market_id, order_id` |
| `market.list` | 301 | — |
| `market.status` | 303 | `market_id` |

- Requests always use ids (integers) for assets and markets. The ids are configured in `assets.json` and `markets.json`, and `asset.list` and `market.list` return them.
- Replies and output carry both ids and names: orders have `market_id` and `market`, the balance history has `asset_id` and `asset`, and trades also have the id and name of the fee asset. This makes logs and database queries easy to display. Output uses short field names (see below); replies use full names.
- `depth.query` reads the depth snapshot. Each market updates it every `depth_interval_ms` milliseconds (default 200), and only when the order book has changed. `interval` is the price step for merging levels, for example `"10"`. If you pass the `version` from the previous reply and the order book has not changed, the reply is only `{"version", "time", "unchanged": true}`.
- Amounts, prices and totals are always strings (`"0.001"`), read with the matching precision. A request with nonzero digits beyond the precision is refused, not truncated. Only zeros are allowed beyond the precision (with a price precision of 2, `"100.00000"` equals `"100.00"`).
- The `change` of `asset.update` is positive or negative, and cannot be 0. Requests with the same `user_id`, `asset_id`, `business` and `business_id` run only once (kept for `update_keep_days` days); a duplicate gets `repeat update`. `detail` is optional, any JSON, and is written to the balance history as the same JSON, without its blanks; `null` is as none.
- Size limits: `business` and `source` at most 31 bytes, `detail` at most 4095 bytes of JSON, without its blanks, `asset.query` at most 1024 asset ids; past them, error code 1.
- The `user_id` of an order cannot be 0. User 0 is the system user that collects fees.
- A market order fills level by level at the counterparty's prices, until it takes the whole counterparty side or spends all the money. It never rests in the order book, and the remaining frozen amount is returned. When the counterparty side is empty, the reply is error code 16. Price protection: the order fills only up to `market_order_protect` (default 5%, can be set per market) away from the counterparty's best price, upward for a bid and downward for an ask. Beyond that it stops and returns the rest, without an error. The order's `price` is this protection price.
- When the binlog lags by more than `binlog_max_lag` records, or the output waiting (for the output thread, or for Kafka when it is slow or away) is over 80% of `message_queue`, write requests get "service busy" (error code 8) at once. Retry later. Queries are not affected.
- The reply to a write request (place an order, cancel an order, `asset.update`) is sent only after the binlog has written that request. If you get a success reply, the result survives a process crash (and a power loss when `binlog_fsync` is on). The binlog is flushed every `binlog_flush_interval_ms` milliseconds (default 1), so a reply waits half an interval longer on average. If you get no reply, the result is unknown: you can retry `asset.update` with the same `business_id`, but retrying an order may place it twice. Queries do not wait for the binlog, and may see state that is not yet written.
- Order of execution: orders and cancels in the same market run in arrival order. Orders in different markets, or a deposit and an order, may be handled by different writer threads, with no ordering guarantee. When a request depends on the result of an earlier one (for example, sell A, then buy B with the money; or deposit, then place an order), wait for the reply to the earlier one before you send the next.

## Depth notification

The depth notification port (`depth_notify`, 7318 in the shipped config.json) uses the same rpc protocol. It also tells which balances have changed. After you connect, do not send requests, only heartbeats. If you send any other request, the connection is closed.

- When a market's depth snapshot updates, the matching engine sends a push packet: command 208, type push (2), body `[[market_id, version, time], ...]`. One packet can cover several markets. Markets whose order book has not changed get no notification.
- On a notification, call `depth.query` as needed. If the `version` in the reply equals the version in the notification, it is the snapshot the notification refers to. If it is larger, it is the next snapshot already, which can be used as well.
- Every `balance_notify_interval_ms` (default 1000, 0 for never), if any balance has changed since: a push packet of command 209, body `[[user_id, asset_id], ...]`, 2000 at most in one packet, so there may be several. Changes that only freeze or unfreeze count too; those of the system user do not. Ask `asset.query` for what they are. A balance may be told of twice; one that has changed is never left out, but on a connection that was not there.
- A connection that cannot keep up (pending data above `buf_limit` × `max_pkg_size` bytes) is closed. After you connect or reconnect, first query all markets you care about, then update from notifications.

## Reply and output fields

A **trade** is one match between a taker and a maker, and involves both a buyer and a seller. The **filled** of an order is the part of that order that has traded, seen from that order. Prices, amounts, values and fees are strings, written with all decimal places of the asset's or market's precision; ids, times, types, sides and counts are numbers.

The output is large, so it uses short field names. A short name means the same thing in all three topics: `i` the record's own id, `t` time, `u` user, `m` / `mi` market name / id, `p` price, `q` amount. The tables below list both names.

**Orders**: the replies of `order.put_limit`, `order.put_market` and `order.cancel`, the `records` of `order.pending` and `order.book`, the reply of `order.pending_detail`, and the output `orders`. `order.pending_detail` also finds an order that finished in the last `finished_keep_seconds` (10 by default; a market keeps `finished_keep_max` of them at most, 10,000 by default), filled or cancelled, and adds `finished`: `false` for an order in the book, `true` for one finished lately; `null` for an order it does not find, or no longer keeps.

| Reply | `orders` topic | Meaning |
|------|------|------|
| `id` | `i` | Order id |
| `market_id`, `market` | `mi`, `m` | Market |
| `user` | `u` | User |
| `type` | `tp` | 1 limit order, 2 market order |
| `side` | `s` | 1 ask, 2 bid |
| `ctime`, `mtime` | `ct`, `mt` | Creation time, last update time (Unix seconds, with decimals) |
| `price`, `amount` | `p`, `q` | Order price, order amount; for a market order, the price is the protection price (the worst price it fills at); for a market bid, the amount is the money to spend |
| `left` | `l` | Amount not yet filled; for a market bid, the money not yet spent |
| `frozen` | none | Assets still frozen: stock for an ask, money for a bid. Not in the `orders` topic: when an order ends, all of its frozen assets have been returned |
| `filled_stock`, `filled_money` | `fs`, `fm` | Total filled amount (stock) and total filled value (money) |
| `money_fee`, `stock_fee` | `mf`, `sf` | Total fees paid, split by the asset paid in: the seller always pays in money; the buyer pays in money when its available money is enough, otherwise the fee is taken from the stock it receives |
| `source` | `src` | Source given when the order was placed |

The `orders` topic records only orders that had trades. It records each one once, when it ends (fully filled, cancelled after a partial fill, or a market order that has finished).

**Trades**: the output `trades`, one message per trade.

| Field | Full name | Meaning |
|------|------|------|
| `i` | id | Trade id |
| `t` | time | Trade time |
| `mi`, `m` | market_id, market | Market |
| `ts` | taker_side | Side of the taker: 1 ask, 2 bid |
| `p` | price | Trade price, which is the maker's price |
| `q` | amount | Trade amount (stock) |
| `mn` | money | Trade value: price × amount, rounded down to the precision of money; the buyer pays and the seller receives exactly this value |
| `ao`, `au` | ask order, ask user | Order id and user of the seller |
| `af`, `afi`, `afa` | ask fee, ask fee asset id, ask fee asset | Fee of the seller for this trade, and the asset it is paid in |
| `bo`, `bu`, `bf`, `bfi`, `bfa` | bid … | Same, for the buyer |

**Balance history**: the output `balances`. It records a change only when the total (available + frozen) of one asset of a user changes: deposits, withdrawals, amounts paid and received in trades, and fees. Freezing and unfreezing do not change the total, so they are not recorded.

| Field | Full name | Meaning |
|------|------|------|
| `i` | id | Balance id: given in order by the engine, never twice |
| `t`, `u` | time, user | Time, user |
| `ai`, `a` | asset_id, asset | Asset |
| `b` | business | Business: the business name from `asset.update` (such as `deposit`), or `trade` or `fee` from a trade |
| `bi` | business_id | What the line comes of: for `asset.update`, the `business_id` from the request, which with `u`, `ai` and `b` ties the line to the caller's record (a deposit of the wallet, say); for `trade` and `fee`, the trade id. Not unique: a user who trades with itself has two lines of the same trade and asset |
| `c` | change | Change, positive or negative |
| `bl` | balance | Total balance after the change, available + frozen. Only what changes the total is a line, so the lines of a user and an asset add up: the `bl` of a line is the `bl` of the one before plus its `c` |
| `d` | detail | For `asset.update`, the `detail` from the request, the same JSON, and omitted when absent; for a trade, `{"mi": market id, "m": market name, "o": order id}` |

Balance changes of the system user (0) are never written to the history. The fee of every trade goes to its account, so writing them would make the history as large as the trades, and nothing downstream needs it. `asset.update` on it is not written either.

**Replies of other queries**

| Command | Reply |
|------|------|
| `asset.list` | `[{"name", "id", "prec"}, ...]` |
| `market.list` | `[{"id", "name", "stock_id", "stock", "money_id", "money", "stock_prec", "money_prec", "price_prec", "amount_prec", "min_amount", "depth_steps"}, ...]` |
| `asset.query` | `{"asset name": {"id", "available", "frozen"}, ...}`; every asset id given is listed, with 0 when there is no balance; with no asset ids, it lists the assets where the user has a balance |
| `asset.update` | `"success"` |
| `depth.query` | `{"version", "time", "asks": [[price, amount], ...], "bids": [...]}`; when the given `version` has not changed, it is `{"version", "time", "unchanged": true}` |
| `order.book` | `{"total", "records": [order, ...]}`, the best price first, and of a price in the order they came; `total` is of the side. For the next page, give the `price` and the `id` of the last record; a page with fewer than `limit` is the last. It says whose each order is: for operations inside, not for customers |
| `order.pending` | `{"offset", "limit", "total", "records": [order, ...]}`, newest orders first; for all markets, orders are sorted by order id across markets, and `total` is the sum over the markets |
| `market.status` | `{"id", "name", "status": "normal" or "suspended", "last", "ask", "bid", "orders"}`; `last` is the latest trade price, 0 when there are no trades; `ask` and `bid` are the best ask and best bid prices, `null` when there are no resting orders; `orders` is the number of resting orders |

## cli

`telnet 127.0.0.1 7317` (the port in the shipped config.json) or `nc`:

| Command | Purpose |
|------|------|
| `status` | Number of users, resting orders and business ids, the last order, trade and balance ids, binlog sequence numbers (given and written), the last snapshot, queue lengths, lock waits, depth snapshots and notification connections, binlog lag in records, output queue usage, Kafka (messages and bytes with the producer, lost, broken), write requests refused because of these, output events dropped because the binlog broke, number of special fees |
| `market` / `market suspend <id or name>` / `market resume <id or name>` | View, suspend, resume markets |
| `fee reload` / `fee show <user_id>` | Reload fee.json, show the fee rates of a user |
| `snapshot` | Take a snapshot now |
| `log <levels>` | Change the log levels |

## Tests

The tests read the output from Kafka: they need a broker (`127.0.0.1:9092`, or `ME_TEST_KAFKA=host:port`), and `pip install confluent-kafka`. With `ME_TEST_KAFKA=off` they run without Kafka (`kafka.enable` false: the engine drops its messages), and leave out the checks of the output. **Give them a broker for tests only:** they write to the topics of the engine, `orders`, `trades` and `balances`, make them if they are not there (with 3 partitions; one with fewer gets more), and leave their messages; each test reads from where they ended when it began. For the same reason only one test at a time may use a broker.

```
cd ../test
python3 me_test.py ../matchengine/matchengine         # functional test: settlement, fees, restart recovery, kill -9 recovery
make                                                  # build the benchmark tool me_bench (based on asnw)
python3 me_crash_test.py ../matchengine/matchengine ./me_bench   # crash test: kill -9 during a benchmark, and every other time truncate the binlog; check conservation and frozen balances, and if it was not truncated that orders and cancels that got a reply still exist, and that no id is given again
./me_bench -p 7316 -c 16 -w 100 -s 20 -x 1 -m 4 -d 5000    # benchmark: closed loop, measures the throughput limit
./me_bench -p 7316 -c 1024 -w 8 -r 400000 -s 15 -x 1 -m 4 -d 5000    # benchmark: fixed rate, measures the latency at this load
./me_bench --help                                     # all parameters
```

Common parameters of the benchmark tool:

| Parameter | Meaning | Default |
|------|------|------|
| `-h` / `--host`, `-p` / `--port` | Server address and rpc port | 127.0.0.1, 7316 |
| `-c` / `--connections`, `-t` / `--threads` | Number of connections, number of threads the connections are spread over | 4, the smaller of the connection count and 4 |
| `-s` / `--seconds`, `-W` / `--warmup` | Seconds to measure, warmup seconds before measuring starts | 10, 2 seconds of warmup with `-d` |
| `-w` / `--window` | Requests in flight per connection at the same time; with `-r`, the upper limit | 100 |
| `-r` / `--rate` | Fixed rate: requests per second sent by all connections combined; 0 means closed loop | 0 |
| `-u` / `--users` | Number of users; each user gets a deposit before the benchmark | 10000 |
| `-U` / `--split-users` | Each market has users of its own: the users are split evenly over the markets, so that no two markets change the same balance | Off (any user trades on any market) |
| `-x` / `--cross` | Taker ratio (percent); -1 means random prices near the mid price, about half of them fill | -1 |
| `-m` / `--markets` | Number of markets; from the 5th on, they are numbered copies of the first 4 (BTCUSDT4, ETHUSDT5, ...), and the server must configure markets with the same names, stock, money and precisions | 1 |
| `-d` / `--depth`, `-D` / `--depth-other` | Resting orders kept per side in each market (kept by cancelling orders); the latter is for markets other than the first | 0 (no cancels); `-D` defaults to `-d` |
| `-H` / `--hot` | Percent of orders for the first market (BTCUSDT), or a list for the first markets: `12,12` gives 12% each to the first two; the rest are split evenly over the others | -1 (all even) |
| `-Z` / `--zipf` | Spread orders over markets with a Zipf distribution: the share of market k (from 0) is proportional to 1/(k+1)^S; resting order counts decrease with the same weights from `-d` (first market) to `-D`. With this set, `-H` is not needed | 0 (off) |
| `-S` / `--sweep` | Multiplier for taker order amounts, to simulate large orders that take several levels at once | 1 |
| `-P` / `--prices` | A JSON file of markets and their middle prices, used instead of the 4 markets and their copies. `test/prices.json` has the 92 markets of `markets.json`. Decimals and `min_amount` come from the server; an order is 10 to 100 times `min_amount`. Every user gets all assets of these markets. Without `-m`, all markets of the file are used | Off |
| `-C` / `--checksum` | Send requests with a checksum | Off |

The benchmark has two modes:

- **Closed loop (default):** each connection always keeps `-w` requests in flight, and sends the next request when it gets a reply. This measures the throughput limit, but the latency is then queuing time, about the total requests in flight divided by the throughput.
- **Fixed rate (`-r`):** requests become due at fixed intervals. Each thread handles a share, and sends each due request from one of its connections with fewer than `-w` requests in flight. Latency counts from the moment the request is due, so waiting in the client counts too (all connections are full, or the thread cannot send in time). This measures the server's latency at this load. A thread uses timerfd to wake up when the next request is due, so it neither spins on the CPU nor depends on epoll's millisecond sleep. When the actual rate is below 95% of the target, the result says the target rate was not reached; the latency is then queuing time again.

By default the matching engine's replies carry no checksum (config `rpc_checksum`), and the benchmark tool's requests carry none either, so neither side computes one. The benchmark tool takes CPU of its own, so it is best to run it on another machine than the matching engine.
