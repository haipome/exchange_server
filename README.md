# exchange_server

A demo of a spot matching engine. It implements only a limited, incomplete set of features. Its purpose is an experiment: **can a matching engine handle a million requests per second while keeping full persistence?**

The engine works under the conditions of a crypto exchange, which make it harder than matching alone:

- **Many assets, many markets, one account:** a user holds many assets and trades on many markets with the same balances, so the markets are coupled through the balances of their users.
- **Real-time settlement:** each trade moves the assets of both users, and the fees, at once, inside the engine. A balance is up to date the moment a trade ends, and the next order can spend it; there is no clearing afterwards.
- **Precisions that differ widely:** every asset has a precision of its own, and every market one for its prices and one for its amounts. BTCUSDT has prices with 2 decimals and amounts with 6; PEPEUSDT has prices with 8 decimals, and amounts in whole coins, at least a million. Prices of different markets differ by ten orders of magnitude.
- **Full persistence:** every reply is sent only after its request is in the binlog.

The result is yes. Half of the requests place orders and half cancel them:

| Setup | Throughput | What limits it |
|------|------|------|
| Two 32-core machines, the benchmark tool on the second; 24 markets, 12 writer threads | **3.56 million requests/s** | The network bandwidth of the machine |
| The same, a single market, which one writer thread handles | **1.15 million requests/s** | The one writer |
| One 64-core machine, the benchmark tool on it too; 96 markets, 12 writer threads | **4.26 million requests/s** (best run) | The writers |
| The same, 16 markets, each with a writer thread and users of its own | **5.80 million requests/s** (best run) | The one thread that writes the binlog |

This is not a trading system that can go to production as is: see "Not implemented" below.

## Benchmark report

Two sets of runs: the engine and the benchmark tool `me_bench` on two 32-core machines; and both on one 64-core machine, to find the limit of the engine without the network. Both use engine version `c2aa273`.

### Two 32-core machines

**Environment:**

- **Machines:** two AWS c9g.8xlarge in the same subnet, one for the engine, one for `me_bench`. Each has 32 cores of Graviton5 (Neoverse-V3, no hyper-threading: each vCPU is a physical core) and 61 GB memory.
- **Build:** gcc 15.2 `-O2`, linked with jemalloc.
- **Config:** default values, except the thread counts. The binlog is flushed every 1 ms without fsync, and replies wait for the binlog. Depth snapshots every 200 ms, at most 1000 resting orders per side.
- **Load:** 10,000 users; 64 connections on 16 threads, 200 requests in flight on each (12,800 in all). 1% of orders trade; cancels keep about 5000 resting orders per side in each market (about 8000 with a single market).
- **Markets:** 24, with orders spread evenly, unless noted otherwise. No writer groups: each writer has the same number of markets.
- **Runs:** 20 seconds each, after 5 seconds of warmup, on an empty data directory. Each configuration was run twice and averaged; the two runs differ by at most 6%. CPU and network were sampled for 4 seconds during each run.

No run had request errors or refused writes, and at the end the binlog was fully written.

| Writers / IO threads | Markets | Throughput (requests/s) | vs 1 writer, 24 markets | p99 (ms) | Writer CPU | IO thread CPU | Binlog thread | Engine machine idle | Outbound network |
|------|------|------|------|------|------|------|------|------|------|
| 1 / 4 | **1** | **1.146 million** | — | 12.8 | 99.9% | 24%–26% | 12% | 93% | 4.0 Gbit/s |
| 1 / 4 | 24 | 630,000 | ×1.00 | 22.1 | 99% | 15%–17% | 7% | 94% | 2.2 Gbit/s |
| 2 / 4 | 24 | 1.163 million | ×1.85 | 15.6 | 94%–99% | 36%–45% | 17% | 88% | 4.2 Gbit/s |
| 4 / 6 | 24 | 2.042 million | ×3.24 | 10.3 | 84%–99% | 43%–61% | 28% | 77% | 7.5 Gbit/s |
| 8 / 12 | 24 | 3.415 million | ×5.42 | 5.6 | 79%–94% | 37%–56% | 50% | 55% | 12.2 Gbit/s, throttling begins |
| 12 / 18 | 24 | **3.559 million** | ×5.65 | 5.7 | 65%–76% | 32%–39% | 60% | 47% | 12.8 Gbit/s, throttled |

Conclusions:

- **Up to 4 writers, the writers are the bottleneck.** 2 writers give ×1.85 and 4 give ×3.24.
- **With 12 writers the limit is the network, not the CPU.** AWS throttled the outbound traffic at 12.8 Gbit/s (its `bw_out_allowance_exceeded` counter grew), while the writers were at 65% to 76% and the machine was 47% idle. With 400 requests in flight per connection, throughput was only 2% higher, 3.63 million. The throttling begins with 8 writers, so the ×5.42 and ×5.65 are held down by the network too. About 450 bytes leave the machine per request: a reply is about 360 bytes of JSON and a 40-byte rpc header, plus TCP/IP.
- **A single market is limited by its one writer,** about 1.15 million requests/s here. More writers do not raise it.
- **The more markets a writer has, the slower it is.** With one writer, single 12-second runs gave:

  | Markets | 1 | 4 | 10 | 24 |
  |------|------|------|------|------|
  | Throughput (requests/s) | 1.151 million | 959,000 | 747,000 | 636,000 |

  In `perf`, the searches of the order book and the order lookups take 45% of the writer's time with 1 market, and 53% with 24. With 24 markets the writer works on about 250,000 resting orders instead of 16,500. Cache misses are the likely cause; they were not measured.
- **Memory access matters more than the clock speed.** With one market, an AWS m8azn.3xlarge (AMD EPYC 9R05, 12 cores) reached 1.16 million requests/s, against 1.15 million here, though its writer ran at a much higher clock (4.87 GHz against 3.3 GHz). In `perf`, the writer does few instructions per cycle and has many cache misses per request: it spends much of its time waiting for memory, in looking up the order book, the orders and the balances of users, more than computing. Locks and waking other threads take a visible share too, though the locks are almost never contended.
- **The locks are worth their cost.** They take time from a single market, but they let several writers work on the balances of the same users at once, so the engine grows with the number of cores: from 630,000 requests/s with one writer on 24 markets to 3.56 million with 12, and 4.61 million without the network limit (see below). Each market stays with one writer, so its order book stays in the cache of one core, and with more writers each core has fewer markets to keep in its cache.
- **The latency is mostly queuing.** The load is a closed loop, so the latency is about the 12,800 requests in flight divided by the throughput. A p99 of 13 to 22 ms with one writer does not mean that a single request is slow.

Commands:

```
./me_bench -h ENGINE_IP -c 64 -t 16 -w 200 -s 20 -W 5 -x 1 -m 24 -d 5000   # 24 markets
./me_bench -h ENGINE_IP -c 64 -t 16 -w 200 -s 20 -W 5 -x 1 -m 1 -d 5000    # 1 market
```

### One 64-core machine

`me_bench` runs on the same machine as the engine, over loopback, so the network bandwidth is not a limit. What differs from the runs above:

- **Machine:** one AWS c9g.16xlarge, 64 cores of Graviton5 in two NUMA nodes of 32, 123 GB memory. The engine and `me_bench` each have cores of their own.
- **Load:** 400 requests in flight on each connection, and 800 with 16 markets.
- **Markets:** 24 and 48 are copies of four markets, so every user holds 5 assets. The 96 are markets of real assets, from an earlier `markets.json` (it has 92 now), and every user holds all 96 assets. The 16 are the first ones of `markets.json`, without its writer groups.
- **Runs:** the table has the **best run** of each configuration, not the average. The first three rows were run twice, and the two runs differ by less than 2%; the rows with 16 markets vary more, and give their range. No run had request errors or refused writes.

| Configuration | Writers / IO threads | Throughput (requests/s) | p99 (ms) | Writer CPU | Binlog thread |
|------|------|------|------|------|------|
| 24 markets | 12 / 18 | **4.612 million** | 10.0 | 87%–96% | 70% |
| 48 markets | 12 / 18 | 4.320 million | 11.0 | 83%–95% | 67% |
| 96 markets | 12 / 18 | **4.256 million** | 11.0 | 89%–92% | 64% |
| 16 markets, a writer each, the same users on all markets | 16 / 32 | 5.268 million (7 runs, from 4.534) | 14.1 | 92%–97% | 97% |
| 16 markets, a writer each, each market with users of its own | 16 / 32 | **5.798 million** (4 runs, from 4.735) | 11.6 | 91%–97% | 99.9% |

Conclusions:

- **Without the network limit, 12 writers reach 4.61 million requests/s,** against 3.63 million on two machines with the same 400 requests in flight. The writers are the bottleneck again.
- **More markets cost little here:** from 24 to 96 markets, throughput falls by 8%.
- **Beyond that, the limit is the binlog thread.** The binlog is written by one thread, which is at 100% CPU at 5.8 million requests/s.
- **The engine belongs on one NUMA node.** With 24 markets and 12 writers, an engine split over both nodes was 14% slower. In the two rows with 16 markets every thread is pinned to cores with `taskset`, the writers and the binlog thread all on one node; the engine has no option for this yet.

Commands:

```
./me_bench -c 64 -t 16 -w 400 -s 20 -W 5 -x 1 -m 24 -d 5000                        # 24 markets, copies of 4
./me_bench -P prices.json -c 64 -t 16 -w 800 -s 20 -W 5 -x 1 -d 5000 -m 16 -U      # 16 markets, each with users of its own
```

### Limitations and how to repeat the runs

- **Not covered:** many connections with few requests in flight each, large orders that sweep several price levels at once, uneven traffic across markets, and `binlog_fsync` on.
- **The disk was not tested.** Without fsync the binlog goes to the page cache first; under a sustained load, the disk has to keep up with it.
- **The network latency is low** in both setups. A real deployment, with gateways in front of the engine, adds to it.
- **To repeat the runs,** set the writer and IO threads with `writer_num` and `svr.thread_count` in `config.json`, the markets in `markets.json` (see "Quick start" below), and the cores with `taskset`. For the options of `me_bench`, see [`matchengine/README.md`](matchengine/README.md).

## What is implemented

- **Orders:** place and cancel limit orders; market orders (they fill level by level, up to 5% (configurable) from the best price, and do not rest in the book: the remainder is returned). Matching is by price priority, then time priority.
- **Balances:** each user has an available and a frozen part for each asset. Deposits and withdrawals are deduplicated by (user_id, asset_id, business, business_id).
- **Fees:** maker and taker fee rates are set per user. The special fee table can be reloaded at runtime.
- **Queries:** balance, depth (can be merged by price step, with a version number), open orders, market status.
- **Persistence:** a binlog of every state change, plus periodic snapshots. A restart loads the last snapshot and replays the binlog after it. Each snapshot comes with a summary file for reconciliation: the total of each asset over all users, a check that the frozen balances are what the resting orders hold, and for each market its last price, best prices, and the orders, amounts and frozen assets of each side. The reply to a write request is sent only after the binlog is written, so a change whose reply says success survives a process crash; a request with no reply may be lost. By default there is no fsync, so a power loss also loses what the OS has not put on disk yet; with `binlog_fsync` on, replies wait for `fdatasync`.
- **Output:** orders, trades and balance history are sent to Kafka as JSON, trades keyed by market and the rest by user, so each keeps its order; a message is never written twice.
- **HTTP:** `accesshttp` takes JSON-RPC over HTTP from the programs inside the network and passes it to the engine, the history reader or the K-line reader.
- **History:** `historywriter` writes finished orders, trades and balance changes from Kafka to MySQL, and `historyreader` answers the queries of users.
- **Market data:** `klinewriter` makes K-lines, 24-hour tickers and the last trades from the trades in Kafka and keeps them in Redis, and `klinereader` answers from there. `klinewriter` also pushes the tickers to `accessws`, each second.
- **Push:** `accessws` sends the depth (whole, then what changes), every trade and the tickers to clients over WebSocket, and to a user its balances, finished orders and trades.
- **Operations:** a command-line interface to view status, suspend or resume a market, reload fee rates, take a snapshot now, and change the log level.

## Not implemented

- Order types such as stop orders, maker-only, IOC/FOK; self-trade prevention;
- Margin, futures, options;
- Hot primary/standby failover (it is a single machine now, and recovers by restarting);
- An archive of the K-lines (see [`doc/kline_design.md`](doc/kline_design.md)), the cleaning of the history (see [`doc/history_design.md`](doc/history_design.md)), the gateway for customers, with authentication and limits (a design draft: [`doc/gateway_design.md`](doc/gateway_design.md)), index prices (a design draft: [`doc/index_design.md`](doc/index_design.md));
- Monitoring metrics, reconciliation tools.

## Quick start

Requires Linux, 64 bit, gcc, make, libev, jemalloc, zlib and librdkafka (`apt-get install build-essential libev-dev libjemalloc-dev zlib1g-dev librdkafka-dev`). The engine sends its output to Kafka, so it needs a broker; one node in KRaft mode is enough (see [`matchengine/README.md`](matchengine/README.md)). The tests need Python 3 and `pip install confluent-kafka`.

```
cd matchengine && make && cd ..
python3 test/me_test.py matchengine/matchengine            # functional test, including restart recovery

(cd matchengine && ./matchengine config.json &)            # start; /var/lib/matchengine must be writable, or edit data_dir and log.path
cd test && make
./me_bench -p 7316 -c 16 -w 100 -s 20 -x 1 -m 4 -d 5000    # benchmark, see ./me_bench --help for options
```

The markets `me_bench` uses:

- **Up to 4 (`-m`):** BTCUSDT, ETHUSDT, BCHUSDT and LTCUSDT.
- **More than 4:** numbered copies of these (BTCUSDT4, ETHUSDT5, ...), which must first be added to `markets.json`, with the same stock, money and precisions as the market they copy. The benchmarks with 24 and 48 markets were run this way.
- **With `-P prices.json`:** the 92 markets of `markets.json`.

For the interface, config and command line, see [`matchengine/README.md`](matchengine/README.md). Before contributing, read [`AGENTS.md`](AGENTS.md), which describes the code style and testing requirements of this repository.

## Layout

```
asnw/          A copy of [asnw](https://github.com/haipome/asnw), the network framework ([README](asnw/README.md)): multithreaded server, client, task queue, HTTP, WebSocket, rpc protocol, log, etc., based on libev; and asynchronous clients of Kafka, MySQL and Redis (as_kafka, as_mysql, as_redis, each a library of its own)
utils/         Common components: fixed-point numbers, dictionary, skip list, JSON, config, read-write lock (the log and the crash handler are asnw's nw_log)
matchengine/   Matching engine
accesshttp/    HTTP JSON-RPC to the rpc of the engine and the readers
accessws/      Depth, trades, tickers, and what is a user's own, to clients over WebSocket
historywriter/ Kafka to MySQL: finished orders, trades and balance changes
historyreader/ The history of a user, from MySQL, over rpc
klinewriter/   Kafka to Redis: K-lines, tickers and the last trades
klinereader/   K-lines, tickers and the last trades, from Redis, over rpc
test/          Functional tests (me_test.py, ah_test.py of accesshttp, history_test.py of the history, kline_test.py of the K-lines, ws_test.py of accessws), crash test (me_crash_test.py), the benchmark tool (me_bench.c) and its prices (prices.json)
doc/           Design documents
scripts/       sync_asnw.sh: copies asnw from its repository, or checks the copy
```

## Key design

- **What the requirements ask of the design:** with balances shared by all markets, the engine can't be split into one independent engine per market, as an exchange that leaves clearing to others can. Here the writers share the memory instead: each market has one writer, and a user's balances have a short lock (see "Locks" and "Freeze" below). And since the binlog records results, not requests, recovery does not repeat the order in which the writers ran, so several of them can run at once.
- **Assets and markets are identified by id:** requests, the binlog and snapshots use only ids. Names exist only in the config files, mapped to ids. To rename an asset or a market, change only the config and restart; binlogs, snapshots and downstream databases, which store ids too, need no change. Replies and output carry both ids and names, so a front end needs no lookup.
- **Threads:** several IO threads receive, send, parse and check requests. Each market is handled by one fixed writer thread, which runs its orders and cancels, so writers never contend for the lock of a market. Deposits and withdrawals go to the shared writers by `user_id`. Read requests go to the reader threads, which build their own replies.
- **Writer groups:** markets can be put in groups with `writer` in `markets.json`. Each group has a writer of its own (BTC and ETH on one, the other top markets on another, say), and the markets of no group are spread evenly over the `writer_num` shared writers. A market is never faster than its one writer, so a group gives a hot market three things:
  - **CPU:** other markets do not take part of its writer's time.
  - **Latency:** it waits only behind its own traffic, not behind a burst or a large sweeping order of another market. This follows from the design; it was not measured.
  - **Cache:** the fewer markets a writer has, the faster it is (see "Benchmark report").
- **Locks:** one read-write lock per market, one short lock per user's balances, and one per business id of `asset.update`. A market's lock is taken for writing only by its own writer, and for reading by the reader threads, the depth thread and the cli. All are the project's own `ut_rwlock`: a thread that finds the lock taken first spins, then sleeps on a futex; writers have priority.
- **Freeze when the order is placed, move when it trades:** placing an order moves what it may spend from available to frozen: the stock for an ask, price × amount of the money for a bid. This is the only step that can fail for want of funds, and it touches one user. A trade then moves the seller's frozen stock to the buyer and the buyer's frozen money to the seller, and the fees to the system user (the buyer's fee comes from its available money, or from the stock it receives if that is not enough). So a trade needs no transaction across users and no rollback: each user is locked, changed and let go in turn. A thread never holds two balance locks, and takes a balance lock only after the market lock, so there is no deadlock. What is left frozen when the order ends goes back to available.
- **Numbers:** amounts and prices are int64 fixed-point numbers (`ut_dec`, a copy of [sdec](https://github.com/haipome/sdec)), each with the precision of its asset or market: a balance with that of its asset, a price with the `price_prec` of its market, an amount with its `amount_prec`. No floating point, and no arbitrary-precision library. Where precisions meet, the direction of each rounding is fixed: price × amount is frozen rounded up, so an order can always pay; a trade's money and its fees are rounded down, so no one pays more than was frozen, and both users move the same amount; what is left frozen goes back when the order ends. Placing an order checks that its amount and its price × amount fit in 10^18 at the precision of their asset, so nothing an order adds up can overflow; a balance is limited by int64 itself (about 92 billion at precision 8), which the precision of an asset must leave room for.
- **Persistence:**
  - **Results, not requests:** the binlog records the results of state changes. Recovery does not re-execute requests, so it does not depend on the fee config, the code version or the order in which the threads ran. Data of assets and markets that are no longer in the config is dropped during recovery.
  - **One thread writes the file:** each writer writes to its own buffer; the binlog thread merges the buffers by sequence number and writes them, so writers never touch the disk. It flushes every 1 ms (configurable); when writing is slow, the backlog of several rounds is combined into one write (group commit).
  - **No half requests:** each write is a segment that contains only whole requests, and recovery replays or discards a whole segment.
  - **Replies wait:** the reply to a write request and its output events are released only after the binlog has written that request.
- **Replies:** writers do not build JSON. After releasing the market lock, a writer only hands raw values such as the order to the IO thread that owns the connection, and the IO thread encodes them.
- **Depth:** the depth thread builds a read-only snapshot of each market every 200 ms (configurable), only if the order book changed, with the markets staggered in time, and then notifies downstream, which pulls it. Queries read the snapshot without the market lock, so within one interval all of them, at any precision, see the same book.
- **Error handling:** if writing the binlog to disk fails, the engine enters a read-only state and refuses every request that would change state, so a restart can recover the state from before the error. If reading a directory fails, the engine refuses to start rather than start from an empty state.

For the detailed design, see [`doc/matchengine_design.md`](doc/matchengine_design.md). The designs of the WebSocket push service, the K-line service and the history service are in [`doc/websocket_design.md`](doc/websocket_design.md), [`doc/kline_design.md`](doc/kline_design.md) and [`doc/history_design.md`](doc/history_design.md): they are implemented, and say what is not yet. Those of the gateways and the index prices, in [`doc/gateway_design.md`](doc/gateway_design.md) and [`doc/index_design.md`](doc/index_design.md), are drafts, of which only the web gateway (`accesshttp/`) is there.

## How the architecture got here

This is the third generation of one engine. Each was enough for its time:

| Generation | Throughput | Threads | Libraries |
|------|------|------|------|
| [viabtc_exchange_server](https://github.com/viabtc/viabtc_exchange_server) (open source) | 20,000 to 30,000 requests/s | One thread runs every request | Mature ones: jansson, mpdecimal, MySQL, Kafka |
| The CoinEx matching engine | 200,000 to 300,000 requests/s | IO, writer and reader threads sharing memory under locks | The same |
| This demo | Millions (see the top of this file) | The same skeleton, a writer for each market, no global lock | Its own: [hijson](https://github.com/haipome/hijson), [sdec](https://github.com/haipome/sdec), `ut_rwlock`; jemalloc |

- **viabtc:** mature libraries kept the risk where it was known, and 20,000 requests/s was far more than the traffic of the time, with no slowdown at the peaks of the market. With one thread the execution is deterministic, so its log could record the requests and replay them.
- **CoinEx:** the framework changed, not the libraries: requests ran on several threads at once, about ten times as fast, which met the needs of production. With several threads the order of execution can't be replayed, so the binlog records results instead.
- **This demo:** an experiment on the limit, after the requirements had become clear (the precision of each asset, the limits of an order and a balance), and once writing and testing a library of one's own had become cheap.

What contributed most to the last step, in order. This is a judgment from the code and from profiles, not a measurement of each change on its own:

1. **The libraries: hijson and sdec.** jansson builds a tree of the JSON before it writes it, and mpdecimal allocates memory for its operations. hijson writes the text directly, and sdec computes on an int64, so most of the allocations leave the hot path, and many cache misses with them.
2. **JSON out of the writers.** A writer only hands raw values to the IO thread of the connection, which builds the reply. The writer, the limit of a market, does less, and holds the market lock for less time.
3. **A writer for each market.** One writer changes a market, so no other writer contends for its lock, and its order book stays in the cache of one core.
4. **Nothing global that every writer writes.** Orders are kept by market only: there is no global table of orders by id and no global list of the orders of a user, and a cancel names its market. The one global index, the markets where a user has orders, changes only when the first order of a user enters a market or the last one leaves.
5. **Locks and memory allocation.** `ut_rwlock` spins before it sleeps, `dict_mt` waits for an entry without holding the table, and jemalloc keeps a free of memory from another thread in a cache of the freeing thread, where glibc takes the lock of the other thread's arena at once.

Besides these, the global lock `binlog_global` is gone, which stopped all threads at every flush and snapshot (see the table below). It counts less for the average throughput than for the tail of the latency.

Items 1, 2 and 5 make one writer faster; items 3 and 4 let the throughput grow with the number of writers.

## Differences from the CoinEx matching engine

The architecture of this demo comes from the CoinEx matching engine. The skeleton is the same: several IO threads, several writer threads and several reader threads sharing memory under locks; the binlog records the results of state changes, and each writer first writes to its own buffer; snapshots are taken with fork; the lock hierarchy rules are also the same. The table below lists only framework differences, not business logic (order types, stop orders, and so on). The CoinEx side follows its internal design notes.

| Aspect | CoinEx | This project |
|------|------|------|
| Identifying assets and markets | Names: requests, the binlog and MySQL all store names such as `BTC` and `BTCUSDT`; renaming requires migrating all data | Ids: requests, the binlog and snapshots use only ids, downstream databases store only ids, and renaming only changes the config; replies and output also carry names |
| Cut points for flush and snapshot | A global read-write lock `binlog_global`: every read or write task holds the read lock for its whole run, and flush (every 0.5 s) and snapshot hold the write lock, so all threads pause periodically | No global lock: a flush is a task posted to each writer, a snapshot is a barrier task, and writers respond between requests |
| Binlog files | On each flush, each writer writes its own file, and recovery merges them; a crash midway can leave only some threads' files written, breaking cross-thread causality | One file ordered by sequence number: buffers are merged before writing and written as crc-protected segments at cut points that do not split a request; recovery applies or discards whole segments |
| Sequence numbers | The directory is switched periodically and the global sequence number resets to zero | Monotonically increasing, never reset; files are named by the sequence number of their first record, and recovery checks for gaps |
| When to reply | Replies as soon as memory is updated; the binlog is flushed every 0.5 s without fsync, so a crash can lose up to 0.5 s of requests that were already replied to | Replies only after the binlog is written (optional fdatasync), so replied requests are not lost; flushed every 1 ms, with group commit |
| Snapshots | Fork inside the global write lock; the child process writes to MySQL | Fork at a barrier without holding locks; the child process writes local files, aligned with the binlog file split |
| Network and replies | `nw_svr_mt`; reply JSON is built inside the market lock | `rpc_svr` (utils, on asnw's `nw_svr`) + asnw's `nw_hub`; writers hand over only raw values, and IO threads encode the JSON |
| Writer assignment | By `user_id % N` | By market; hot markets can be put in writer groups, each with a writer of its own; deposits and withdrawals go to shared writers by user |
| Queues and backpressure | The write queue is unbounded; under backlog, memory keeps growing, and clients never get "busy" | Fixed-length queues that reply "busy" when full; when the binlog lags too far or the output queue is over 80% full, write requests are refused at the entry |
| Output | Writers send directly to Kafka; history and snapshots are written to MySQL | The output thread sends to Kafka only the events of requests the binlog has written; Kafka slow or away makes the engine refuse changes, and a message Kafka refuses for good stops changes until a restart, so none is skipped |
| Locks | `pthread_rwlock`, sleeps right away when the lock is not available | `ut_rwlock`: spins first, then sleeps on a futex |
| `dict_mt` | Waits for the entry lock while holding the table lock, so one busy entry can block the whole table | Pins the entry and releases the table lock first, then waits for the entry lock |
| Memory allocation | glibc; every balance lock acquisition mallocs and frees an entry | jemalloc; cross-thread frees inside the lock no longer wait for the arena lock |
| Depth | Reader threads compute it at query time under the market lock; downstream polls periodically | The depth thread builds a snapshot every 200 ms, only if the order book changed, and notifies downstream; queries read only the snapshot |
| Numbers | mpdecimal (`mpd_t`), arbitrary precision | int64 fixed-point numbers (`ut_dec`) with a fixed precision per asset; placing an order checks that the coefficient does not exceed 10^18 (10 billion for an asset with precision 8) |

The persistence differences (rows two to six) remove global pauses, keep the state consistent after a crash, and ensure replied requests are not lost. The differences in thread handoff and locks shorten how long the market lock is held and reduce contention. The differences in backpressure and output make the engine refuse clearly under overload, instead of losing data or letting memory keep growing.

## License

MIT, see [LICENSE](LICENSE). The copies of [asnw](https://github.com/haipome/asnw), [sdec](https://github.com/haipome/sdec) and [hijson](https://github.com/haipome/hijson) in it are MIT too.
