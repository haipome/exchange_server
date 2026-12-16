# exchange_server

A demo of a spot matching engine. It implements only a limited, incomplete set of features. Its purpose is an experiment: **can a matching engine handle a million requests per second while keeping full persistence?**

The result is yes. On a machine with 32 Graviton5 cores, with the benchmark tool on a second machine in the same subnet, the matching engine handled **3.56 million requests/s** with 12 writer threads (1.79 million order placements/s and 1.77 million cancellations/s). Every reply was sent only after its request had been written to the binlog, and nothing was lost. At that point the limit was the machine's network bandwidth, not its CPU. A single market is handled by one writer, and reached 1.15 million requests/s. On a 64-core machine shared with the benchmark tool, it handled **4 million requests/s** with about 100 markets and 16 writer threads, and **5.4 million requests/s** on average with 16 markets, each with a writer thread of its own. See "Benchmark report" below.

This is not a trading system that can go to production as is. See "Not implemented" below.

## Benchmark report

There are two sets of runs: the engine and the benchmark tool on two 32-core machines, and both on one 64-core machine, with up to 100 markets.

### Two 32-core machines, up to 24 markets

**Environment:**

- **Machines:** the engine runs on an AWS c9g.8xlarge, 32 cores of Graviton5 (Neoverse-V3, no hyper-threading: each vCPU is a physical core), 61 GB memory. The benchmark tool `me_bench` runs on a second machine of the same type in the same subnet.
- **Build:** gcc 15.2 `-O2`, linked with jemalloc. Engine version `c2aa273`.
- **Config:** default values. The binlog is flushed every 1 ms without fsync, and replies wait for the binlog. Depth snapshots every 200 ms, at most 1000 resting orders per side.
- **Load:** 10,000 users. 64 connections on 16 threads, 200 requests in flight on each (12,800 in all). 1% of orders trade; cancels keep 5000 resting orders per side in each market.
- **Markets:** 24, with orders spread evenly, unless noted otherwise. 24 divides evenly by 1, 2, 4, 8 and 12, so every writer has the same number of markets. The writer groups of `markets.json` are not used: all markets are on the shared writers.
- **Runs:** 20 seconds each, after 5 seconds of warmup. Each configuration was run twice and averaged; the two runs differ by at most 6%. Before each run the engine was stopped, its data directory cleared, and the engine started again. Per-thread CPU, network traffic and AWS's network allowance counters were sampled for 4 seconds during each run.

No run had request errors or writes refused because the binlog lagged. The binlog was fully written, and all queues were empty at the end.

| Writers / IO threads | Markets | Throughput (requests/s) | vs 1 writer, 24 markets | p99 (ms) | Writer CPU | IO thread CPU | Binlog thread | Engine machine idle | Outbound network |
|------|------|------|------|------|------|------|------|------|------|
| 1 / 4 | **1** | **1.146 million** | — | 12.8 | 99.9% | 24%–26% | 12% | 93% | 4.0 Gbit/s |
| 1 / 4 | 24 | 630,000 | ×1.00 | 22.1 | 99% | 15%–17% | 7% | 94% | 2.2 Gbit/s |
| 2 / 4 | 24 | 1.163 million | ×1.85 | 15.6 | 94%–99% | 36%–45% | 17% | 88% | 4.2 Gbit/s |
| 4 / 6 | 24 | 2.042 million | ×3.24 | 10.3 | 84%–99% | 43%–61% | 28% | 77% | 7.5 Gbit/s |
| 8 / 12 | 24 | 3.415 million | ×5.42 | 5.6 | 79%–94% | 37%–56% | 50% | 55% | 12.2 Gbit/s, throttling begins |
| 12 / 18 | 24 | **3.559 million** | ×5.65 | 5.7 | 65%–76% | 32%–39% | 60% | 47% | 12.8 Gbit/s, throttled |

Conclusions:

- **Up to 4 writers, the writers are the bottleneck.** 2 writers give ×1.85 and 4 give ×3.24. Each core is a physical core, so threads do not share a core.
- **With 12 writers the limit is the network, not the CPU.** Outbound traffic was 12.8 Gbit/s and AWS's `bw_out_allowance_exceeded` counter grew during the runs, while the writers were at 65% to 76% and the machine was 47% idle. With 400 requests in flight per connection, throughput was only 2% higher, 3.63 million, and the counter grew about 50 times as fast. The counter already grew with 8 writers, so the ×5.42 and ×5.65 are held down by the network too: the engine itself can go further on a size with more network bandwidth. A reply to an order or a cancel is about 360 bytes of JSON plus a 40-byte rpc header; with TCP/IP on top, about 450 bytes leave the machine per request (12.8 Gbit/s ÷ 3.56 million).
- **The more markets a writer has, the slower it is.** With one writer, single 12-second runs gave:

  | Markets | 1 | 4 | 10 | 24 |
  |------|------|------|------|------|
  | Throughput (requests/s) | 1,151,000 | 959,000 | 747,000 | 636,000 |

  In `perf`, the skip list search of the order book (`search`, `bid_compare`, `ask_compare`) and the order lookups (`find`) take 45% of the writer's time with 1 market, and 53% with 24 markets. With 24 markets the writer works on about 250,000 resting orders instead of 16,500. Cache misses are the likely cause; they were not measured.
- **The limit of a single market is the capacity of one writer, about 1.15 million requests/s here.** A market is handled by only one writer, so more writers do not raise it.
- **Faster than the version before.** `27df936` on the same two machines, two runs each: 924,000 with one writer on 1 market (now +24%), 443,000 with one writer on 24 markets (+42%), 3.10 million with 8 writers (+10%) and 3.39 million with 12 (+5%, at the network limit in both). The two runs of `27df936` on 1 market differ by 10%, so the +24% is approximate.
- **Latency is measured in a closed loop.** It is roughly the 12,800 requests in flight divided by throughput, so it reflects queue length. The p99 of 13 to 22 ms with one writer does not mean that a single request is slow.

Limitations:

- The two machines are in the same subnet, so network latency is low. A real deployment, with gateways in front of the engine, adds overhead.
- The binlog thread is a single thread, at 60% with 12 writers. If its load keeps growing in proportion to throughput (not measured), it becomes the next limit at around 6 million requests/s, before the writers do on a machine with enough cores and network.
- Not tested: a size with more network bandwidth (to find the CPU limit with 12 or more writers), many connections with few requests in flight each, large orders that sweep several price levels at once, uneven traffic across markets, writer groups, and `binlog_fsync` on.

Commands (the numbers of writer threads and IO threads are set by `writer_num` and `svr.thread_count` in the config; the 24 markets must be configured in `markets.json`, named as described in "Quick start" below):

```
./me_bench -h ENGINE_IP -c 64 -t 16 -w 200 -s 20 -W 5 -x 1 -m 24 -d 5000   # 24 markets
./me_bench -h ENGINE_IP -c 64 -t 16 -w 200 -s 20 -W 5 -x 1 -m 1 -d 5000    # 1 market
```

### One 64-core machine, up to 100 markets

**What differs from the runs above:**

- **Machine:** one AWS c9g.16xlarge, 64 cores of Graviton5 in two NUMA nodes of 32, 123 GB memory. `me_bench` runs on the same machine, over loopback, so the network card is not a limit. Unless noted, the engine and `me_bench` each have cores of their own.
- **Version:** an older engine than in the runs above, so the two sets cannot be compared directly.
- **Load:** 60 or 64 connections, with 200 to 800 requests in flight on each. Orders are spread evenly over the markets unless noted.
- **Runs:** 20 seconds each, after 5 seconds of warmup, twice for each configuration and averaged, unless noted. No run had request errors or refused writes.

#### Scaling with writers

24 markets, the engine on one NUMA node:

| Writers / IO threads | In flight per connection | Throughput (requests/s) | p99 (ms) | Writer CPU | Binlog thread |
|------|------|------|------|------|------|
| 1 / 4, **1 market** | 200 | 969,000 | 20.6 | 99.9% | 10% |
| 1 / 4 | 200 | 484,000 | 32.8 | 99% | 5% |
| 2 / 4 | 200 | 936,000 | 19.8 | 98%–99% | 14% |
| 4 / 6 | 200 | 1.614 million | 13.6 | 88%–96% | 21% |
| 8 / 12 | 200 | 3.180 million | 6.9 | 89%–97% | 42% |
| 12 / 18 | 200 | 3.766 million | 6.1 | 81%–86% | 54% |
| 12 / 18 | 400 | **4.686 million** | 8.3 | 95%–99% | 68% |

#### Number of markets

400 requests in flight per connection. With 96 markets, every user has a balance in all 96 assets; with 24 and 48, in 5.

| Writers / IO threads | Engine cores | 24 markets | 48 markets | 96 markets |
|------|------|------|------|------|
| 12 / 18 | 32, one NUMA node | 4.686 million | 4.186 million | 3.702 million |
| 16 / 24 | 48 | not tested | 4.307 million | **4.020 million** |

With 96 markets, more IO threads did not help: 12 / 24 did 3.443 million at best, and 16 / 32 did 3.957 million.

#### Hot markets on writers of their own

100 markets, 16 writers and 24 IO threads on 48 cores, 400 requests in flight per connection. BTCUSDT and ETHUSDT are each in a writer group of their own and get 8% of the orders each; the other 98 markets share the other 14 writers and the rest of the orders, evenly.

| Throughput (requests/s) | p99 (ms) | BTC and ETH writers | Other writers | Binlog thread |
|------|------|------|------|------|
| **4.072 million** | 9.4 | 98%–99% | 91%–98% | 67%–69% |

#### Highest throughput

Here every thread is pinned to cores with `taskset`, the writers and the binlog thread all on one NUMA node. The engine has no option for this yet.

| Configuration | Runs | Average throughput (range) | p99 (ms) | Binlog thread |
|------|------|------|------|------|
| 20 writers / 30 IO threads, 92 markets, BTC and ETH with 6.5% of the orders each, on writers of their own | 2 | 4.74 million (4.68 to 4.81) | 11.5–11.9 | 86%–88% |
| 16 / 32, 16 markets, the same users on all markets | 4 | 5.21 million (5.04 to 5.40) | 13.8–15.2 | 86%–93% |
| 16 / 32, 16 markets, each with users of its own | 4 | **5.42 million** (4.67 to 5.67) | 12.7–17.3 | 78%–96% |

Conclusions:

- **The writers are the first limit, the binlog thread the next.** The binlog is written by one thread, which was at 95% to 96% CPU at 5.67 million requests/s.
- **The writers belong on one NUMA node.** With 12 writers, an engine split over both nodes was 20% slower. With 20 writers, single short runs gave 4.55 million on one node and 3.92 million on two.
- **The more markets a writer has, the slower it is,** and a market is never faster than its one writer.

Commands (`writer_num` and `svr.thread_count` are set in the config, the cores with `taskset`):

```
./me_bench -c 64 -t 16 -w 400 -s 20 -W 5 -x 1 -m 24 -d 5000                        # 24 markets, copies of 4
./me_bench -P prices.json -c 64 -t 16 -w 400 -s 20 -W 5 -x 1 -d 5000 -H 8,8        # the markets of markets.json, BTC and ETH hot
./me_bench -P prices.json -c 64 -t 16 -w 800 -s 20 -W 5 -x 1 -d 5000 -m 16 -U      # 16 markets, each with users of its own
```

For the usage of the benchmark tool, see `matchengine/README.md`.

## What is implemented

- **Orders:** place and cancel limit orders; market orders (fill level by level against the other side's prices, up to a price at most 5% (configurable) from the best price; they do not rest in the book, and the remainder is returned). Matching is by price priority, then time priority.
- **Balances:** each user has an available and a frozen part for each asset. Deposits and withdrawals are deduplicated by (user_id, asset_id, business, business_id).
- **Fees:** maker and taker fee rates are set per user. The special fee table can be reloaded at runtime.
- **Queries:** balance, depth (can be merged by price step, with a version number), open orders, market status.
- **Persistence:** the binlog records every state change, plus periodic snapshots. On restart, the engine loads the snapshot and then replays the binlog after it. The reply to a write request is sent only after the binlog is written. If the reply says success, the change survives a process crash; a request with no reply may be lost. By default there is no fsync (`binlog_fsync`). On power loss, data already handed to the OS but not yet on disk is also lost. With the option on, replies wait for `fdatasync` to finish.
- **Output:** orders, trades and balance history are written to local JSON files, split by hour.
- **Operations:** a command-line interface to view status, suspend or resume a market, reload fee rates, take a snapshot now, and change the log level.

## Not implemented

- Order types such as stop orders, maker-only, IOC/FOK; self-trade prevention;
- Margin, futures, options;
- Hot primary/standby failover (it is a single machine now, and recovers by restarting);
- Output to message queues such as Kafka;
- Market data and WebSocket push (a design draft exists, see [`doc/websocket_design.md`](doc/websocket_design.md)), gateway, authentication;
- Monitoring metrics, reconciliation tools.

## Key design

- **Assets and markets are identified by id:** requests, the binlog and snapshots use only ids. Names exist only in the config files, mapped to ids. Downstream databases also store only ids. To rename an asset or a market, change only `assets.json` and `markets.json` and restart; existing binlogs, snapshots and databases need no change. Replies and output carry both ids and names, so a front end can show names to users directly without another lookup.
- **Thread model:** several IO threads receive, send, parse and check requests. Order placement and cancellation are routed by market to a fixed writer thread. A market is handled by only one writer, so there is no contention between writers on the market lock. Markets can be put in writer groups with `writer` in `markets.json`: each group has a writer of its own (BTC and ETH on one, the other top markets on another, say), and the markets of no group are spread evenly over `writer_num` shared writers. Deposits and withdrawals go to shared writers by `user_id`. Read requests are handled by reader threads, which build their own replies.
- **What a writer of its own buys:** the gains of one market per writer (no contention on the market lock, a book that stays on one core) come from routing by market, shared writers included. A writer group adds three things, most important first:
  - **CPU for the hot markets.** A market can never go faster than its one writer. On a shared writer, the long-tail markets take part of that writer's CPU, and lower the ceiling of the hot market with it. In an earlier benchmark (100 markets, Zipf traffic, 16 vCPUs), BTC's writer was at 87% while it also handled twenty-odd long-tail markets, and at 66% once BTC had it alone; throughput rose 4% to 5%, little because the machine's CPU was already used up.
  - **Latency.** A writer runs its requests one after another, so a burst or a large sweeping order in another market of the same writer delays the hot market's orders. On a writer of its own, a market waits only behind its own traffic. This follows from the design; it was not measured.
  - **Cache.** The fewer markets a writer has, the faster it is: one writer did 1,151,000 requests/s on 1 market and 636,000 on 24 (see "Benchmark report"), and the order book searches went from 45% to 53% of its time in `perf`. With 24 markets it works on about 250,000 resting orders instead of 16,500, so cache misses are the likely cause; they were not measured.

  With a limited number of cores, groups spend them by traffic: BTC and ETH on one writer, the other top markets on another, the long tail on the shared writers.
- **Locks:** one read-write lock per market, one short lock per user's balances, and one per business id of `asset.update`. These locks are the project's own `ut_rwlock`: when the lock is not available, a thread first spins, then sleeps on a futex; writers have priority. A market's lock is taken for writing only by its own writer, so writers do not contend for it; the market lock is shared only with the reader threads, the depth thread and the cli, which take it for reading.
- **Freeze when the order is placed, move when it trades:** at its core the engine has two tables, the balances of the users and the markets, with one lock per user and one per market. Placing an order moves what it may spend from available to frozen: the stock for an ask, price × amount of the money for a bid. This is the only step that checks a balance and can fail, and it touches one user. A trade then only moves what is frozen already: the seller's frozen stock to the buyer, the buyer's frozen money to the seller, the fees to the system user. It cannot fail for want of funds, so it needs no transaction across users and no rollback: each user is locked, changed and let go in turn, and a thread never holds two balance locks. There is no lock order to keep, so no deadlock; and the market lock is always taken before a balance lock, never after. What is left frozen when the order ends (filled at a better price than its own, or cancelled) goes back to available.
- **Numbers:** amounts and prices are int64 fixed-point numbers (`ut_dec`, a copy of [sdec](https://github.com/haipome/sdec)), with a fixed precision per asset. No floating point, and no arbitrary-precision library.
- **Persistence:** the binlog records the results of state changes, not the requests themselves. Recovery does not re-execute requests, so it does not depend on the fee config, the code version or the execution order across threads. Data of assets and markets that are delisted in the config is discarded during recovery. Each writer first writes to its own buffer; a separate binlog thread merges the buffers by sequence number and writes the file, so writers never touch the disk. Each write is a segment that contains only whole requests. Recovery replays or discards a whole segment, so a crash never restores half a request. The reply to a write request and its output events are released only after the binlog has written that request. The binlog is flushed every 1 ms (configurable); when writing is slow, the backlog of several rounds is combined into one write (group commit).
- **Replies:** writers do not build JSON. After releasing the market lock, a writer only hands raw values such as the order to the IO thread that owns the connection, and the IO thread encodes them. This reduces the work on the writer.
- **Depth:** the depth thread builds a read-only snapshot of each market every 200 ms (configurable), only if the order book changed, with the markets staggered in time. After building it, the thread notifies downstream on the depth notification port, and downstream pulls it. Queries read the snapshot without taking the market lock. Within one interval, queries at any precision all come from the same snapshot.
- **Error handling:** if writing the binlog to disk fails, the engine enters a read-only state and refuses every request that would change state, so a restart can recover the state from before the error. If reading a directory fails, the engine refuses to start rather than start from an empty state.

For the detailed design, see [`doc/matchengine_design.md`](doc/matchengine_design.md). The design draft of the WebSocket push service is in [`doc/websocket_design.md`](doc/websocket_design.md); it is not implemented yet.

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
| Output | Writers send directly to Kafka; history and snapshots are written to MySQL | The output thread writes local JSON files and releases events only after the binlog has written them, so nothing is lost |
| Locks | `pthread_rwlock`, sleeps right away when the lock is not available | `ut_rwlock`: spins first, then sleeps on a futex |
| `dict_mt` | Waits for the entry lock while holding the table lock, so one busy entry can block the whole table | Pins the entry and releases the table lock first, then waits for the entry lock |
| Memory allocation | glibc; every balance lock acquisition mallocs and frees an entry | jemalloc; cross-thread frees inside the lock no longer wait for the arena lock |
| Depth | Reader threads compute it at query time under the market lock; downstream polls periodically | The depth thread builds a snapshot every 200 ms, only if the order book changed, and notifies downstream; queries read only the snapshot |
| Numbers | mpdecimal (`mpd_t`), arbitrary precision | int64 fixed-point numbers (`ut_dec`) with a fixed precision per asset; placing an order checks that the coefficient does not exceed 10^18 (10 billion for an asset with precision 8) |

Assets and markets use ids so that names can be changed at any time. The persistence differences (rows two to six) remove global pauses, keep the state consistent after a crash, and ensure replied requests are not lost. The differences in thread handoff and locks shorten how long the market lock is held and reduce contention. The differences in backpressure and output make the engine refuse clearly under overload, instead of losing data or letting memory keep growing.

## Layout

```
asnw/          Network framework: multithreaded server, client, task queue, WebSocket, etc., based on libev
utils/         Common components: fixed-point numbers, dictionary, skip list, JSON, logging, config, rpc protocol, read-write lock, crash signal handling
matchengine/   Matching engine
test/          Functional test (me_test.py), crash test (me_crash_test.py) and the benchmark tool (me_bench.c)
doc/           Design documents
```

## Quick start

Requires libev, zlib and jemalloc (`apt-get install libev-dev zlib1g-dev libjemalloc-dev`), and Python 3 (to run the functional test).

```
cd matchengine && make && cd ..
python3 test/me_test.py matchengine/matchengine            # functional test, including restart recovery

(cd matchengine && ./matchengine config.json &)            # start (first edit the paths in config.json as needed)
cd test && make
./me_bench -p 7316 -c 16 -w 100 -s 20 -x 1 -m 4 -d 5000    # benchmark, see ./me_bench --help for options
```

The first 4 markets the benchmark tool uses are BTCUSDT, ETHUSDT, BCHUSDT and LTCUSDT. With more than 4, the 5th and later are numbered copies of these markets (BTCUSDT4, ETHUSDT5, ...), and markets with those names must first be added to `markets.json`, with the same stock, money and precisions as the market they copy. The benchmarks with 24 markets configured them this way. To use the 92 markets of `markets.json` instead, pass `-P prices.json`.

For the interface, config and command line, see [`matchengine/README.md`](matchengine/README.md). Before contributing, read [`AGENTS.md`](AGENTS.md), which describes the code style and testing requirements of this repository.
