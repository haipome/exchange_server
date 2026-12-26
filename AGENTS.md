# exchange_server: notes for coding agents

A demo implementation of a spot matching engine (`matchengine/`), an HTTP entry to it (`accesshttp/`), market data and a user's own over WebSocket (`accessws/`), the history of users (`historywriter/`, `historyreader/`), K-lines and tickers (`klinewriter/`, `klinereader/`), and the general-purpose libraries it uses: the network framework `asnw/` and the utility library `utils/`. The design is in `doc/matchengine_design.md` (the history is in `doc/history_design.md`, the K-lines in `doc/kline_design.md`, the WebSocket push in `doc/websocket_design.md`; drafts of the gateways and the index prices are in `doc/gateway_design.md` and `doc/index_design.md`), and usage is in `matchengine/README.md`. asnw has its own notes in `asnw/AGENTS.md`.

This repository is a demo: it keeps only the core features. Do not add anything that is not core.

## Code style

The most important rule: **clarity matters more than brevity. A few more lines are fine; what matters is that the reader understands the code at a glance.**

### 1. One thing per line, no hidden control flow

- Do not chain several calls with side effects in one condition (`a() < 0 || b() < 0 || ...`). Give each step its own check, with its own error and its own cleanup.
- Do not use the ternary operator to choose between two function calls. Use if/else instead.
- Do not assign inside a compound condition. For example, do not write `while (x && (node = next()) != NULL)`; move the fetch into the loop body, and break when there is nothing to fetch.
- Do not bury `i++` or `n++` inside another expression.
- Exception: a plain iterator loop `while ((e = dict_next(&iter)) != NULL)` can stay. It is the standard idiom, and the condition does only one thing: "get the next one".

```c
/* don't */
if ((write ? writer_post_market(task->market, task, size) : reader_post(task, size)) < 0)
    reply_error(task, ERR_SERVICE_BUSY);

/* do */
int posted;
if (write)
    posted = writer_post_market(task->market, task, size);
else
    posted = reader_post(task, size);
if (posted < 0)
    reply_error(task, ERR_SERVICE_BUSY);
```

### 2. Steps that run in order: check each step on its own

For operations such as init, create, register and write, where each step runs only if the previous one succeeded, use one if per step, each with its own error message. For example, the startup in `me_main.c`:

```c
if (init_asset(settings.assets_path) < 0)
    return fail("assets: see stderr");
if (init_market(settings.markets_path) < 0)
    return fail("markets: see stderr");
```

### 3. Read item by item, with the error macros of ut_misc.h

- Reading config and decoding binlog records both read one field per line.
- When a read function just returns on failure, use `ERR_RET_LN(x)`. On failure it returns the negative line number, which shows which item failed.
- When a failure also needs cleanup, use `ERR_GOTO(x, label)` to jump to the single exit at the end of the function.
- Put the field reads of one object in a small function (`read_market`, `read_asset`, `read_rate`, `read_settings`), so the caller checks only once.

```c
static int read_asset(const json_val *node, asset_t *a, char **name)
{
    ERR_RET_LN(read_cfg_uint32(node, "id", &a->id, true, 0));
    ERR_RET_LN(read_cfg_str(node, "name", name, true, NULL));
    ERR_RET_LN(read_cfg_int(node, "prec", &a->prec, true, 0));
    return 0;
}
```

### 4. Check request parameters one by one

Before each parameter, a one-line comment says what it is and what its limits are, followed by its own read and checks. Use `has_param` for optional parameters. See the `check_*` functions in `me_server.c`:

```c
/* side: 1 ask, 2 bid */
if (jsonrpc_get_uint32(params, 2, &task->put.side) < 0)
    return ERR_INVALID_ARGUMENT;
if (task->put.side != MARKET_ORDER_SIDE_ASK && task->put.side != MARKET_ORDER_SIDE_BID)
    return ERR_INVALID_ARGUMENT;
```

### 5. Branch by command or type: a switch, and one function per case

Request commands, task types, binlog record types, output event types and reply kinds all use a switch that dispatches to one function per kind (`do_put_limit`, `apply_balance`, `text_trade`, ...). Do not use an if chain, and do not write the handling logic directly in the case.

### 6. No nested struct definitions

- Define each struct on its own at the top level.
- When you need a union, its members use struct types that are already defined; do not write a struct inline inside the union. See `me_task` and `task_funds`, `task_put`, etc. in `me_server.h`.
- Different kinds of events and records can each have their own struct, with the type as the first field, and a switch on the type. See `me_message.c`.

### 7. File layout

A .c file contains, in order: a header comment, includes, macros, type definitions, **all global variables** (static ones included), functions. Do not scatter global variables between functions. A static variable used in only one function (for example a thread-local buffer) can stay in that function.

When a file has code that runs on several threads, make it plain which thread runs what: the header comment lists the threads and the part each one runs, the functions are grouped by thread under a section comment each, and the globals are grouped by who uses them (one thread only, set at the start and only read after, or shared and accessed atomically). See `me_binlog.c`, `me_snapshot.c`, `me_writer.c` and `me_depth.c`.

### 8. Naming

- Files under utils start with `ut_`, files under matchengine with `me_`, files under accesshttp with `ah_`, files under accessws with `aw_`, files under historywriter with `hw_`, files under historyreader with `hr_`, files under klinewriter with `kw_`, files under klinereader with `kr_`.
- The public functions of a module take the module name as a prefix: `order_put_limit`, `market_get_id`, `depth_get`, `binlog_order`.
- Use single-letter variable names only in small scopes of ten lines or fewer, and for the loop indexes `i`, `j`, `k`. Variables that live longer get meaningful names, usually the type name: `market`, `order`, `task`, `user`, `json`, `buf`.
- Methods, over HTTP and WebSocket alike, are `object.action`. The object is the data itself, in the singular, and has one name everywhere: `asset`, `order`, `trade`, `market`, `depth`, `kline`, `ticker`; never the name of the service that has it. The common actions: `query` for one or a page, `list` for all, `subscribe` and `unsubscribe`, and `notify` for what is pushed. Whose it is, if there is a choice, is the end of the action: `trade.query` of a market, `trade.query_user`, `trade.query_order`, `trade.subscribe_user`. The command is the same words: `CMD_DEPTH_QUERY`.
- Requests always use ids for assets and markets. Names stay in the config, replies, output and logs, for people to read and to query.

### 9. Do not pretend to succeed on errors

- Do not carry on as usual after a partial success and then return a result that looks complete. For example: only part of a file list read, a snapshot missing some items, a binlog half written.
- When persistence fails, refuse service or refuse to start rather than write data that cannot be restarted from, or start from a wrong state. See the broken state in `me_binlog.c`, and `list_files` returning -1.
- Exception: for delisted assets or markets, recovery at restart drops their data and writes one log line for each item dropped. This is expected behavior.
- What more than one program reads from its config has its loader in `utils/ut_config` (`load_cfg_kafka_consumer`, `load_cfg_mysql`, `load_cfg_rpc_pool` ...); a program checks only what is its own.
- ut_config prints config errors directly to stderr, in the format `config: section.field: reason`. The caller only needs to stop, and adds one more line when it can tell where the error is, for example `markets: item 2 is wrong`.

### 10. Other conventions

- Code comments are in English. Documents (`doc/`, README) are in English too.
- What programs have to agree on is in `utils/ut_define.h`, not in configs: command numbers, error codes, the topics of Kafka.
- The form of a reply, the messages of the error codes, and the readers of parameters that more than one service needs are in `utils/ut_jsonrpc`. A new error code gets its message there.
- Times come from the loop of the thread: `nw_loop_now()` for the time of an event (an order, a trade, a record), `nw_loop_monotonic()` for intervals and timeouts. Inside `nw_loop_run` both are the time of the current turn of the loop, read once a turn. So to measure how long something takes within one callback (a write to the disk, a fork), read the clock itself (`current_timestamp()`): the loop time does not move during the callback.
- Config files (`*.json`) have one field per line, indented by 4 spaces.
- The levels of the log are the same in every program: `error` and `fatal` for faults, `warn` for running but behind, slow or refusing, `info` for the start, the stop and connections between the services, `debug` for each query or batch with its time and each request refused with the reason, `trace` for each request or message as it comes. What goes wrong is logged once, where it is known why. A line at `warn` that each of many requests would write goes through `log_limit_add` (`ut_misc.h`). Tokens and passwords are never logged.
- Commit messages are in English and say clearly what changed and why.

## Build and test

```
make -C matchengine                    # also builds asnw and utils
make -C test                           # the benchmark tool me_bench
python3 test/me_test.py matchengine/matchengine    # functional test, including restart recovery
(cd test && python3 me_crash_test.py ../matchengine/matchengine ./me_bench)   # crash test: kill -9 during the benchmark, truncate the binlog
make -C accesshttp && python3 test/ah_test.py matchengine/matchengine accesshttp/accesshttp    # accesshttp, no Kafka needed
make -C historywriter && make -C historyreader                                            # they need libmariadb-dev
(cd test && python3 history_test.py ../matchengine/matchengine ../historywriter/historywriter ../historyreader/historyreader ../accesshttp/accesshttp ./me_bench)   # the history, 40 s; needs Kafka and mysqld
make -C klinewriter && make -C klinereader                                                # they need libhiredis-dev
python3 test/kline_test.py matchengine/matchengine klinewriter/klinewriter klinereader/klinereader accesshttp/accesshttp    # K-lines, 45 s; needs Kafka and redis-server
make -C accessws                       # needs zlib1g-dev and libcurl4-openssl-dev
python3 test/ws_test.py matchengine/matchengine klinewriter/klinewriter klinereader/klinereader accesshttp/accesshttp accessws/accessws test/me_bench    # accessws, 1 minute; needs Kafka and redis-server
make -C utils/test test                # utils tests, about 6 minutes
```

- The matching engine can be built with `make SAN=1` (ASan/UBSan) or `make TSAN=1`. **Before switching the build type, clean the two libraries first.** `make clean` does not clean them; otherwise the build links against the old, uninstrumented libraries and TSan reports false positives:

  ```
  make -C asnw clean; make -C utils clean; make -C matchengine clean
  ```
- The `SAN=1` and `TSAN=1` builds define `ME_SANITIZER`, and set no crash handler (`nw_log_catch_crashes`): it would take the place of the sanitizer's, whose report of the fault would be lost.
- The TSan build adds `matchengine/me_tsan.c`: librdkafka makes its threads and locks with the C11 functions of glibc (`thrd_create`, `mtx_lock`, `cnd_wait` ...), which go past TSan's interceptors, so its threads die at their first malloc and its locks look like races. `me_tsan.c` defines these functions in the executable, ahead of glibc's, on the pthread functions TSan sees. Other builds compile nothing from it.
- On ARM (aarch64), build TSan with clang: `make CC=clang TSAN=1` (`apt-get install clang`). With gcc 15 and glibc 2.43, the TSan build dies with SIGILL at startup: libtsan's `pthread_cond_wait` interceptor jumps to glibc's `sigsetjmp`, which begins with a BTI instruction. This is a toolchain problem, not ours. `CC=clang` on the command line also applies to asnw and utils. ASan and the normal build work with gcc.
- If you change concurrency, locks or thread handoff, run the functional test under all three builds: normal, ASan and TSan. When needed, run the benchmark with concurrent queries, and confirm 0 warnings under TSan.
- If you change the binlog, snapshots or recovery, run the crash test.
- `asnw/` is a copy of an upstream repository. `utils/` is this repository's own, except the files the next points name as copies of other repositories (`ut_dec`, `ut_json`, `ut_rpc_*`). A copy is changed upstream first, then copied over; the rest of `utils/` is changed here.
- `utils/ut_dec.c`, `ut_dec.h` and the dec tests in `utils/test` are a copy of [sdec](https://github.com/haipome/sdec), with only the file names and includes changed (`test_sdec.c` is `test_dec_unit.c`, `test_ref.c` `test_dec.c`, `test_str.c` `test_dec_str.c`, `test_sdec128.c` `test_dec128.c`, `gen128.c` and `check128.py` `gen_dec128.c` and `check_dec128.py`, `bench.c` `bench_dec.c`). To change them, change sdec first, then copy the files over.
- `utils/ut_json.c` and `ut_json.h` are a copy of `hijson.c` and `hijson.h` of [hijson](https://github.com/haipome/hijson), with only the include and the commit it was copied at (the head of `ut_json.c`) changed. The same: change hijson first, then copy.
- `asnw/` is a copy of the `base/` directory of the [asnw](https://github.com/haipome/asnw) repository, with the servers of HTTP and WebSocket and the HTTP client (`nw_http`, `nw_http_svr`, `nw_ws_svr` and `nw_http_clt`, `.c` and `.h`) from its `http/` directory and the asynchronous clients `as_kafka`, `as_mysql` and `as_redis` from its `clients/` directory; `utils/ut_rpc_pkg`, `ut_rpc_svr`, `ut_rpc_clt` and `ut_rpc_pool` are copies of `rpc_pkg`, `rpc_svr`, `rpc_clt` and `rpc_pool` of the `rpc/` directory of the same repository, with `ut_` put before the names of the files, in the includes and comments too: `sed -E 's/\brpc_(pkg|clt|svr|pool)\.h/ut_rpc_\1.h/g'`. To change them, change upstream first, then copy the files over. Only `asnw/makefile` is our own: it leaves these out of `libasnw.a`, and builds each as a library of its own, so that the engine builds without them: `make -C asnw http` (`libnwhttp.a`), `ws` (`libnwws.a`, needs zlib, `apt-get install zlib1g-dev`), `httpclt` (`libnwhttpclt.a`, needs libcurl, `libcurl4-openssl-dev`), `make -C asnw kafka` (`libas_kafka.a`, needs librdkafka, `apt-get install librdkafka-dev`), `mysql` (`libas_mysql.a`, MariaDB Connector/C, `libmariadb-dev`) and `redis` (`libas_redis.a`, hiredis, `libhiredis-dev`). The engine uses only `as_kafka`, the history `as_kafka` and `as_mysql`, the K-lines `as_kafka` and `as_redis`; accesshttp uses `nw_http_svr`, accessws `nw_ws_svr`, `nw_http_clt` and `as_kafka`.
