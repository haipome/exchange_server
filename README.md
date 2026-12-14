# exchange_server

A demo of a spot matching engine. It implements only a limited, incomplete set of features. Its purpose is an experiment: **can a matching engine handle a million requests per second while keeping full persistence?**

The result is yes. On a 16-core machine, the matching engine handled **1.51 million requests/s** (760,000 order placements/s and 752,000 cancellations/s), with a p99 latency of 4.2 ms at full load. Every state change was written to the binlog, and nothing was lost. With 100 markets that simulate real traffic (concentrated at the top, spread out in the long tail), it reached 1.63 million requests/s. With a dedicated writer for each of the top two markets, it reached 1.71 million requests/s. See "Benchmark report" below.

This is not a trading system that can go to production as is. See "Not implemented" below.

## Benchmark report

**Environment:** AWS, 16-core Intel Xeon 6975P-C, 30 GB memory, gcc 15.2 `-O2`, linked with jemalloc. The benchmark tool `me_bench` and the engine run on the same machine, over loopback. 10,000 users, 16 connections × 100 requests in flight each. 1% of orders trade; the rest are cancelled to keep the number of resting orders stable. Each run lasts 20 seconds; each configuration is run twice and averaged (the two runs mostly differ by less than 2%). The binlog is flushed every 50 ms without fsync, and replies do not wait for the binlog (this was later changed so that they wait; see "Limitations" below). No run had request errors, and the binlog was fully written. Engine version `8411dd6`.

| Scenario | IO / writer threads | Throughput (requests/s) | p99 (ms) | Bottleneck |
|------|------|------|------|------|
| 10 markets, even distribution, 5000 resting orders per side | 4 / 1 | 563,000 | 3.2 | Writer thread |
| Same as above | 4 / 2 | 1.102 million | 3.4 | IO threads |
| Same as above | 8 / 8 | **1.512 million** | 4.2 | Machine CPU (8% idle) |
| 100 markets, Zipf distribution (top market 19%) | 8 / 8 | 1.631 million | 4.3 | Machine CPU |
| Same as above, dedicated writers for BTC and ETH | 8 / 2 dedicated + 6 shared | **1.706 million** | 4.4 | Machine CPU |
| 100 markets, even distribution, 1 million resting orders in total | 8 / 8 | 1.285 million | 5.9 | No thread saturated, possibly cache |
| 1 market | 8 / 1 | 729,000 | 3.6 | Writer thread |

Conclusions:

- **One writer thread is roughly one core, 520,000 to 730,000 requests/s.** A market is handled by only one writer, so the limit of a single market is the capacity of one writer. The number of writers does not change it (714,000 with 8 writers).
- **Writers are assigned by market, not by user.** Compared with the old version that assigned by user (`db8a01e`), a single market is 53% faster (468,000 → 714,000; lock waits dropped from 10.25 million to 77,000), and multiple markets are 10% to 16% faster. The cost: requests from the same user to different markets are not guaranteed to run in arrival order.
- **More IO threads are not always better.** Once the writers are saturated, going from 4 to 8 IO threads lowers throughput by 7% (1 writer) to 25% (2 writers). The cause was not found.
- **The trade ratio and the depth interval have little effect.** Lowering trades from 1% to 0% raises throughput by 6%. Depth intervals of 200 ms and 2000 ms give the same throughput (each snapshot walks at most 1000 resting orders per side).
- **Dedicated writers for the top markets add only 4% to 5% when the CPU is fully used.** On a larger machine, the overall limit is about the capacity of one writer divided by the traffic share of the top market. Estimated with the Zipf distribution: about 3.7 million for 100 markets and about 5.4 million for 1000 markets (not tested).
- **Latency is measured in a closed loop.** It is roughly the number of requests in flight divided by throughput, so it reflects queue length.

Limitations:

- **Not re-tested after replies started waiting for the binlog.** Each write request waits about one more flush interval (1 ms), so a closed-loop benchmark needs more requests in flight. On a 4-core machine with 4 × 1000 in flight, throughput was the same before and after the change (410,000 and 430,000). The latency of a single request-reply rose from 0.09 ms to 1.16 ms.
- Loopback has no network overhead, which makes the results optimistic. The benchmark tool competes with the engine for CPU, which makes them conservative.
- Not tested: many connections with few requests in flight each, and large orders that sweep several price levels at once.

Commands for each scenario (the numbers of writer threads and IO threads are set by `writer_num` and `svr.thread_count` in the config; the 100 markets must be configured in `markets.json`, named as described in "Quick start" below):

```
./me_bench -c 16 -w 100 -s 20 -x 1 -m 10 -d 5000                        # 10 markets
./me_bench -c 16 -w 100 -s 20 -W 5 -x 1 -m 100 -d 5000 -D 200 -Z 1      # 100 markets, Zipf distribution
./me_bench -c 16 -w 100 -s 20 -W 5 -x 1 -m 100 -d 5000                  # 100 markets, even distribution
./me_bench -c 16 -w 100 -s 20 -x 1 -m 1 -d 5000                         # 1 market
```

For the usage of the benchmark tool, see `matchengine/README.md`.

## What is implemented

- **Orders:** place and cancel limit orders; market orders (fill level by level against the other side's prices, up to a price at most 5% (configurable) from the best price; they do not rest in the book, and the remainder is returned). Matching is by price priority, then time priority.
- **Balances:** each user has an available and a frozen part for each asset. Deposits and withdrawals are deduplicated by business id.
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
- **Thread model:** several IO threads receive, send, parse and check requests. Order placement and cancellation are routed by market to a fixed writer thread. A market is handled by only one writer, so there is no contention between writers on the market lock. A hot market can set `dedicated` in `markets.json` to get a dedicated writer; the other markets share `writer_num` writers. Deposits and withdrawals go to shared writers by `user_id`. Read requests are handled by reader threads, which build their own replies.
- **Locks:** one read-write lock per market, and one short lock per user's balances. These locks are the project's own `ut_rwlock`: when the lock is not available, a thread first spins, then sleeps on a futex; writers have priority. Measured with 2 writers contending for the same market, throughput is 30%–50% higher than with `pthread_rwlock`; with 1 writer the two are equal.
- **Numbers:** amounts and prices are int64 fixed-point numbers (`ut_dec`, a copy of [sdec](https://github.com/haipome/sdec)), with a fixed precision per asset. No floating point, and no arbitrary-precision library.
- **Persistence:** the binlog records the results of state changes, not the requests themselves. Recovery does not re-execute requests, so it does not depend on the fee config, the code version or the execution order across threads. Data of assets and markets that are delisted in the config is discarded during recovery. Each writer first writes to its own buffer; a separate binlog thread merges the buffers by sequence number and writes the file, so writers never touch the disk. Each write is a segment that contains only whole requests. Recovery replays or discards a whole segment, so a crash never restores half a request. The reply to a write request and its output events are released only after the binlog has written that request. The binlog is flushed every 1 ms (configurable); when writing is slow, the backlog of several rounds is combined into one write (group commit).
- **Replies:** writers do not build JSON. After releasing the market lock, a writer only hands raw values such as the order to the IO thread that owns the connection, and the IO thread encodes them. This reduces the work on the writer.
- **Depth:** the depth thread builds a read-only snapshot of each market every 200 ms (configurable), only if the order book changed, with the markets staggered in time. After building it, the thread notifies downstream on the depth notification port, and downstream pulls it. Queries read the snapshot without taking the market lock. Within one interval, queries at any precision all come from the same snapshot.
- **Error handling:** if writing the binlog to disk fails, the engine enters a read-only state and refuses every request that would change state, so a restart can recover the state from before the error. If reading a directory fails, the engine refuses to start rather than start from an empty state.

For the detailed design, see [`doc/matchengine_design.md`](doc/matchengine_design.md). The design draft of the WebSocket push service is in [`doc/websocket_design.md`](doc/websocket_design.md); it is not implemented yet.

## Differences from the CoinEx matching engine

The architecture of this demo comes from the CoinEx matching engine ([coinex_exchange_server](https://github.com/haipome/coinex_exchange_server)). The skeleton is the same: several IO threads, several writer threads and several reader threads sharing memory under locks; the binlog records the results of state changes, and each writer first writes to its own buffer; snapshots are taken with fork; the lock hierarchy rules are also the same. The table below lists only framework differences, not business logic (order types, stop orders, and so on). The CoinEx side follows `doc/matchengine_concurrency.md` in its repository.

| Aspect | CoinEx | This project |
|------|------|------|
| Identifying assets and markets | Names: requests, the binlog and MySQL all store names such as `BTC` and `BTCUSDT`; renaming requires migrating all data | Ids: requests, the binlog and snapshots use only ids, downstream databases store only ids, and renaming only changes the config; replies and output also carry names |
| Cut points for flush and snapshot | A global read-write lock `binlog_global`: every read or write task holds the read lock for its whole run, and flush (every 0.5 s) and snapshot hold the write lock, so all threads pause periodically | No global lock: a flush is a task posted to each writer, a snapshot is a barrier task, and writers respond between requests |
| Binlog files | On each flush, each writer writes its own file, and recovery merges them; a crash midway can leave only some threads' files written, breaking cross-thread causality | One file ordered by sequence number: buffers are merged before writing and written as crc-protected segments at cut points that do not split a request; recovery applies or discards whole segments |
| Sequence numbers | The directory is switched periodically and the global sequence number resets to zero | Monotonically increasing, never reset; files are named by the sequence number of their first record, and recovery checks for gaps |
| When to reply | Replies as soon as memory is updated; the binlog is flushed every 0.5 s without fsync, so a crash can lose up to 0.5 s of requests that were already replied to | Replies only after the binlog is written (optional fdatasync), so replied requests are not lost; flushed every 1 ms, with group commit |
| Snapshots | Fork inside the global write lock; the child process writes to MySQL | Fork at a barrier without holding locks; the child process writes local files, aligned with the binlog file split |
| Network and replies | `nw_svr_mt`; reply JSON is built inside the market lock | asnw's `rpc_svr` + `nw_hub`; writers hand over only raw values, and IO threads encode the JSON |
| Writer assignment | By `user_id % N` | By market; a hot market can have a dedicated writer; deposits and withdrawals go to shared writers by user |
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

cd matchengine && ./matchengine config.json &              # start (first edit the paths in config.json as needed)
cd ../test && make
./me_bench -p 7316 -c 16 -w 100 -s 20 -x 1 -m 4 -d 5000    # benchmark, see ./me_bench --help for options
```

The first 4 markets the benchmark tool uses are BTCUSDT, ETHUSDT, BCHUSDT and LTCUSDT. With more than 4, the 5th and later are numbered copies of these markets (BTCUSDT4, ETHUSDT5, ...), and markets with those names must first be added to `markets.json`. The experiments above configured 10 and 100 markets this way.

For the interface, config and command line, see [`matchengine/README.md`](matchengine/README.md). Before contributing, read [`AGENTS.md`](AGENTS.md), which describes the code style and testing requirements of this repository.
