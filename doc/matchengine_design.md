# matchengine design

Design of the spot matching engine demo. For usage, rpc parameters and reply fields, see [`matchengine/README.md`](../matchengine/README.md).

Status: **implemented**.

---

## 1. Scope

**Requirements**

The engine works under the conditions of a crypto exchange. They decide much of the design, and the benchmarks hold under them:

- **Many assets, many markets, one account.** A user holds many assets and trades on many markets with the same balances, so the markets are coupled through the balances of their users. The engine can't be split into one independent engine per market, as an exchange that leaves clearing to others can: the writers share the memory instead, each market with one writer, and a user's balances behind a short lock (sections 4 and 6).
- **Real-time settlement.** Each trade moves the assets of both users, and the fees to the system user, at once, inside the engine: a balance is up to date the moment the trade ends, and the next order can spend it. There is no clearing afterwards. Freezing what an order may spend when it is placed makes this possible without a transaction across users (section 7).
- **Precisions that differ widely.** Each asset has a precision of its own, and each market a `price_prec` and an `amount_prec`: BTCUSDT has prices with 2 decimals and amounts with 6, PEPEUSDT prices with 8 and amounts in whole coins, and prices of different markets differ by ten orders of magnitude. Every value carries the precision of its asset or market, and every rounding has a fixed direction: frozen rounded up, trade money and fees rounded down (sections 5 and 7).
- **Full persistence.** A reply is sent only after its request is in the binlog (section 9.5). The binlog records results, not requests, so recovery does not depend on the order in which the writers ran, and several of them can run at once (section 9).

**In scope**

- Multiple IO threads, multiple writer threads, multiple reader threads; shared memory with locks.
- Spot limit orders and market orders: place, cancel, query. Self-trading is allowed; there is no protection against it.
- User balances: two fields, available and frozen; deposit and withdrawal, deduplicated by (user_id, asset_id, business, business_id).
- Fee rates follow the user: the default fee rate is in the main config, special fee rates are in a separate file and can be reloaded via cli.
- Persistence: state changes are written to the binlog, local snapshots are taken periodically, and state is restored after a restart.
- Output: orders, trades and balance history are sent to Kafka, one JSON object per message.
- A benchmark tool (`test/me_bench.c`) and a functional test (`test/me_test.py`).

**Out of scope**

- Sub-accounts; separate display precision and storage precision for assets.
- Stop orders, call auctions, order amendment, client_id, batch cancel, and order options such as IOC, FOK and post-only. The place-order command reserves an `option` parameter.
- Paying fees with a platform token, rebates (fee rates cannot be negative).
- Adding or removing assets and markets at runtime (requires a restart). At runtime, markets can only be suspended and resumed.
- Databases, Redis, metrics reporting. Kafka only as the output, with no input from it.

---

## 2. Directories and files

```
exchange_server/
├── asnw/                   network library, a copy of haipome/asnw (at the commit in VERSION)
│   ├── base/               servers, clients, the loop, timers, the log and the crash handler
│   ├── http/               HTTP and WebSocket
│   ├── clients/            Kafka, MySQL, Redis
│   └── rpc/                rpc protocol, server, client
├── utils/                  common components
│   ├── ut_define.h         shared by all services: rpc command numbers, error codes, common constants
│   ├── ut_dec.c/.h         int64 fixed-point number (a copy of sdec)
│   ├── ut_skiplist.c/.h    skip list, used by the order book
│   ├── ut_rwlock.c/.h      read-write lock: spin first, then futex sleep, writer-preferring; used by the market lock and the table and entry locks of ut_dict_mt
│   ├── ...                 dict, list, JSON, config, pack (the log and the crash handler are nw_log, in asnw)
│   ├── tsan/               TSan builds only: librdkafka's C11 threads and locks, made visible to TSan
│   └── test/               tests of utils
├── matchengine/
│   ├── README.md           usage: build, run, rpc, fields, cli, tests
│   ├── config.json         main config
│   ├── assets.json         assets
│   ├── markets.json        markets
│   ├── fee.json            special fee table
│   ├── me_main.c           entry: load config, initialize in order, exit
│   ├── me_config.c/.h      main config (settings)
│   ├── me_asset.c/.h       asset table: id, name, precision
│   ├── me_fee.c/.h         fee rates: default fee rate, special fee table, reload
│   ├── me_balance.c/.h     user balances: per-user locks, available and frozen
│   ├── me_funds.c/.h       deposit, withdrawal: business id deduplication
│   ├── me_market.c/.h      market table: load, look up by id and by name, market lock, suspend and resume
│   ├── me_order.c/.h       orders and order book: place, cancel, match, settle, query
│   ├── me_change.c/.h      which balances have changed, for the notice on the depth port
│   ├── me_depth.c/.h       depth thread: build snapshots periodically, notify downstream; shared by reference count, merged by price step
│   ├── me_server.c/.h      rpc service: receive packets, check parameters, dispatch, encode replies
│   ├── me_writer.c/.h      writer threads and write commands
│   ├── me_reader.c/.h      reader threads and read commands
│   ├── me_binlog.c/.h      binlog: record, flush, merge, write files, replay
│   ├── me_snapshot.c/.h    snapshot: barrier, fork, write with its summary, load, clean up
│   ├── me_message.c/.h     output: send orders, trades and balance history to Kafka
│   └── me_cli.c/.h         command line: status, suspend markets, reload fees, etc.
├── test/
│   ├── me_test.py          functional test, including restart recovery and kill -9 recovery
│   ├── me_client.py        rpc client used by the Python tests
│   ├── me_crash_test.py    crash test: kill -9 during the benchmark, truncate the binlog, check asset conservation, frozen amounts, and that orders and cancels that got a reply survive
│   ├── me_bench.c          benchmark tool
│   ├── prices.json         the markets and prices of the benchmark with -P
│   └── ...                 the tests of the other services
├── ...                     the other services: accesshttp, accessws, historywriter, historyreader, klinewriter, klinereader
└── doc/
```

---

## 3. Configuration

All configuration comes from local files, is read with `ut_config`, and is loaded only at startup (the special fee table can be reloaded and the log levels changed via cli). On a configuration error, the process refuses to start and writes the reason to standard error, such as `config: svr.max_pkg_size: required` or `markets: item 2 is wrong`.

**config.json**

```json
{
    "log": {
        "path": "/var/lib/matchengine/log/me",
        "levels": "fatal, error, warn, info",
        "rotate": "day",
        "keep": 7
    },
    "svr": {
        "bind": "tcp@0.0.0.0:7316",
        "max_pkg_size": 1048576,
        "thread_count": 4,
        "heartbeat_timeout": 10
    },
    "cli": {
        "bind": "tcp@127.0.0.1:7317"
    },
    "depth_notify": {
        "bind": "tcp@0.0.0.0:7318",
        "max_pkg_size": 65536,
        "buf_limit": 64,
        "heartbeat_timeout": 10
    },
    "writer_num": 4,
    "reader_num": 2,
    "worker_queue": 4194304,
    "lock_spin_us": 20,
    "worker_spin_us": 0,
    "rpc_checksum": false,
    "depth_interval_ms": 200,
    "balance_notify_interval_ms": 1000,
    "depth_max_orders": 1000,
    "assets": "assets.json",
    "markets": "markets.json",
    "fee": "fee.json",
    "default_taker_fee": "0.002",
    "default_maker_fee": "0.001",
    "market_order_protect": "0.05",
    "data_dir": "/var/lib/matchengine",
    "binlog_flush_interval_ms": 1,
    "binlog_max_lag": 1000000,
    "binlog_fsync": false,
    "binlog_file_size": 1073741824,
    "snapshot_interval": 3600,
    "snapshot_keep": 3,
    "update_keep_days": 7,
    "finished_keep_seconds": 10,
    "finished_keep_max": 10000,
    "message_queue": 67108864,
    "kafka": {
        "enable": true,
        "brokers": "127.0.0.1:9092",
        "flush_timeout": 10,
        "config": {
            "compression.type": "lz4",
            "linger.ms": "5"
        }
    }
}
```

| Field | Meaning |
|---|---|
| `log`, `cli` | The log (`nw_log`) and the address of the command line: the keys and their defaults are in `utils/ut_config.h` |
| `svr` | The rpc service: `bind` and `max_pkg_size`, required, and the other keys of a server, see `utils/ut_config.h` |
| `svr.thread_count` | Number of IO threads, at least 1, required |
| `writer_num`, `reader_num` | Number of shared writers and number of readers, each 1 to 256, default 4 and 2. The total number of writer threads is the number of writer groups plus `writer_num`, at most 256 (section 4) |
| `worker_queue` | Task queue size in bytes for each writer thread and reader thread (like `worker_spin_us`, shared by writers and readers), default 4 MB |
| `lock_spin_us` | When the market lock or a `ut_dict_mt` lock (balance, business id) is held, spin this long (microseconds) before sleeping; 0 means sleep immediately; 0 to 10000, default 20 |
| `worker_spin_us` | After a writer's or reader's queue becomes empty, busy-wait this long (microseconds) before sleeping; 0 means sleep immediately; 0 to 1000000, default 0 |
| `rpc_checksum` | Whether replies carry a checksum, default false. Requests that carry one are still verified; requests without one are not |
| `depth_interval_ms` | Depth snapshot interval for each market, default 200, 20 to 10000, must be a multiple of 10 (section 13) |
| `balance_notify_interval_ms` | How often the balances that changed are told on the depth notification port, default 1000, 10 to 60000; 0: never (section 13) |
| `depth_max_orders` | Maximum number of orders per side used to build a snapshot, default 1000, 100 to 1000000. Building a snapshot walks these orders under the market read lock; the larger the value, the more it slows matching |
| `depth_notify` | Depth notification service: listen address and so on, same as `svr`; `thread_count` cannot be set, `buf_limit` is at least 1 |
| `assets`, `markets`, `fee` | Other config files, relative to the directory of the main config, default `assets.json`, `markets.json`, `fee.json` |
| `default_taker_fee`, `default_maker_fee` | Default fee rates, required |
| `market_order_protect` | How far from the best opposite price a market order may fill at most, default 0.05 (5%), between 0 and 1, exclusive, at most 4 decimal places; a market can set its own value in `markets.json` (section 7.1.1) |
| `data_dir` | Data directory: `binlog/` and `snapshot/`; required |
| `binlog_flush_interval_ms` | How often the binlog is flushed, in milliseconds, 1 to 1000, default 1. The reply to a write request is sent only after the binlog is written, which adds half an interval of waiting on average (section 9) |
| `binlog_fsync` | Whether to `fdatasync` after each binlog write, default false |
| `binlog_file_size` | When a binlog file reaches this size, start a new file; default 1 GB |
| `snapshot_interval`, `snapshot_keep` | Take a snapshot every this many seconds (default 3600, at least 10); keep the latest this many (default 3, at least 1) (section 10) |
| `update_keep_days` | How many days to remember business ids, default 7, at least 1 |
| `finished_keep_seconds`, `finished_keep_max` | How long a market keeps its finished orders for `order.pending_detail` (1 to 3600 s, default 10), and the most it keeps (0 to 10,000,000, default 10,000; 0 keeps none) (section 5) |
| `binlog_max_lag` | When more than this many records are allocated but not yet written to the binlog file, refuse write requests (busy); default 1 million, at least 100 |
| `message_queue` | Bytes of output that may wait: the output thread's queue, and the keys and values the Kafka producer holds, not yet taken by Kafka. Default 64 MB, 64 KB to 1 GB; at 80% usage, refuse write requests (busy) |
| `kafka.enable` | Default true. False, for tests: no Kafka; the output thread makes the text of each event as usual, then drops it (counted in cli `status`) |
| `kafka.brokers` | Kafka brokers, `host:port,...`; required, also when `kafka.enable` is false |
| `kafka.flush_timeout` | At shutdown, how many seconds to wait for Kafka to take the messages left, 0 to 3600; 0 or not given is 5, the shipped file has 10 |
| `kafka.config` | Optional: librdkafka settings, name and value, both strings, except the limits of its queue (`queue.buffering.max.*`), which the engine sets (section 11) |

**assets.json**: the `id`, `name` and `prec` of each asset.

```json
[
    {
        "id": 1,
        "name": "BTC",
        "prec": 8
    }
]
```

**markets.json**: the `id`, `name`, `stock`, `money`, `price_prec`, `amount_prec` and `min_amount` of each market, the optional `writer` (the name of its writer group, 1 to 11 characters; none: a shared writer; section 4) `market_order_protect` (defaults to the value in `config.json`) and `depth_steps` (the price steps that clients may merge the depth by; the engine only gives them out, in `market.list`, and does not use them).

```json
[
    {
        "id": 1,
        "name": "BTCUSDT",
        "stock": "BTC",
        "money": "USDT",
        "price_prec": 2,
        "amount_prec": 6,
        "min_amount": "0.0001",
        "depth_steps": ["0.1", "1", "10", "100"]
    }
]
```

**fee.json**: the special fee table. Users not in the table use the default fee rates. A missing file is an empty table; a `user_id` that appears twice is an error.

```json
[
    {
        "user_id": 10001,
        "taker": "0.0005",
        "maker": "0"
    }
]
```

**Validation at startup**

- Assets: id greater than 0, ids and names are unique; `0 ≤ prec ≤ 18`.
- Markets: id 1 to 1,000,000 (`MARKET_ID_MAX`), ids and names are unique; stock and money are two different configured assets; `0 ≤ amount_prec ≤ stock precision`; `0 ≤ price_prec ≤ 18`; `min_amount > 0`, read with `amount_prec`; `depth_steps`, if given, 7 at most, each with at most `price_prec` decimals, above the smallest step of a price and above the one before.
- Fee rates: `0 ≤ fee rate < 1`, read with 8 decimal places (`FEE_PREC`).
- Values with decimals are written as strings (`"0.001"`); integers can be written directly.

---

## 4. Threads and request flow

```
IO thread × thread_count (rpc_svr + nw_hub)
   receive packet → parse JSON parameters → check parameters one by one → dispatch by command
   │
   ├─ place, cancel order → the market's writer thread (market_t.writer)   requests for the same market run in order
   ├─ asset.update → shared writer [user_id % writer_num]
   ├─ read commands → reader thread: the less busy of the next two in turn
   ├─ asset.list, market.list → answered directly on the IO thread (data that never changes)
   └─ writer replies: receive raw values such as orders, encode JSON on the IO thread, then send

writer thread × (writer groups + writer_num) (nw_exe)   market lock + balance lock; produce binlog records and output events
reader thread × reader_num (nw_exe)   read locks; copy data inside the lock, encode JSON outside the lock, send replies itself
binlog thread × 1 (nw_exe)            merge the records of all writers, write files
output thread × 1 (nw_exe)            encode events as JSON, give them to the Kafka producer, which it owns (section 11)
log thread × 1 (nw_log)               write the lines of the log, every 10 ms; threads that log only copy a line into its buffer
depth thread × 1 (nw_exe)             build depth snapshots periodically, run the depth notification service (section 13)
main thread                           cli; timers: binlog flush, snapshot, business id expiry, freeing old fee tables
```

**Writer threads are assigned by market:**

- Each market is handled by only one writer thread: its order book stays in that thread's cache, and writers do not contend with each other on the market lock (readers, the depth thread and the cli still take the read lock).
- Markets with the same `writer` in `markets.json` form a writer group, and each group gets a writer of its own, numbered 0, 1, 2... in the order the groups first appear in the file; all markets of the group go to it. The markets of no group are assigned round-robin, in config file order, to the `writer_num` shared writers that follow, so each gets as many. Put the hottest markets in groups (BTC and ETH in one, the other top markets in another, or one market alone in a group); long-tail markets share.
- `asset.update` goes only to shared writers (`user_id % writer_num`) and does not use the writers of groups. The cli tasks that suspend and resume a market go to that market's writer, in the same queue as its orders.
- The mapping exists only at runtime and is not in the binlog or snapshots: the binlog records the results of state changes, and replay does not depend on which thread executed them. After changing the writer groups or `writer_num` and restarting, the restored state is the same.
- The thread of a group is named `me_w` plus the group name (15 characters at most); a shared writer's is `me_writer` plus its writer index (counted after the groups). cli `market` lists the writer and the group (or `shared`) of each market.
- Ordering: place and cancel requests for the same market run in arrival order. Requests from the same user that go to different writers (orders in different markets, a deposit and a following order) are not guaranteed to run in order: when a later request depends on the result of an earlier one, wait for the earlier one's reply before sending.
- There is still one balance lock per user: when a user trades in several markets at once, several writers contend for it, but the lock is held only briefly while a balance changes.

- When a task queue is full (`nw_exe_add` returns -1), reply "service busy" (error code 8) immediately; do not queue and wait. A read tries the other of its two readers first.
- When the binlog or the output cannot keep up, write requests (place, cancel, `asset.update`) are answered "service busy" directly on the IO thread, and queries work as usual. This happens when more than `binlog_max_lag` binlog records are allocated but not yet written to the file, or when the output waiting (for the output thread, or for Kafka) reaches 80% of `message_queue`. When the output to Kafka is broken (section 11), write requests are answered "service unavailable" until a restart. The main thread computes this once per flush interval (`binlog_flush_interval_ms`, 1 ms by default) and stores the result in a flag; IO threads read only this flag and do not read the counters of each queue. A log line is written when the state changes. cli `status` shows the binlog lag in records, the output queue usage and the number of refused requests.
- Writer threads use `rpc_hub_send` to hand the raw values of a reply to the IO thread that owns the connection, and the IO thread produces the JSON and the rpc packet. Writer threads do not produce JSON.
- Reader threads produce the JSON themselves after releasing the market lock and balance locks, and send it with `rpc_svr_send`.

---

## 5. Data structures

All numeric values use `dec_t` (int64 fixed-point number), and each field has a fixed precision: balances use the asset precision, prices use `price_prec`, amounts use `amount_prec`.

**Assets** (read-only after startup, no locks)

```c
typedef struct asset_t {
    uint32_t id;
    char     name[ASSET_NAME_MAX_LEN + 1];
    int      prec;
} asset_t;
```

One dict by id and one by name.

**User balances**

```c
typedef struct balance_t {
    dec_t available;
    dec_t frozen;       /* frozen by resting orders */
} balance_t;
```

- `dict_balance`: a `ut_dict_mt`; the key is user_id, the value is this user's `ut_dict` (asset id → `balance_entry`: a `balance_t`, and the round in which its last change was noted for the notice of section 13).
- Only assets the user actually holds have records; a record is deleted when both available and frozen are 0.
- Balance values always use the asset precision.

**Markets**

```c
typedef struct market_t {
    uint32_t        id;
    char            name[MARKET_NAME_MAX_LEN + 1];
    const asset_t  *stock;
    const asset_t  *money;
    int             price_prec;
    int             amount_prec;
    dec_t           min_amount;
    dec_t           protect;        /* price protection for market orders, section 7.1.1 */
    dec_t           depth_steps[DEPTH_STEPS_MAX];   /* for clients to merge the depth by, only given out */
    int             depth_step_count;
    char            writer_group[WRITER_GROUP_MAX_LEN + 1];   /* its writer group, "" for the shared writers, section 4 */
    int             writer;         /* the writer thread that handles its orders */

    rwlock_t        lock;           /* market lock, section 6 */

    uint32_t        status;         /* normal / suspended */
    dec_t           last;           /* last trade price, 0 if there are no trades */
    skiplist_t     *asks;           /* price ascending, same price by order id */
    skiplist_t     *bids;           /* price descending, same price by order id */
    dict_t         *orders;         /* order id → order_t */
    dict_t         *user_orders;    /* user_id → this user's resting orders in this market (ut_list, newest first) */
    dict_t         *finished;       /* order id → order_t, the orders finished lately */
    finished_queue  finished_queue; /* the same, oldest first: a ring of pointers and times */

    uint64_t            book_version;   /* incremented on every order book change, section 13 */
    struct depth_snap  *depth;          /* latest depth snapshot */
    pthread_spinlock_t  depth_lock;
} market_t;
```

Markets are not added or removed after startup. There is one read-only dict by id and one by name.

**Orders finished lately.** An order leaves the book when it is filled or cancelled, and reaches a history database a fraction of a second later, or seconds when the database is slow. In between it would be found nowhere, and a program that polls the state of its order by id would take it for lost. So a market keeps the orders that finished in it lately:

- Every order that finishes, filled or not, never in the book or taken out of it, goes to `finished` and to the tail of `finished_queue` (`finish_order` in `me_order.c`), instead of being freed: the `order_t` itself, as it ended. The writer of the market does it, under its write lock; no global table.
- Orders leave from the head of the queue, and are freed, when they are older than `finished_keep_seconds`, or to make room past `finished_keep_max`: at the busiest, the count wins, and a market keeps its last `finished_keep_max` orders for less time. This happens when an order finishes in the market; a market where none finishes keeps what it has. Memory: about 260 bytes an order (the `order_t`, its dict entry, its slot), about 2.6 MB for a market at the default cap of 10,000, which at 1,000 orders finished a second is the 10 seconds. The cost is in the memory held, not in the code: with one market saturated by `me_bench` on a 4-core machine, throughput was 10% lower with 100,000 orders kept, 5% lower with 10,000, and the same as before with 0. At the rates of production a market keeps far fewer.
- Not in the binlog or the snapshots: after a restart they are gone, and the history database has them shortly.
- `order.pending_detail` looks in the book first, then here (section 8).

**The user's market table**

When `market_id` of `order.pending` is 0, the user's open orders in all markets are listed. For this there is a separate global `dict_user_markets` (`me_order.c`, `ut_dict_mt`): user_id → the markets where the user has resting orders, sorted by market id.

- It is not a global order table; it records only markets. It changes only when the user's first resting order in a market enters the book and when the last one leaves, that is, at the two places where the user's list in `user_orders` is created and deleted, inside the market write lock. A market maker with many resting orders in one market almost never changes it; a user with only one resting order per market takes this user's entry lock one extra time on each order placement, full fill and cancellation.
- When a user's market list becomes empty, the entry is not deleted, to avoid taking the table write lock again and again; after a restart, only users with resting orders, or with orders in the binlog that was replayed, have entries.
- Not in the binlog or snapshots: during recovery, orders enter the book one by one and this table is rebuilt along the way.
- Query: the reader takes the user's entry read lock, copies the market list, and releases the lock; then it takes the read locks of these markets in ascending market id order, merges by order id across the `user_orders` of each market (order ids increase globally, so a larger id is newer), skips `offset` orders and takes `limit`; `total` is the sum over the markets. The locks of all these markets are held at once, so the result is from a single point in time. The cost is proportional to `offset + limit` times the number of markets, and the writers of these markets wait during this time.

**Orders**

```c
typedef struct order_t {
    uint64_t    id;
    market_t   *market;
    uint32_t    user_id;
    uint32_t    type;           /* 1 limit, 2 market */
    uint32_t    side;           /* 1 ask, 2 bid */
    uint32_t    option;         /* reserved */
    double      create_time;
    double      update_time;
    dec_t       price;          /* price_prec; for a market order, the protection price */
    dec_t       amount;         /* amount_prec; for a market bid, the money to spend */
    dec_t       left;           /* same as amount */
    dec_t       frozen;         /* stock for an ask, money for a bid, in its precision */
    dec_t       filled_stock;   /* amount_prec */
    dec_t       filled_money;   /* money precision */
    dec_t       money_fee;      /* money precision */
    dec_t       stock_fee;      /* stock precision */
    char        source[SOURCE_MAX_LEN + 1];
    skiplist_node *book_node;   /* in the book only: its node in the side of the book */
    list_node     *user_node;   /* and in the orders of its user (ut_list) */
} order_t;
```

- An order in the book keeps its two nodes, so taking it out (a cancel, a maker filled) needs no search. In the side of the book it is a skip list node: each level of `ut_skiplist` links a node both ways, and `skiplist_delete` unlinks it in O(1) on average, where a search is O(log n); with one writer and half of the requests cancels, this gave 8% to 18% more throughput on a 4-core machine. The orders of a user in a market are a plain doubly linked list (`ut_list`), newest first: one market is worked on by one writer, which gives ids in order, so a new order goes at the head, and a skip list (with a header of 24 levels for every user in every market) bought nothing, as the pending queries walk from the newest anyway. That cut the memory of 10,000 users resting orders in 24 markets by 30% and raised throughput by 10%. A snapshot writes the orders of a market by id, oldest first, so that a restore adds each at the head too.
- Order ids, trade ids and balance ids (of the lines of the balance history, section 11) are allocated by global atomic counters. The counters are saved in the head of every binlog segment and in snapshots (sections 9 and 10).
- Timestamps are taken by the writer and written into the order and the binlog; they are not recomputed during recovery. A timestamp is the time of the writer's loop (`nw_loop_now`), read once a turn of the loop: the orders and trades of one batch of tasks share it, which saves a read of the clock for each, at the cost of being up to the time of that batch late (well under a millisecond, unless `worker_spin_us` lets a writer stay out of its loop longer).
- There is no limit on the number of resting orders per user or per market; resting orders are limited by the user's balance.
- Memory allocation uses jemalloc (linked in normal builds, not in sanitizer builds). When glibc frees memory that another thread allocated, it takes the lock of the allocating arena; inside the market lock, that lengthens the hold. When writers were assigned by user, a maker's order was often finished by the taker's writer, and on a 4-core machine jemalloc gave 38% to 57% higher throughput than glibc and halved the lock sleeps (a thread-local cache of orders on glibc won back only part of it). Now each market's book is allocated and freed by its own writer, and the frees across threads left are rarer: balance records and user-market entries of a user who trades in markets on different writers. jemalloc is kept; it was not measured again against glibc.

**Value ranges**

Checked when an order is placed: the coefficient of the amount converted to stock precision, and the coefficient of price × amount converted to money precision, must both be at most `ME_MAX_COEF` (10^18; 10 billion for an asset with precision 8), about one ninth of the int64 maximum. An order's frozen amount, fills, cumulative fills and fees never exceed it, so they cannot overflow. Totals across orders (the amount at one price level in the depth) may exceed int64; in that case they are capped at the maximum. The limit of a single balance is int64 itself (about 92 billion at precision 8), so asset precisions must be chosen with that in mind and must not be set too high.

---

## 6. Locks

| Level | Lock | How it is held |
|---|---|---|
| 1 | Entry in the business id dedup table (`dict_funds`) | For the whole `asset.update`. The key is (user_id, asset_id, business, business_id) |
| 1 | Market lock (`market_t.lock`) | Write requests hold the write lock for the whole request; `order.book`, `order.pending`, `order.pending_detail`, `market.status`, the depth thread and the cli hold the read lock (`depth.query` reads the depth snapshot and takes none) |
| 2 | Balance lock (an entry of `dict_balance`, one per user) | Short lock: taken once per user per step (freeze, one side of a trade, unfreeze, `asset.update`) and released after its changes; at unlock, one binlog record is written for each asset changed |
| 2 | Entry in the user's market table (`dict_user_markets`, one per user) | Short lock: writers change it inside the market write lock; readers take it while holding no market lock, and release it as soon as the market list is copied |

Rules:

1. Lock order: level 1 → level 2.
2. Level 2 locks are leaves: while holding one, take no other lock (except the table lock of the same `ut_dict_mt`, held for a moment to add or remove that entry; `ut_dict_mt` never waits for an entry while holding the table lock; and the spinlock of the writer's own list of changed balances, `me_change.c`, held for a moment to add one).
3. A write request locks only one market. `order.pending`, when it reads a user's open orders in all markets, holds the read locks of several markets at once, always taken in ascending market id order: two such readers never wait on each other, and a writer holds only one market, so no cycle can form.
4. At most one level 2 lock is held at any time.
5. The fee table takes no lock; see section 7.4.

When `ut_dict_mt` looks up an entry, it first pins the entry and releases the table lock, then waits for the entry lock. It never "holds the table lock while waiting for an entry lock".

**The market lock and the `ut_dict_mt` locks (the table lock, and the entry locks for balances, the user's market table and business ids) are all `ut_rwlock`:**

- When the lock is taken, spin first (check the lock state read-only, and do a CAS only when it is free); only after `lock_spin_us` sleep with futex.
- Writer-preferring: while a writer is waiting, new readers wait too; on unlock, sleeping writers are woken first. Readers may starve if writers keep arriving.
- The lock is taken only by a CAS on the state word; unlocking releases it with an atomic store (a writer) or decrement (a reader). A sleeper registers first and then rechecks the lock state; the unlocker releases the lock first and then checks the registered count. Both use sequentially consistent atomic operations, so no wakeup is lost.

---

## 7. Matching and settlement

### 7.1 Placing an order (limit)

1. **The IO thread checks the parameters:**
   - user_id cannot be 0 (the system user); the market exists; side is 1 or 2;
   - amount and price are read with the market's precision; values with non-zero digits beyond the precision are rejected, not truncated;
   - amount is greater than 0 and not less than `min_amount`; price is greater than 0;
   - within the value ranges of section 5.
2. **The writer thread** takes the market write lock; if the market is suspended, the order is rejected.
3. **Freeze** (take the balance lock, release it right after the change):
   - ask: freeze the amount, in stock precision;
   - bid: freeze `price × amount`, rounded up to money precision;
   - reject if the available balance is insufficient.
4. **Match:** while the best opposite price can match, fill trade by trade (section 7.2), until the taker has nothing left or the opposite price can no longer match.
5. **Remainder:** if anything is left, rest it in the order book; if nothing is left, or the next trade cannot be made, the order finishes with what it filled and the remaining frozen amount is returned. A trade cannot be made when the taker's total fills would pass `ME_MAX_COEF` (logged as a warning), or when its value overflows (a bug, logged).
6. Write the binlog, produce output events, release the market lock, reply.

### 7.1.1 Market orders

A market order fills against opposite prices level by level, starting from the best, until the opposite side is used up or the money is spent. It **never rests in the order book**; the remaining frozen amount is returned. Like a limit order, it also stops when its total fills would pass `ME_MAX_COEF` (section 7.1, step 5).

- **Meaning of amount**: for an ask, `amount` is the stock to sell, read with `amount_prec`, not less than `min_amount`; for a bid, `amount` is the money to spend, read with money precision, greater than 0. The order's `left` follows the same rule: for a bid, what is left is the money that can still be spent. `type` is 2 (1 for a limit order), and `price` is the protection price.
- **When the opposite side is empty**, the order is rejected immediately (error code 16), with nothing frozen.
- **Freeze**: an ask freezes the stock to sell; a bid freezes all the money to spend.
- **Each level**: for an ask, the fill amount is the smaller of the remaining amount and this level; for a bid, first compute how much the remaining money can buy at this level's price, round it down to `amount_prec`, then take the smaller of that and this level. When not even one minimum unit can be bought, stop and return the leftover. Trade value and fees are the same as for a limit order (sections 7.2, 7.3).
- **Price protection**: when matching starts, based on the best opposite price, a bid fills at most up to `best ask × (1 + market_order_protect)` (rounded down to `price_prec`), and an ask at most down to `best bid × (1 - market_order_protect)` (rounded up). When the next level is beyond this price, stop and return the remainder, with no error. The best opposite price is used, not the last trade price: the last trade price may be stale and far from the current order book.
- The binlog records the changes of balances (what is frozen, the fills with their fees, what is given back), the maker orders, and the market's last price. The market order itself never enters the order book and has no order record; if it filled, it is recorded once in the `orders` output.

### 7.2 Each trade

The trade price `p` is the maker's price, and the trade amount `a` = min(taker remaining, maker remaining).

- Trade value `money = p × a`, truncated toward zero to money precision. The buyer pays exactly this amount and the seller receives exactly this amount.
- Seller: frozen stock decreases by `a`, available money increases by `money`.
- Buyer: frozen money decreases by `money`, available stock increases by `a`.
- The `left`, `frozen`, `filled_stock`, `filled_money` and fee fields of both orders are updated accordingly; the market's `last` becomes `p`.
- When an order finishes (fully filled or cancelled), the whole remaining frozen amount is returned to the available balance.

The sum of `money` over all fills of a bid is at most the order price × total amount, and so at most the frozen amount, so the frozen amount is always enough to pay. Buyer and seller use the same `money`, so assets are conserved.

### 7.3 Fees

Fee rates are taken per user at fill time: the taker uses its own taker fee rate, and the maker uses its own maker fee rate.

| Side | Fee |
|---|---|
| Seller | `money × fee rate`, deducted from the money received |
| Buyer | If available money ≥ `money × fee rate`, deducted from available money; otherwise `a × fee rate` instead, deducted from the stock received |

- Fees are truncated toward zero to the precision of the asset they are deducted from.
- Fees are credited to the available balance of the system user (user_id = 0).

### 7.4 Fee table

- The special fee table is a read-only dict (user_id → taker, maker), published through an atomic pointer. Writers read it with a single atomic load and take no lock.
- cli reload: read the file, validate it, build a new table, and swap the pointer atomically; the old table is freed 10 seconds after the last reload.
- Fee rates are read with 8 decimal places (`FEE_PREC`). The binlog does not record fee rates, only the balance and order changes they cause.

### 7.5 Cancelling an order

Take the market write lock → remove the order from the order book and indexes → return the remaining frozen amount → write the binlog, produce output events → reply.

---

## 8. rpc commands

The request body is a JSON array of parameters, and the reply is `{"error": null | {"code", "message"}, "result": ..., "id": ...}`. For parameters, limits and reply fields, see `matchengine/README.md`.

| Command | Number | Read/write |
|---|---|---|
| `asset.list` | 101 | Answered directly on the IO thread |
| `asset.query` | 103 | Read |
| `asset.update` | 104 | Write |
| `order.put_limit` | 201 | Write |
| `order.put_market` | 202 | Write |
| `order.cancel` | 203 | Write |
| `order.book` | 204 | Read |
| `depth.query` | 205 | Read |
| `order.pending` | 206 | Read |
| `order.pending_detail` | 207 | Read; an order of the book, or one finished lately (section 5), with `finished` |
| `depth.notify` | 208 | Push: sent by the matching engine on the depth notification port |
| `asset.notify` | 209 | Push, on the same port: which balances have changed (section 13) |
| `market.list` | 301 | Answered directly on the IO thread |
| `market.status` | 303 | Read |

- Requests always use ids for assets and markets; names remain in the config, replies, output and logs. The binlog and snapshots also use ids, so renaming does not affect restart recovery.
- Error codes: 1 invalid argument, 2 internal error, 3 service unavailable, 4 no such command, 8 service busy, 10 insufficient balance, 11 amount too small, 12 order not found, 13 user mismatch, 14 duplicate business id, 15 market suspended, 16 opposite side empty for a market order. Command numbers and error codes are defined in `utils/ut_define.h`.
- `order.book` lists the single orders of a side, page by page. The next page begins after the price and the id of the last order, and not at an offset: its place in the skip list is found by a search, whether that order is still there or not. So the read lock of the market, which holds up its writer, is held as long for a page far down as for the first, and an order that is in the book all the time is told once, whatever comes and goes between two pages.

---

## 9. binlog

### 9.1 Record contents (values after the state change)

| Type | Contents |
|---|---|
| Balance | user_id, asset id, available, frozen |
| Order | All fields of an order in the order book, but its type, as only limit orders are in it: newly placed, or changed by a fill |
| Order deletion | Market id, order id |
| Market | Market id, status, last price |
| Business id | user_id, asset id, business name, business id, time |
| Global | The counters of order, trade and balance ids: in snapshots only; the binlog has them in the head of each segment |

- Each record carries a global sequence number, allocated while holding the lock of what it records: the balance lock, the market lock, or the business id entry lock (with the balance lock).
- Within one hold of a balance lock, multiple changes to the same asset produce only one record with the final value, written when the lock is released.
- The counters of order, trade and balance ids are not records: the binlog thread puts them in the head of each segment, read when it makes the segment, after it has taken the batches of the writers. A request gives its ids before its writer hands its records over, so the counters in the head are at least as high as any id given by a request in the segment, and they reach the file with those records or not at all. The replies and output of a request, with its ids, go out only once its segment is written (section 9.5). So a restart never gives an id that has been seen outside.

  They were a record of their own before, written by each writer at its flush task. But a segment is cut at the lowest watermark of the writers, and a writer's counters record, made at its flush, could fall after the cut while its requests before it did not: their replies and output went out, the counters stayed for the next segment, and a crash between the two would have given the same trade id again (and an order id, unless the order rested). The head of the segment has no such gap.

A file consists of segments. Each write round (section 9.2) is one segment:

```
| size u32 | crc32 u32 | first seq u64 | last seq u64 | record count u32 | order id u64 | trade id u64 | balance id u64 | records ... |
```

`size` is the length of the record part, and crc32 (the usual one, zlib's) is the checksum of everything after it (the two sequence numbers, the record count, the three counters of ids and the records). A record:

```
| size u32 | seq u64 | type u8 | content |
```

`size` is the length of the part after it. The content is packed with `ut_pack`; a `dec_t` is a 1-byte precision plus an 8-byte coefficient.

A segment contains only complete requests, and recovery replays a whole segment or discards a whole segment: the state restored after a crash is always the state between two requests, never half a request (frozen without an order, or a trade settled for only one side).

### 9.2 Writing

1. Each writer has its own binlog buffer. All records of one request (including the maker's settlement) are written to the buffer of the thread that executes it. After each task, the writer marks "request end" in the buffer (`binlog_request_end`). This mark is only in memory and is not written to the file.
2. Every `binlog_flush_interval_ms` milliseconds, the main thread posts a flush task to each writer. A writer whose buffer is empty hands over only its watermark, not the buffer. When all allocated sequence numbers are already written to the file (idle), the round is skipped and no thread is woken: there are no records to write and no replies waiting. When a writer reaches the task, it is between requests; it hands over its buffer together with the watermark: the value of the global sequence counter at that moment.
3. Once the binlog thread has one batch from every writer, that is one round. The records of each writer that are not yet written to the file are kept separately, in that thread's order and with its request boundaries. The binlog thread takes all complete rounds at once and uses the watermark of the last round (group commit): rounds that arrive while the previous write and `fdatasync` are in progress are written together next time. The slower the disk, the more is written at once.
4. Cut point: first take `C` = the minimum of the watermarks of all threads. `C` may fall in the middle of a request of another writer; in that case the cut point moves back to before the first record of that request. Repeat the check until no request is split (`request_cut`).
5. The records of all writers before the cut point are merged by sequence number (multi-way merge) and written as one segment with a single write; records after the cut point wait for the next time. If there are no records to write, nothing is written.
6. The file content is therefore a contiguous prefix of global sequence numbers with no gaps, and each segment ends between requests.
7. The binlog thread computes the crc32 before it writes the file, not inside a writer's lock.
8. Replies wait for the data to be on disk: see section 9.5.

### 9.3 Files

- `data_dir/binlog/<sequence number of the first record, 20 digits>.bin`. The next segment goes into a new file when: the file reaches `binlog_file_size`; a snapshot was taken (section 10.1); the process starts (every time).
- Sequence numbers are monotonically increasing 64-bit numbers and never wrap to zero.
- When `binlog_fsync` is true, `fdatasync` after each write.

### 9.4 Write failures

When a record can't be written, as the disk refuses it, or the thread of the binlog or a writer has no memory for it, the binlog enters the broken state:

- No more records are written. The file stays a complete contiguous range of sequence numbers, and after a restart the state before the error can be restored.
- A half-written segment is cut off with `ftruncate`.
- All requests that would change state are rejected (error code 3), and cli `status` shows BROKEN. The process must be restarted.
- A writer that has no memory for a record gives it a sequence number all the same, which is never written. So its request, and all that saw what the request changed, wait for a number that does not come, and are answered as failed (section 9.5); a request whose only record is lost would wait for nothing else, and be answered as done.

A writer that has no memory for a new buffer at a flush loses nothing: it hands over a watermark below its records, and they wait for the next round.

### 9.5 Replies wait for the binlog

Replies to write requests (place, cancel, `asset.update`), and their output events (orders, trades, balance history), are sent only after the binlog has written the request: if a reply says success, the result survives a process crash (and, when `binlog_fsync` is true, a power loss).

- After a writer finishes a request, it reads the global sequence counter once and records the value as W. W covers not only this request's own records, but also state that the request may have read and that other writers' requests caused: for example, an "insufficient balance" rejection is based on a balance left by another request. Requests that wrote no records also wait by this rule.
- Replies and events are appended in order to the writer's own defer buffer (`defer_buf` in `me_writer.c`, filled by `writer_defer`): a linear buffer, appended at the tail and released from the head, which goes back to the start when it is empty, and moves what is left to the front once more than half of it has been released. W never decreases within one writer, so release happens only from the head.
- Each time the binlog thread finishes writing a segment (including `fdatasync` when `binlog_fsync` is set), it updates `written_last` and posts a very small task (`TASK_DURABLE`) to each writer. After each task, the writer hands the replies with W ≤ `written_last` to the IO threads and the events to the output thread. If the writer is busy and its queue is full, this task cannot be posted, but the writer still checks when it processes its next task.
- When the binlog enters the broken state, waiting replies become "service unavailable", and waiting events are dropped and counted as dropped. Their requests may or may not be restored after a restart (the binlog may hold them already, short of the watermark), so the result is uncertain, as for a request that got no reply.
- What does not wait: errors that can be answered on the IO thread (invalid argument, service busy), `asset.list` and `market.list`, reader queries, depth. Queries may see state that is not yet written to the binlog.
- The result of a request that got no reply is uncertain: it may have been executed. `asset.update` can be retried with the same `business_id`; placing an order has no idempotency key, so a retry may place a duplicate order.

---

## 10. Snapshots and recovery

### 10.1 Snapshot

1. The main thread posts a snapshot task to every writer thread and reader thread, and all threads meet at a barrier: all of them are between requests and hold no locks.
2. Record the current global sequence number S, `fork()`. The child writes no log: the thread of `nw_log` does not go on in a child.
3. The parent releases the barrier. Before processing its next request, each writer hands its buffer to the binlog thread, with S as the watermark (`binlog_snapshot_flush`). The cut point of this round is exactly S: all writers stopped between requests, so no request crosses S. The binlog thread writes a segment that ends at S, and the next segment goes into a new file `<S+1>.bin`. The changes after the snapshot of S start from the first record of `<S+1>.bin`.
4. The child writes balances, orders, market status, business ids and global counters to `data_dir/snapshot/<time>.snap.tmp`, and renames it to `<time>.snap` when done. `<time>` is when the snapshot was taken, in UTC, `YYYYMMDD-HHMMSS` (`20261219-061054.snap`), for people to read; S is in the head of the file, and the order of the snapshots and the binlog that follows each one are found from S, never from the name, as a clock can step back. A second snapshot within the same second is refused.
5. Then the child writes the summary `<time>.summary.json` (section 10.2), from totals it adds up during the same walk over the balances and orders.
6. A snapshot is taken every `snapshot_interval` seconds; the cli `snapshot` command can also take one immediately.
7. Keep the latest `snapshot_keep` snapshots, with their summaries, and delete the binlog files before the oldest kept snapshot: all their records are already in the snapshot, so whole files are deleted.

Snapshot file format:

```
| "MESNAP01" | S u64 | entries ... | 0 u8 | crc32 of all preceding content u32 |
```

Each entry is a binlog type (u8), a content length (u32) and the content. The content is the same as the binlog record of the same type.

### 10.2 Summary

The summary is for a reconciliation outside the engine, and for statistics: a program reads it and puts it in a database, and compares the totals with the deposits and withdrawals of the wallets up to the same sequence number S. The engine itself does not use it, and does not depend on a database.

```
{
    "index": S,                      the snapshot
    "time": 1765000000.123,          when it was taken
    "users": 1000000,
    "orders": 2000000,
    "frozen_matches": true,          true if every asset below is
    "assets": [
        {
            "id": 1,
            "name": "BTC",
            "available": "...",      of all users, the system user (fees) too
            "frozen": "...",
            "total": "...",          available + frozen
            "order_frozen": "...",   what the resting orders hold: the stock of asks, the money of bids
            "frozen_matches": true   frozen == order_frozen
        },
        ...
    ],
    "markets": [
        {
            "id": 1,
            "name": "BTCUSDT",
            "status": "normal",      or "suspended"
            "last": "...",           the last price, 0 before the first trade
            "asks": 100,             resting orders of each side
            "bids": 100,
            "best_ask": "...",       null if the side is empty
            "best_bid": "...",
            "ask_amount": "...",     what is left of the orders of each side, in the stock
            "bid_amount": "...",
            "ask_frozen": "...",     what the asks hold, of the stock
            "bid_frozen": "..."      what the bids hold, of the money
        },
        ...
    ]
}
```

- A trade only moves an asset from one user to another, and its fees to the system user, so the total of an asset changes only with deposits and withdrawals (`asset.update`). The totals are exact: a difference of even the smallest unit is a bug, not rounding.
- What is frozen is exactly what the resting orders hold: it is frozen when an order is placed, and moved or freed as it trades and ends. A difference is a bug in the engine.
- The markets break `order_frozen` down: for each asset, the `ask_frozen` of the markets where it is the stock and the `bid_frozen` of those where it is the money add up to its `order_frozen`. With `last` or the best prices, the totals can also be valued in one asset.
- The main thread learns the result from the exit status of the child: a difference is logged as fatal, and a summary that could not be written (a total that does not fit, or a write error) as an error. In both cases the snapshot itself is good and is used.
- A summary is removed with its snapshot, so a program that imports them has to read each one within `snapshot_keep` snapshot intervals.

### 10.3 Recovery

1. Load from the latest snapshot, the one of the highest S in its head; if it fails validation, try the next older one, and so on. A file whose head can't be read counts as the oldest. A snapshot whose checksum is right but which cannot be applied stops the process.
2. Read from the latest file whose starting sequence number is at most S+1, which is normally `<S+1>.bin`, and replay from its first record. If the parent crashed before this round was written (the child still finishes the snapshot), there is no `<S+1>.bin`; read from the file that contains S, and skip records with sequence numbers up to S.
3. Read one segment at a time: first check the length and crc32, then replay its records if they pass, and raise the counters of ids to those in its head. Sequence numbers must be contiguous between files, between segments and between records.
4. In the last file, the first incomplete or corrupt segment is cut off, together with everything after it. In any other file, an incomplete or corrupt segment makes the process refuse to start, and in any file a gap in sequence numbers or a file read error. A crash can only leave a torn segment at the end of the last file, and that is the case this rule is for. Recovery does not tell it apart from a corrupt segment in the middle of the last file (a disk error, say): then the whole segments after it, which may hold requests already replied to, are cut off as well, and only the log line says so. This is a known limit, kept on purpose; a production system would refuse to start when whole segments follow a bad one.
5. If the snapshot or binlog directory cannot be listed completely, the process refuses to start; it does not start from an empty state.
6. For assets or markets that are no longer in the config (delisted), their balances and orders are dropped during recovery, with one log line each.
7. The rpc service starts only after recovery is complete.

---

## 11. Output

- Writers produce event structs and hand them to the output thread (`nw_exe`), which encodes them as JSON and gives them to a Kafka producer (asnw's `as_kafka`, on librdkafka). The output thread owns the producer: it creates it when it starts, and its callbacks (delivery reports, errors) run on it.
- Output is never lost while the process runs: when the output thread's queue is full, the writer waits for space and does not drop events. At 80% queue usage the entry point already refuses new write requests (section 4), and the events of requests accepted before that fit in the remaining 20%, so waiting is rarely needed. Only when the binlog is broken are waiting events dropped and counted (messages dropped in cli `status`); their requests may or may not be restored after a restart (section 9.5).
- Three topics, `orders`, `trades` and `balances` (`KAFKA_TOPIC_ORDERS` ... in `utils/ut_define.h`: every program has the same), one JSON object per message. The key picks the partition, and Kafka keeps the order within a partition: trades are keyed by market id (the K-line service reads the trades of a market in the order of their ids), orders and balance history by user id. The key is the id in decimal text.
- The producer is idempotent and retries a message for as long as it can (about 23 days, the most librdkafka takes): a message waits for Kafka in its place, and is never written twice nor sent again behind those after it.
- Room is bounded at the entry, not by the producer. The engine turns off the limits of librdkafka's queue (`queue.buffering.max.kbytes` at its most, `queue.buffering.max.messages` 0), so the producer never refuses a message for room, and `kafka.config` may not set them. What the producer holds (the bytes of keys and values, from `as_kafka`'s stats, stored after each message given and each delivery report) counts in `message_queue` with the output thread's queue. When Kafka is slow or away, it grows, and changes are refused at the entry once the two pass 80% (section 4); they go on once Kafka catches up. The check can't be on the thread that produces, as `as_kafka.h` suggests for a program that takes its requests there: between the entry and the producer, the writers and the output thread's queue hold events already taken, which must not be refused later. So the output can pass `message_queue` by what was in flight and by its text being longer than the events: about 1.2 times with Kafka stopped in the test (8 MB of queue, 10 MB with the producer).
- If Kafka refuses a message for good (a topic that cannot be written, a message too large, the retries out) or the producer has a fatal error (the idempotent sequence broken), a message is missing in its place. The output is then broken: write requests are answered "service unavailable" until a restart, as with a broken binlog, and queries work as usual. cli `status` shows it, with the messages and bytes the producer holds, and the messages lost.
- At shutdown, the output thread gives Kafka what is left and waits up to `kafka.flush_timeout` seconds for it to be taken. Anything not taken is counted and logged as lost.
- Kafka settings go to librdkafka unchanged through `kafka.config` (compression, `linger.ms`, TLS and SASL...). The limits of the queue are the engine's, and refused in `kafka.config`. The timeout of a message (`delivery.timeout.ms`) and idempotence are set by the engine too, but `kafka.config` wins over them: leave them out of it, or messages may be lost, or written twice.
- Known limit: messages given to the producer but not yet taken by Kafka are lost when the process is killed (`kill -9`, a crash) or the machine stops; their requests are in the binlog, and a restart does not send them again. Normally that is a few milliseconds of output (`linger.ms`). A production system would mark in the binlog what Kafka has taken, and send the rest again after a restart, with the ids as keys so that readers can drop the copies.
  - `orders`: records only orders that had fills, once when the order finishes, if it had any fill: fully filled, cancelled after a partial fill, or a market order with the rest returned. Orders that end without any fill are not recorded. Section 15 has an idea to record them for most users.
  - `trades`: one line per trade: both order ids and users, price, amount, trade value, both fees and fee assets.
  - `balances`: balance history, each line with a balance id of its own (`i`, a unique key for a history database, see `doc/history_design.md`), recorded only when the total (available + frozen) of one of a user's assets changes: deposit, withdrawal, payments and receipts from trades (`trade`), fees (`fee`). Freezing and unfreezing only move value between the two fields and do not change the total, so they are not recorded. Balance changes of the system user are not recorded. Each line carries what it comes of (`bi`): for `asset.update` its `business_id`, the caller's id of it, which ties the line to the caller's record; for a trade or its fee, the trade id. Each line has the total after it (`bl`, available + frozen); as only what changes the total is a line, the lines of a user and an asset add up in the order of their ids: each `bl` is the one before plus its change. The id is given under the lock of the balance, for a trade as for `asset.update`, so that the order of the ids is the order of the changes, also when a user trades on several writers.
- For balance history caused by trades, the output thread produces the `detail` text (market, order id; the trade id is `bi`); it is not formatted inside the market lock.
- Field names are abbreviated (`i` id, `t` time, `u` user, `m`/`mi` market, `p` price, `q` amount...), and each abbreviation means the same in all three topics. The output volume is on the same order as the trade volume, and the abbreviations make each line 20% to 35% shorter. Orders are encoded by the output thread's own `text_order`, separate from `write_order` used for replies; replies still use full names.
- For the fields, see `matchengine/README.md`.

---

## 12. cli commands

| Command | Purpose |
|---|---|
| `status` | Number of users, resting orders and business ids, the last order, trade and balance ids, binlog sequence numbers (allocated and written), latest snapshot, queue lengths, lock waits and sleeps (market, balance, business id), depth snapshots built and notification connections, binlog lag in records, output queue usage, Kafka (messages and bytes with the producer, lost, broken), write requests refused because of these, dropped output events, number of special fee rates |
| `market` / `market suspend <id or name>` / `market resume <id or name>` | Show, suspend, resume markets (written to the binlog) |
| `fee reload` | Reload fee.json |
| `fee show <user_id>` | Show the user's current fee rates |
| `snapshot` | Take a snapshot now |
| `log <levels>` | Change log levels |

---

## 13. Depth

The depth thread builds depth snapshots periodically. Queries read only the snapshots and do not take the market lock. Each market's depth is updated on the same fixed interval; within one interval, whatever precision and number of levels a query asks for, the result comes from the same snapshot.

**Building snapshots:**

- Each time the order book changes (a resting order is inserted or removed, or a fill reduces a resting order's remainder), `book_version` is incremented inside the write lock. The writer does only this one increment and does not build snapshots.
- The depth thread ticks every 10 ms. The interval `depth_interval_ms` (default 200) is divided into `depth_interval_ms / 10` slots. The i-th market belongs to slot `i % number of slots`, and the k-th tick handles the markets of slot `k % number of slots`. Each market is handled exactly once per interval, and the handling times of the markets are evenly staggered.
- Handling one market: if `book_version` equals the version of the current snapshot, skip it; otherwise take the market read lock once, build a new snapshot, and swap it in.
- Tick numbers are computed from the monotonic clock. If a tick comes late, the missed slots are made up, at most once per market.
- At startup, after recovery is complete and before requests are accepted, one snapshot is built for every market, so a snapshot always exists when a query comes.
- A snapshot merges orders into levels by price and walks at most `depth_max_orders` orders per side. When the walk reaches the limit and the next order, not walked, has the price of the last level, that level is incomplete and is dropped. If it is the only level, that is, the best price alone has more orders than the limit, it is kept with the amount of the orders walked: the price is right and the amount too small, where a dropped level would make the side look empty.
- A snapshot is read-only after it is built and is shared by reference count. A spinlock protects only two steps, "read the pointer and add a reference" and "swap in a new snapshot", and is unrelated to the market lock.

**Notification:**

- The depth thread runs an rpc service, `depth_notify`. Downstream (accessws) connects to it; it needs no subscription and only sends heartbeats.
- When a tick builds new snapshots, it broadcasts one push packet to all connections: command 208, type push, body `[[market_id, version, time], ...]`, that is, the markets whose depth was updated in this tick. Markets whose order book did not change are not notified.
- Only notify, do not push depth data: nobody may care about a given market, and a market has several precisions, so downstream decides which ones to pull.
- When a connection's send buffer exceeds `buf_limit`, the connection is closed; nothing is queued. After downstream connects (including reconnects), it first pulls the depth of all markets, then updates according to notifications.
- Requests sent on the connection (other than heartbeats) are not processed; the connection is closed immediately.

**Changed balances** are told on the same port (command 209), every `balance_notify_interval_ms`: which user and asset, for downstream to ask for (`asset.query`) if it has that user; `me_change.c`.

- All changes of a balance go through one function (`move` in `me_balance.c`), under the lock of the user: it notes the balance. Each round, from one notice to the next, has a number, and the balance keeps the one in which it was noted last: so it is noted once in a round, and any further change is one comparison.
- Each writer thread has a list of its own. The depth thread begins the next round, takes the lists, and tells them. A writer that still sees the round before, and does not note a balance again, does no harm: the change was made under the lock of the user, which who asks for the balance takes later.
- Cost: 16 bytes for each balance, and 1.5% more CPU for each order (measured, within the noise). `0` turns it off.

**Query:**

- The reader reads the current snapshot, merges again by the requested `interval` (asks rounded up to the step, bids rounded down), takes the requested number of levels, and produces the JSON outside the lock.
- The reply carries the snapshot's `version` and its build time `time`. When downstream pulls the depth after a notification, the version in the reply should equal the version in the notification; a larger version means the next snapshot is already in place: it can be used as well, and the notification of it then brings nothing new (accessws does it this way).
- When a request carries the previous version and the snapshot has not changed, only `{"version", "time", "unchanged": true}` is returned, and no levels are produced. The initial version is the process start time in microseconds, so versions do not repeat after a restart.
- The depth that a query sees lags by at most one interval.

---

## 14. Shutdown and crashes

**Shutdown**: `SIGTERM` or `SIGINT` → refuse new requests, wait for the IO threads to hand the requests already received to the writers → close the cli → stop the depth thread, close the notification connections → readers and writers finish their queues → last binlog round (the watermark covers everything) → writers wait for it to be written, then send all waiting replies and events → the output thread gives Kafka what is left and waits up to `kafka.flush_timeout` for it → close connections, wait for a snapshot child still writing, exit.

**Crash**: asnw's `nw_log_catch_crashes` handles SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT, SIGTRAP and SIGSYS:

- Write the log buffers to file (`nw_log_flush_all_signal`), write one line with the signal name to standard error, write the stack of the crashing thread to the log, then end the process with the original signal (a core dump is produced as usual if the system has core dumps enabled).
- asnw worker threads do not block these signals, so the handler runs on the crashing thread.
- When several threads crash at once (shared data gone bad), the first one writes and ends the process; the others wait in the handler for it, at most 5 seconds in case it is stuck, so that the first one's log and stack are written whole. A stack overflow is not caught: the handler would need a stack of its own on every thread.
- Not caught: a crash on a thread of librdkafka, which blocks the signals of a fault in its threads (the kernel ends the process at once, the log buffers are not written); and the `SAN=1` and `TSAN=1` builds, which leave the faults to the sanitizer and its report.
- SIGPIPE is ignored before the handler is set: the handler writes a line to standard error, which, as a pipe whose reader is gone, would otherwise end the process there, before the stack is written.
- Records not yet written to the binlog are lost, but none of their requests has been replied to, and their output events have not been sent either: a reply that says success is never lost (section 9.5).

---

## 15. Ideas, not implemented

Written down to be worked out later; nothing here is decided.

**Orders that end without a fill, recorded for most users.** Today they are never recorded (section 11). Most of them come from programs that place and cancel many orders and trade few of them; for other users they are few, and worth keeping. The engine could decide by itself, with no list kept by hand:

- for each user, count the orders that finished and those of them that had a fill, whatever is recorded, so that the ratio can still be seen once the user's unfilled orders are no longer recorded;
- record the unfilled orders of a user unless the user finishes many orders and few of them have a fill; with a margin between the two thresholds, so that a user does not switch back and forth;
- the orders finished lately (section 5) keep every order either way;
- the front end and the API documents say that unfilled orders of such users are not kept.

The rule (window, thresholds) is to be decided.


