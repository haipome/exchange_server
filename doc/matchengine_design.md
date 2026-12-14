# matchengine 设计

现货撮合引擎 demo 的设计。用法、rpc 参数和回包字段见 [`matchengine/README.md`](../matchengine/README.md)。

状态：**已实现**。

---

## 1. 范围

**做的**

- 多 IO 线程、多写线程、多读线程，共享内存加锁。
- 现货限价单、市价单：下单、撤单、查询。允许自成交，不做防护。
- 用户资产：可用、冻结两个字段；充值、提现，按业务 id 去重。
- 费率跟随用户：默认费率在主配置，特殊费率在独立文件，可以通过 cli 重新加载。
- 持久化：状态变化写 binlog，定期做本地快照，重启后恢复。
- 输出：订单、成交、余额流水写本地文件，每行一条 JSON。
- 一个压测程序（`test/me_bench.c`）和功能测试（`test/me_test.py`）。

**不做的**

- 子账户；资产的显示精度和存储精度分开。
- 止损单、集合竞价、改单、client_id、批量撤单，以及 IOC、FOK、只挂单等订单选项。下单命令预留了 `option` 参数。
- 平台币抵扣手续费、返佣（费率不能为负）。
- 运行中增删资产和市场（需要重启）。运行中只能暂停、恢复市场。
- MySQL、Kafka、Redis、监控上报。

---

## 2. 目录与文件

```
exchange_server/
├── asnw/                   网络库（haipome/asnw 的 asnw/ 目录）
├── utils/                  通用组件
│   ├── ut_define.h         各服务共用：rpc 命令号、错误码、公共常量
│   ├── ut_dec.c/.h         int64 定点数（sdec 的副本）
│   ├── ut_skiplist.c/.h    跳表，订单簿用
│   ├── ut_rwlock.c/.h      读写锁：先自旋再 futex 睡眠，写优先；市场锁和 ut_dict_mt 的表锁、条目锁用
│   ├── ut_rpc*.c/.h        rpc 协议、服务端、客户端（haipome/asnw 的 rpc/ 目录）
│   └── ...                 字典、链表、JSON、日志、配置、打包、crc32、崩溃信号处理
├── matchengine/
│   ├── config.json         主配置
│   ├── assets.json         资产
│   ├── markets.json        市场
│   ├── fee.json            特殊费率表
│   ├── me_main.c           入口：加载配置、按顺序初始化、退出
│   ├── me_config.c/.h      主配置（settings）
│   ├── me_asset.c/.h       资产表：id、名字、精度
│   ├── me_fee.c/.h         费率：默认费率、特殊费率表、重新加载
│   ├── me_balance.c/.h     用户资产：按用户加锁，可用和冻结
│   ├── me_funds.c/.h       充值、提现：业务 id 去重
│   ├── me_market.c/.h      市场表：加载、按 id 和名字查找、市场锁、暂停与恢复
│   ├── me_order.c/.h       订单和订单簿：下单、撤单、撮合、结算、查询
│   ├── me_depth.c/.h       深度线程：定时生成快照、通知下游；引用计数共享、按精度合并
│   ├── me_server.c/.h      rpc 服务：收包、检查参数、分发、回包编码
│   ├── me_writer.c/.h      写线程和写命令
│   ├── me_reader.c/.h      读线程和读命令
│   ├── me_binlog.c/.h      binlog：记录、刷新、归并、写文件、重放
│   ├── me_snapshot.c/.h    快照：屏障、fork、写入、加载、清理
│   ├── me_message.c/.h     输出：订单、成交、余额流水写本地文件
│   └── me_cli.c/.h         命令行：状态、暂停市场、重载费率等
├── test/
│   ├── me_test.py          功能测试，含重启恢复、kill -9 恢复
│   ├── me_crash_test.py    崩溃测试：压测中 kill -9、截断 binlog，检查资产守恒和冻结
│   └── me_bench.c          压测程序
└── doc/
```

---

## 3. 配置

所有配置来自本地文件，用 `ut_config` 读取，只在启动时加载（特殊费率表可以用 cli 重新加载）。配置有错时拒绝启动，在标准错误输出写 `config: 段.字段: 原因`。

**config.json**

```json
{
    "log": {
        "path": "/var/lib/matchengine/log/me",
        "flag": "fatal, error, warn, info",
        "shift": "day",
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
    "message_keep_days": 3,
    "message_queue": 67108864
}
```

| 字段 | 含义 |
|---|---|
| `svr.thread_count` | IO 线程数 |
| `writer_num`、`reader_num` | 共享写线程数、读线程数，各 1 到 256。写线程总数是独占市场数加 `writer_num`，不超过 256（第 4 节） |
| `worker_queue` | 每个写线程、读线程的任务队列字节数（和 `worker_spin_us` 一样，写线程和读线程共用） |
| `lock_spin_us` | 市场锁和 `ut_dict_mt` 的锁（用户资产、业务 id）被占用时，先自旋这么久（微秒）再睡眠；0 表示直接睡眠 |
| `worker_spin_us` | 写线程、读线程的队列空了以后，先空转这么久（微秒）再睡眠；0 表示直接睡眠 |
| `rpc_checksum` | 回包是否带 crc32。请求带了 crc32 的照样校验，没带的不校验 |
| `depth_interval_ms` | 每个市场的深度快照周期，20 到 10000，必须是 10 的倍数（第 13 节） |
| `depth_max_orders` | 每边最多由多少张订单生成快照，默认 1000，100 到 1000000。生成快照要在市场读锁下遍历这些订单，越大越拖慢撮合 |
| `depth_notify` | 深度通知服务：监听地址等，同 `svr`；不能设 `thread_count`，`buf_limit` 至少 1 |
| `assets`、`markets`、`fee` | 其他配置文件，相对主配置所在的目录 |
| `default_taker_fee`、`default_maker_fee` | 默认费率 |
| `market_order_protect` | 市价单最多吃到离对手方最优价多远，默认 0.05（5%），0 到 1 之间，不含两端；市场可以在 `markets.json` 里单独设置（第 7.1.1 节） |
| `data_dir` | 数据目录：`binlog/`、`snapshot/`、`message/` |
| `binlog_flush_interval_ms` | binlog 每隔多少毫秒刷一次，1 到 1000，默认 1。写请求的回包等 binlog 写入后才发出，平均多等半个周期（第 9 节） |
| `binlog_fsync` | binlog 每次写入后是否 `fdatasync` |
| `binlog_file_size` | binlog 文件到这个大小后换新文件 |
| `snapshot_interval`、`snapshot_keep` | 每隔多少秒做一次快照，保留最近几个（第 10 节） |
| `update_keep_days` | 业务 id 记住多少天 |
| `message_keep_days` | 输出文件保留多少天 |
| `binlog_max_lag` | 已分配、还没写进 binlog 文件的记录超过这么多条时，拒绝写请求（服务忙），默认 100 万，至少 100 |
| `message_queue` | 输出线程队列的字节数，默认 64 MB，64 KB 到 1 GB；用到 80% 时拒绝写请求（服务忙） |

**assets.json**：资产的 `id`、`name`、`prec`。

```json
[
    {
        "id": 1,
        "name": "BTC",
        "prec": 8
    }
]
```

**markets.json**：市场的 `id`、`name`、`stock`、`money`、`price_prec`、`amount_prec`、`min_amount`，可选的 `dedicated`（默认 false：是否独占一个写线程，第 4 节）和 `market_order_protect`（默认取 `config.json` 的值）。

```json
[
    {
        "id": 1,
        "name": "BTCUSDT",
        "stock": "BTC",
        "money": "USDT",
        "price_prec": 2,
        "amount_prec": 6,
        "min_amount": "0.0001"
    }
]
```

**fee.json**：特殊费率表，不在表里的用户用默认费率。

```json
[
    {
        "user_id": 10001,
        "taker": "0.0005",
        "maker": "0"
    }
]
```

**启动时的校验**

- 资产：id 大于 0，id 和名字都不重复；`0 ≤ prec ≤ 18`。
- 市场：id 大于 0，id 和名字都不重复；stock、money 是两个不同的已配置资产；`0 ≤ amount_prec ≤ stock 的精度`；`0 ≤ price_prec ≤ 18`；`min_amount > 0`，按 `amount_prec` 读。
- 费率：`0 ≤ 费率 < 1`，按 8 位小数读（`FEE_PREC`）。
- 带小数的值写成字符串（`"0.001"`），整数可以直接写。

---

## 4. 线程与请求流

```
IO 线程 × thread_count（rpc_svr + nw_hub）
   收包 → 解析 JSON 参数 → 逐个检查参数 → 按命令分发
   │
   ├─ 下单、撤单 → 市场的写线程（market_t.writer）       同一市场的请求按顺序执行
   ├─ asset.update → 共享写线程 [user_id % writer_num]
   ├─ 读命令 → 读线程，轮流选
   ├─ asset.list、market.list → 在 IO 线程直接回答（不变的数据）
   └─ 写线程的回包：收到订单等原始值，在 IO 线程上编码 JSON 再发出

写线程 × (独占市场数 + writer_num)（nw_exe）   市场锁 + 用户资产锁；生成 binlog 记录和输出事件
读线程 × reader_num（nw_exe）    读锁；锁内复制数据，锁外编码 JSON，自己发出回包
binlog 线程 × 1（nw_exe）        归并各写线程的记录，写文件
输出线程 × 1（nw_exe）           把事件编码成 JSON，写本地文件
深度线程 × 1（nw_exe）           定时生成深度快照，运行深度通知服务（第 13 节）
主线程                           cli；定时器：binlog 刷新、快照、业务 id 过期、旧费率表释放
```

**写线程按市场分配：**

- 每个市场只由一个写线程处理：它的订单簿只在这个线程的缓存里，市场锁上没有写线程之间的竞争（读线程、深度线程仍拿读锁）。
- `dedicated: true` 的市场各独占一个写线程，按配置文件里的顺序编号 0、1、2……；其余市场按配置文件里的顺序轮流分到之后的 `writer_num` 个共享写线程。热门市场设为独占，长尾市场共用。
- `asset.update` 只分到共享写线程（`user_id % writer_num`），不占用独占线程。cli 暂停、恢复市场的任务交给这个市场的写线程，和它的订单排在同一个队列里。
- 映射只在运行期存在，不进 binlog 和快照：binlog 记录的是状态变化的结果，重放不依赖当时由哪个线程执行。改了 `dedicated` 或 `writer_num` 后重启，恢复的状态不变。
- 独占写线程的线程名是 `me_w` 加市场名（截到 15 个字符），共享的是 `me_writer` 加编号；cli `market` 列出每个市场的写线程。
- 顺序：同一个市场的下单、撤单按到达顺序执行。同一个用户发往不同写线程的请求（不同市场的订单，充值和随后的下单）不保证顺序：后一个依赖前一个的结果时，要等前一个的回包再发。
- 用户资产锁仍是每个用户一把：一个用户在几个市场同时交易时，几个写线程会抢它，但这把锁只在改余额时持有片刻。

- 任务队列满时（`nw_exe_add` 返回 -1），立即回"服务忙"（错误码 8），不排队等待。
- binlog 或输出跟不上时，写请求（下单、撤单、`asset.update`）在 IO 线程上直接回"服务忙"，查询照常：已分配、还没写进文件的 binlog 记录超过 `binlog_max_lag` 条，或输出队列用到 `message_queue` 的 80%。主线程在每个刷新周期（1 毫秒）算一次，结果放在一个标志里，IO 线程只读这个标志，不去读各个队列的计数。状态变化时记一行日志，cli `status` 显示落后的记录数、输出队列的用量和拒绝的次数。
- 写线程通过 `rpc_hub_send` 把回包的原始值交给连接所在的 IO 线程，由 IO 线程生成 JSON 和 rpc 包。写线程上不生成 JSON。
- 读线程在释放市场锁、用户资产锁之后，自己生成 JSON，用 `rpc_svr_send` 发出。

---

## 5. 数据结构

所有数值用 `dec_t`（int64 定点数），每个字段的精度固定：余额用资产精度，价格用 `price_prec`，数量用 `amount_prec`。

**资产**（启动后只读，不加锁）

```c
typedef struct asset_t {
    uint32_t id;
    char     name[ASSET_NAME_MAX_LEN + 1];
    int      prec;
} asset_t;
```

按 id 和按名字各一个字典。

**用户资产**

```c
typedef struct balance_t {
    dec_t available;
    dec_t frozen;       /* 挂单冻结 */
} balance_t;
```

- `dict_balance`：`ut_dict_mt`，键是 user_id，值是这个用户的 `ut_dict`（资产 id → `balance_t`）。
- 只有实际持有的资产才有记录，可用和冻结都为 0 时删除。
- 余额的值一律是资产精度。

**市场**

```c
typedef struct market_t {
    uint32_t        id;
    char            name[MARKET_NAME_MAX_LEN + 1];
    const asset_t  *stock;
    const asset_t  *money;
    int             price_prec;
    int             amount_prec;
    dec_t           min_amount;
    dec_t           protect;        /* 市价单的价格保护，第 7.1.1 节 */
    bool            dedicated;      /* 是否独占一个写线程，第 4 节 */
    int             writer;         /* 处理它的订单的写线程 */

    rwlock_t        lock;           /* 市场锁，第 6 节 */

    uint32_t        status;         /* 正常 / 暂停 */
    dec_t           last;           /* 最新成交价，没有成交时为 0 */
    skiplist_t     *asks;           /* 价格升序，同价按订单号 */
    skiplist_t     *bids;           /* 价格降序，同价按订单号 */
    dict_t         *orders;         /* 订单号 → order_t */
    dict_t         *user_orders;    /* user_id → 该用户在本市场的挂单（跳表，新订单在前） */

    uint64_t            book_version;   /* 订单簿每变一次加 1，第 13 节 */
    struct depth_snap  *depth;          /* 最新的深度快照 */
    pthread_spinlock_t  depth_lock;
} market_t;
```

市场在启动后不增删，按 id 和按名字各一个只读字典。

**订单**

```c
typedef struct order_t {
    uint64_t    id;
    market_t   *market;
    uint32_t    user_id;
    uint32_t    type;           /* 1 限价，2 市价 */
    uint32_t    side;           /* 1 卖，2 买 */
    uint32_t    option;         /* 预留 */
    double      create_time;
    double      update_time;
    dec_t       price;          /* price_prec；市价单是保护价 */
    dec_t       amount;         /* amount_prec；市价买单是要花的 money */
    dec_t       left;           /* 同 amount */
    dec_t       frozen;         /* 卖单是 stock，买单是 money，按其精度 */
    dec_t       filled_stock;   /* amount_prec */
    dec_t       filled_money;   /* money 的精度 */
    dec_t       money_fee;      /* money 的精度 */
    dec_t       stock_fee;      /* stock 的精度 */
    char        source[SOURCE_MAX_LEN + 1];
} order_t;
```

- 订单号、成交号由全局原子计数器分配，计数器的值随 binlog 和快照保存。
- 时间戳由写线程取，写进订单和 binlog；恢复时不重新计算。
- 不限制单个用户、单个市场的挂单数，挂单受用户余额限制。
- 内存分配用 jemalloc（普通构建链接，sanitizer 构建不链接）。订单、订单簿跳表的节点、订单字典的条目都在市场写锁内分配，又常常由另一个写线程释放（挂单方的订单由吃单方的写线程结束）。glibc 处理跨线程的 free 时，要拿分配方 arena 的锁，于是在市场锁内等另一把锁，拉长了市场锁的持有时间。在 4 核机器上实测，jemalloc 比 glibc 吞吐高 38% 到 57%，锁睡眠次数减半；在 glibc 上给订单加线程本地缓存只能拿回一部分，用了 jemalloc 之后这个缓存不再有收益，所以没有保留。

**数值范围**

下单时检查：数量换算成 stock 精度后的系数、价格 × 数量换算成 money 精度后的系数，都不超过 `ME_MAX_COEF`（10^18，精度 8 位的资产是 100 亿），约为 int64 上限的九分之一。一张订单的冻结、成交、累计成交和手续费都不超过它，不会溢出。跨订单的合计（深度里同一价位的数量）可能超过 int64，这时封顶在最大值。单个余额的上限是 int64 本身（精度 8 位时约 920 亿），资产的精度要按它来定，不能配得太高。

---

## 6. 锁

| 层级 | 锁 | 持有方式 |
|---|---|---|
| 1 | 业务 id 去重表的条目（`dict_funds`） | `asset.update` 全程；同一个业务 id 的第二个请求在这里等第一个做完 |
| 1 | 市场锁（`market_t.lock`） | 写请求全程持写锁，读请求持读锁 |
| 2 | 用户资产锁（`dict_balance` 的条目，每个用户一把） | 短锁：每次改余额拿一次，改完、记下 binlog 后立即释放 |

规则：

1. 加锁顺序：层级 1 → 层级 2。
2. 层级 2 的锁是叶子：持有时不再拿任何其他锁。
3. 一次请求只锁一个市场。
4. 同一时刻最多持有一个用户的资产锁。
5. 费率表不加锁，见第 7.4 节。

`ut_dict_mt` 查找时先 pin 住条目、放开表锁，再等条目锁，不会出现"持着表锁等条目锁"。

**市场锁和 `ut_dict_mt` 的锁（表锁，以及用户资产、业务 id 的条目锁）都是 `ut_rwlock`：**

- 抢不到时先自旋（只读检查锁状态，空闲了才 CAS），超过 `lock_spin_us` 才用 futex 睡眠。
- 写优先：有写者在等时，新来的读者也等；解锁时先唤醒睡眠的写者。写者持续到来时读者可能饿死。
- 状态字只通过 CAS 改变；睡眠方先登记再复查锁状态，解锁方先放锁再看登记数，都用顺序一致的原子操作，不会丢失唤醒。

---

## 7. 撮合与结算

### 7.1 下单（限价）

1. **IO 线程检查参数：**
   - user_id 不能是 0（系统用户）；市场存在；方向是 1 或 2；
   - 数量和价格按市场精度读，精度之外有非 0 小数的拒绝，不截断；
   - 数量大于 0 且不小于 `min_amount`，价格大于 0；
   - 不超过第 5 节的数值范围。
2. **写线程**拿市场写锁；市场暂停则拒绝。
3. **冻结**（拿用户资产锁，改完即放）：
   - 卖单：冻结数量，按 stock 精度；
   - 买单：冻结 `价格 × 数量`，向上取整到 money 精度；
   - 可用余额不足则拒绝。
4. **撮合：** 对手方的最优价能成交就逐笔成交（第 7.2 节），直到吃单方没有剩余，或对手方的价格不再能成交。
5. **剩余部分：** 有剩余就挂进订单簿；没有剩余，或者无法继续撮合，订单结束，退回剩余的冻结额。
6. 记 binlog、生成输出事件，释放市场锁，回包。

### 7.1.1 市价单

市价单按对手方的价格从最优开始逐档成交，对手方吃完或者钱花完为止，**从不挂进订单簿**，剩余的冻结额退回。

- **数量的含义**：卖单的 `amount` 是要卖的 stock，按 `amount_prec` 读，不小于 `min_amount`；买单的 `amount` 是要花的 money，按 money 的精度读，大于 0。订单的 `left` 也照此：买单剩下的是还能花的 money。`type` 为 2（限价单为 1），`price` 是保护价。
- **对手方为空**时直接拒绝（错误码 16），不冻结。
- **冻结**：卖单冻结要卖的 stock；买单冻结全部要花的 money。
- **每一档**：卖单的成交量是剩余数量和这一档的较小值；买单先算剩下的 money 在这一档的价格能买多少，向下取整到 `amount_prec`，再和这一档取较小值；一个最小单位都买不起时停止，剩下的零头退回。成交额、手续费和限价单相同（第 7.2、7.3 节）。
- **价格保护**：开始撮合时，以对手方的最优价为准，买单最多吃到 `最优卖价 × (1 + market_order_protect)`（向下取整到 `price_prec`），卖单最多吃到 `最优买价 × (1 - market_order_protect)`（向上取整）。下一档超过这个价就停止，剩余的退回，不报错。以对手方的最优价而不是最新成交价为准：后者可能已经过时，和此刻的订单簿差得很远。
- binlog 只记成交带来的变化（双方余额、挂单方订单、市场最新价），市价单自己不进订单簿，没有订单记录；有成交时在输出文件 `orders` 里记一次。

### 7.2 每笔成交

成交价 `p` 是挂单方的价格，成交量 `a` = min(吃单方剩余, 挂单方剩余)。

- 成交额 `money = p × a`，向零截断到 money 精度。买方付出和卖方收到的都是这个数。
- 卖方：冻结的 stock 减 `a`，可用的 money 加 `money`。
- 买方：冻结的 money 减 `money`，可用的 stock 加 `a`。
- 两张订单的 `left`、`frozen`、`filled_stock`、`filled_money` 和手续费字段相应更新；市场的 `last` 改为 `p`。
- 订单结束（全部成交或撤单）时，剩余的冻结额全部退回可用余额。

一个买单各次成交的 `money` 之和不超过下单价 × 总量，也就不超过冻结额，所以冻结一定够付；买卖双方的 `money` 相同，资产守恒。

### 7.3 手续费

费率在成交时按用户取：吃单方用自己的 taker 费率，挂单方用自己的 maker 费率。

| 方向 | 手续费 |
|---|---|
| 卖方 | `money × 费率`，从收到的 money 中扣 |
| 买方 | 可用的 money ≥ `money × 费率` 时，从可用的 money 中扣；否则改为 `a × 费率`，从收到的 stock 中扣 |

- 手续费向零截断到所扣资产的精度。
- 扣下的手续费计入系统用户（user_id = 0）的可用余额。

### 7.4 费率表

- 特殊费率表是一个只读的字典（user_id → taker、maker），通过一个原子指针发布。写线程读取时只做一次原子读，不加锁。
- cli 重新加载：读文件、校验、建新表，原子替换指针；旧表 10 秒后释放。
- 费率按 8 位小数读（`FEE_PREC`）。binlog 不记录费率，只记录它造成的余额和订单的变化。

### 7.5 撤单

拿市场写锁 → 从订单簿和索引中移除 → 退回剩余的冻结额 → 记 binlog、生成输出事件 → 回包。

---

## 8. rpc 命令

请求体是参数的 JSON 数组，回包是 `{"error": null | {"code", "message"}, "result": ..., "id": ...}`。参数、限制和回包字段见 `matchengine/README.md`。

| 命令 | 号 | 读/写 |
|---|---|---|
| `asset.list` | 101 | IO 线程直接回答 |
| `asset.query` | 103 | 读 |
| `asset.update` | 104 | 写 |
| `order.put_limit` | 201 | 写 |
| `order.put_market` | 202 | 写 |
| `order.cancel` | 203 | 写 |
| `order.depth` | 205 | 读 |
| `order.pending` | 206 | 读 |
| `order.pending_detail` | 207 | 读 |
| `depth.notify` | 208 | 推送：深度通知端口上，撮合引擎主动发出 |
| `market.list` | 301 | IO 线程直接回答 |
| `market.status` | 303 | 读 |

- 请求里资产和市场一律用 id；名字保留在配置、回包、输出流水和日志里。binlog 和快照里也用 id，改名字不影响重启恢复。
- 错误码：1 参数错误、2 内部错误、3 服务不可用、4 没有这个命令、8 服务忙、10 余额不足、11 数量太小、12 订单不存在、13 用户不符、14 重复的业务 id、15 市场暂停、16 市价单的对手方为空。命令号和错误码定义在 `utils/ut_define.h`。

---

## 9. binlog

### 9.1 记录内容（状态变化后的值）

| 类型 | 内容 |
|---|---|
| 余额 | user_id、资产 id、可用、冻结 |
| 订单 | 一张在订单簿里的订单的全部字段：新挂的，或者被成交改变的 |
| 订单删除 | 市场 id、订单号 |
| 市场 | 市场 id、状态、最新价 |
| 业务 id | user_id、资产 id、业务名、业务 id、时间 |
| 全局 | 订单号、成交号计数器 |

- 每条记录带一个全局序号，在持有对应的用户资产锁或市场锁时分配。
- 同一次持有用户资产锁期间，同一资产的多次变化只在释放锁时记一条最终值。
- 订单号、成交号计数器只在变化时记录，空闲时 binlog 不增长。

文件由 segment 组成，每轮写入（9.2 节）是一个 segment：

```
| size u32 | crc32 u32 | 第一条序号 u64 | 最后一条序号 u64 | 记录数 u32 | 记录 ... |
```

`size` 是记录部分的长度，crc32 是它之后全部内容（两个序号、记录数和记录）的校验和。一条记录：

```
| size u32 | 序号 u64 | 类型 u8 | 内容 |
```

`size` 是它之后部分的长度。内容用 `ut_pack` 打包，`dec_t` 是 1 字节精度加 8 字节系数。

一个 segment 只包含完整的请求，恢复时整段重放或者整段丢弃：崩溃后恢复出来的，总是某两个请求之间的状态，不会出现半个请求（冻结了却没有订单，成交只结算了一方）。

### 9.2 写入

1. 每个写线程有自己的 binlog 缓冲；一次请求的所有记录（包括挂单方的结算）都写在执行它的线程的缓冲里。写线程每处理完一个任务，在缓冲里标记一次"请求结束"（`binlog_request_end`）。这个标记只在内存里，不写进文件。
2. 每隔 `binlog_flush_interval_ms` 毫秒，主线程向每个写线程投递一个刷新任务。缓冲是空的写线程只交水位线，不交缓冲。已分配的序号都已写进文件时（空闲），这一轮跳过，不唤醒任何线程：没有要写的记录，也没有在等的回包。写线程处理到它时正处在请求之间，交出缓冲，并带上水位线：当时全局序号计数器的值。
3. binlog 线程收齐每个写线程的一个批次，就是一轮。每个写线程还没写进文件的记录各自保存，保持这个线程的顺序和请求边界。binlog 线程一次取走所有已经收齐的轮次，水位线取最后一轮的（组提交）：上一次写入、`fdatasync` 正在进行时到达的轮次，下一次一起写，磁盘越慢，一次写得越多。
4. 切点：先取 `C` = 各线程水位线的最小值。`C` 可能落在另一个写线程某个请求的中间，这时切点退到这个请求的第一条记录之前；反复检查，直到没有请求被切开（`request_cut`）。
5. 各写线程在切点之前的记录按序号多路归并，写成一个 segment，一次 write；切点之后的留到下一次。没有可写的记录就不写。
6. 文件内容因此是全局序号的一个连续、没有空洞的前缀，而且每个 segment 结束在所有请求之间。
7. crc32 由 binlog 线程在写文件前计算，不在写线程的锁内计算。
8. 回包等落盘：见 9.5 节。

### 9.3 文件

- `data_dir/binlog/<第一条记录的序号，20 位>.bin`。下一个 segment 写进新文件的情况：文件到了 `binlog_file_size`；做了一次快照（10.1 节）；进程每次启动。
- 序号是单调递增的 64 位数，不归零。
- `binlog_fsync` 为 true 时，每次写入后 `fdatasync`。

### 9.4 写入失败

一条记录写不进去（磁盘、内存）时，binlog 进入 broken 状态：

- 不再写任何记录，文件保持是一段完整的连续序号，重启后能恢复到出错前的状态。
- 写了一半的 segment 用 `ftruncate` 截掉。
- 会改变状态的请求一律拒绝（错误码 3），cli 的 `status` 显示 BROKEN。需要重启进程。

### 9.5 回包等 binlog

写请求（下单、撤单、`asset.update`）的回包，以及它们的输出事件（订单、成交、余额流水），等 binlog 写下这个请求之后才发出：回包说成功的，进程崩溃后一定还在（`binlog_fsync` 为 true 时，断电也在）。

- 写线程处理完一个请求，读一次全局序号计数器，记为 W。W 不只覆盖这个请求自己的记录，也覆盖它可能读到的、其他写线程的请求造成的状态：比如"余额不足"的拒绝，依据的是别的请求留下的余额。没有写记录的请求也照这个规则等。
- 回包和事件按顺序追加到写线程自己的待发缓冲（`me_writer.c` 的 `pending_buf`）：一块线性缓冲，从尾部追加、从头部放行，空了就回到开头。同一个写线程的 W 单调不减，所以只从头部放行。
- binlog 线程每写完一个 segment（`binlog_fsync` 时包括 `fdatasync`），更新 `written_last`，并给每个写线程投一个很小的任务（`TASK_DURABLE`）。写线程每处理完一个任务，把 W ≤ `written_last` 的回包交给 IO 线程、事件交给输出线程。写线程正忙、队列满时这个任务投不进去，它处理下一个任务时照样会检查。
- binlog 进入 broken 状态时，等待中的回包改为"服务不可用"，事件丢弃并计入丢弃数：它们的请求重启后不会恢复。
- 不等的：IO 线程上就能回答的错误（参数错误、服务忙）、`asset.list` 和 `market.list`、读线程的查询、深度。查询可能看到还没写进 binlog 的状态。
- 没有收到回包的请求，结果不确定：可能已经执行。`asset.update` 可以用同一个 `business_id` 重试；下单没有幂等的标识，重试可能重复下单。

---

## 10. 快照与恢复

### 10.1 快照

1. 主线程向所有写线程、读线程各投递一个快照任务，所有线程在屏障上会合：都处在请求之间，不持有任何锁。
2. 记下当前的全局序号 S，把日志缓冲写入文件，`fork()`。
3. 父进程放开屏障。每个写线程在处理下一个请求之前，先把缓冲交给 binlog 线程，水位线就是 S（`binlog_snapshot_flush`）。这一轮的切点正好是 S：所有写线程都停在请求之间，没有请求跨过 S。binlog 线程写出以 S 结束的 segment，下一个 segment 写进新文件 `<S+1>.bin`。快照 `<S>.snap` 之后的变化，从 `<S+1>.bin` 的第一条记录开始。
4. 子进程把余额、订单、市场状态、业务 id、全局计数器写进 `data_dir/snapshot/<S>.snap.tmp`，写完改名为 `<S>.snap`。
5. 每隔 `snapshot_interval` 秒做一次，cli 的 `snapshot` 命令也可以立即做一次。
6. 保留最近 `snapshot_keep` 个快照，删掉最旧的保留快照之前的 binlog 文件：这些文件的记录都已经在快照里，整个文件删除。

快照文件的格式：

```
| "MESNAP01" | S u64 | 条目 ... | 0 u8 | 之前全部内容的 crc32 u32 |
```

每个条目是 binlog 的类型（u8）、内容长度（u32）和内容，内容和同类型的 binlog 记录相同。

### 10.2 恢复

1. 从最新的快照开始加载；校验失败就改用前一个。
2. 从起始序号不超过 S+1 的最新文件读起，正常情况下就是 `<S+1>.bin`，从它的第一条记录开始重放。父进程在快照这一轮写出之前就崩溃时（子进程照样写完快照），没有 `<S+1>.bin`，从包含 S 的文件读起，跳过序号不超过 S 的记录。
3. 一次读一个 segment：先检查长度和 crc32，通过后重放其中的记录。文件之间、segment 之间、记录之间的序号必须连续。
4. 最后一个文件末尾残缺或校验失败的 segment 整段截掉；其他位置的残缺、序号不连续、读文件出错，都拒绝启动。
5. 快照或 binlog 目录列不全时拒绝启动，不从空状态启动。
6. 配置里已经没有的资产或市场（下架），它们的余额和订单在恢复时丢弃，每条记一行日志。
7. 恢复完成后，才启动 rpc 服务。

---

## 11. 输出

- 写线程生成事件结构体，交给输出线程（`nw_exe`），由它编码成 JSON 并写文件。
- 输出不丢：输出线程的队列满时，写线程等它腾出地方，不丢弃事件。队列用到 80% 时入口已经拒绝新的写请求（第 4 节），之前收下的请求的事件放得进剩下的 20%，所以很少需要等。只有 binlog 坏了的时候，等待中的事件才丢弃并计数（cli `status` 的 messages dropped），它们的请求重启后不会恢复。
- 三类文件，每行一条 JSON，按小时切分，保留 `message_keep_days` 天：
  - `orders`：只记录有成交的订单，在它结束时记一次：全部成交，或部分成交后被撤销。没有任何成交就撤销的订单不记录。
  - `trades`：每笔成交一行：双方订单号和用户、价格、数量、成交额、双方手续费和付费资产。
  - `balances`：余额流水，只在用户某个资产的总额（可用 + 冻结）变化时记录：充值、提现、成交的收付（`trade`）、手续费（`fee`）。冻结和解冻只在两个字段之间移动，总额不变，不记录。系统用户的余额变化不记录。
- 成交引起的余额流水，`detail`（市场、订单号、成交号）由输出线程生成文本，不在市场锁内格式化。
- 字段见 `matchengine/README.md`。

---

## 12. cli 命令

| 命令 | 作用 |
|---|---|
| `status` | 用户数、挂单数、业务 id 数、订单号和成交号、binlog 序号（已分配和已写入）、最近的快照、队列长度、锁（市场、用户资产、业务 id）的等待和睡眠次数、生成的深度快照数和通知连接数、binlog 落后的记录数、输出队列的用量、因此拒绝的写请求数、丢弃的输出事件、特殊费率数 |
| `market` / `market suspend <id 或名字>` / `market resume <id 或名字>` | 查看、暂停、恢复市场（写 binlog） |
| `fee reload` | 重新加载 fee.json |
| `fee show <user_id>` | 查看用户当前的费率 |
| `snapshot` | 立即做一次快照 |
| `log <levels>` | 调整日志级别 |

---

## 13. 深度

深度由深度线程定时生成快照，查询只读快照，不拿市场锁。每个市场的深度按同一个固定周期更新，同一周期内不论按什么精度、取多少档，都来自同一份快照。

**快照生成：**

- 订单簿每变一次（挂单插入、移除、成交减少挂单剩余），`book_version` 在写锁内加 1。写线程只做这一次加法，不生成快照。
- 深度线程每 10 ms 一个 tick。周期 `depth_interval_ms`（默认 200）分成 `depth_interval_ms / 10` 个 slot，第 i 个市场属于 slot `i % slot 数`，第 k 个 tick 处理 slot `k % slot 数` 的市场。每个市场恰好每个周期处理一次，各市场的处理时刻均匀错开。
- 处理一个市场：`book_version` 等于当前快照的版本就跳过；否则拿一次市场读锁生成新快照，换上。
- tick 号按单调时钟计算。某次 tick 来晚了，补做落下的 slot，每个市场最多一次。
- 启动时，恢复完成后、开始接收请求前，为所有市场各生成一份快照，所以查询时快照总是存在。
- 快照按价格合并成档位，每边最多遍历 `depth_max_orders` 张订单；遍历到上限时，最后一档可能没加全，丢掉不给。
- 快照生成后只读，靠引用计数共享。一把自旋锁只保护"读出指针并加引用"和"换上新快照"这两步，和市场锁无关。

**通知：**

- 深度线程上运行一个 rpc 服务 `depth_notify`，下游（cachecenter）连上来，不需要订阅，只发心跳。
- 一个 tick 生成了新快照，就向所有连接广播一个推送包：命令 208，类型 push，body 是 `[[market_id, version, time], ...]`，即本 tick 更新了深度的市场。订单簿没变的市场不通知。
- 只通知、不推深度数据：不一定有人关心某个市场，一个市场又有多种精度，拉哪些由下游决定。
- 连接发送缓冲超过 `buf_limit` 就断开，不排队。下游连上（包括重连）后，先拉一遍所有市场的深度，再按通知更新。
- 连接上发来的请求（心跳以外）不处理，连接直接断开。

**查询：**

- 读线程读当前快照，按请求的 `interval` 再合并（卖盘向上取整到步长，买盘向下取整），截取请求的档数，在锁外生成 JSON。
- 回包带快照的 `version` 和生成时间 `time`。下游收到通知后拉深度，回包的版本应该等于通知里的版本；更大说明下一份快照已经换上，丢弃这次结果，等下一条通知。
- 请求带上次的版本而快照没有变化时，只回版本，不生成档位。版本号的初值是进程启动时的微秒数，重启后不会重复。
- 查询看到的深度最多落后一个周期。

---

## 14. 停止与崩溃

**停止**：`SIGTERM` → 拒绝新请求，等 IO 线程把已收到的请求交给写线程 → 停止深度线程，断开通知连接 → 写线程处理完队列 → 最后一轮 binlog（水位线取全部）→ 写线程等它写完，发出所有等待中的回包和事件 → 输出线程写完 → 关闭连接，退出。

**崩溃**：`ut_signal` 接管 SIGSEGV、SIGBUS、SIGFPE、SIGILL、SIGABRT：

- 把各日志缓冲写入文件，在标准错误输出写一行信号名，把崩溃线程的堆栈写进日志，再按原信号结束进程（系统开了 core dump 就照常生成）。
- asnw 的工作线程不屏蔽这几个信号，处理函数在崩溃的线程上执行。
- 还没写进 binlog 的记录会丢失，但它们的请求都还没有回包，输出事件也还没有发出：回包说成功的不会丢（9.5 节）。
