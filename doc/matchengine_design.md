# matchengine 设计方案（草案）

撮合引擎 demo 的设计。进程模型和模块划分参考 coinex_exchange_server 的 matchengine，在其基础上简化，并采纳 `coinex_exchange_server/doc/matchengine_concurrency.md` 中讨论过的改进。

状态：**已确认**。按第 13 节的顺序实现。

---

## 1. 范围

**要做的**

- 多 IO 线程、多写线程、多读线程，共享内存加锁（同 coinex）。
- 现货限价单：下单、撤单、查询；自成交允许，不做防护。
- 用户资产：可用、冻结、锁定三个字段；充值、提现（按业务 id 去重）、锁定、解锁。
- 费率跟随用户：默认费率在主配置，特殊费率在独立文件，可通过 cli 重新加载。
- 持久化：状态变化 binlog + 本地文件快照，重启后恢复。
- 输出：订单、成交、余额流水写本地文件（每行一条 JSON），代替 Kafka 和历史库。只记录有实质内容的：余额总额变化了才记流水，订单有成交才记录（第 11 节）。
- 一个压测客户端。

**不做的**（相对 coinex）

- account（子账户）、资产的双精度（`prec_save` / `prec_show`）。
- 市价单、止损单、集合竞价、改单、client_id、批量撤单、订单选项（IOC、FOK、只挂单）。下单命令预留 `option` 字段。
- 平台币抵扣手续费。
- 运行中增删资产和市场（需要重启）；运行中只能暂停、恢复市场。
- MySQL、Kafka、Redis、监控上报。

---

## 2. 目录与文件

```
exchange_server/
├── asnw/                   网络库
├── utils/                  通用组件（已有），本次新增：
│   ├── ut_define.h         各服务共用：rpc 命令号、错误码、公共常量
│   ├── ut_skiplist.c/.h    从 coinex 移植，订单簿用
│   ├── ut_list.c/.h        从 coinex 移植（如需要）
│   └── ut_rwlock.c/.h      读写锁：先自旋再 futex 睡眠，写优先；市场锁用
├── matchengine/
│   ├── makefile
│   ├── config.json         主配置
│   ├── assets.json         资产
│   ├── markets.json        市场
│   ├── fee.json            特殊费率表
│   ├── me_main.c           入口：加载配置、初始化顺序、退出
│   ├── me_config.c/.h      主配置（settings）
│   ├── me_asset.c/.h       资产表：id、名字、精度
│   ├── me_fee.c/.h         费率：默认费率、特殊费率表、重新加载
│   ├── me_balance.c/.h     用户资产：按用户加锁、三个字段
│   ├── me_funds.c/.h       资金操作：充值、提现、锁定、解锁、业务 id 去重
│   ├── me_market.c/.h      市场表：加载、按 id 和名字查找、市场锁、暂停与恢复
│   ├── me_match.c/.h       订单簿：下单、撤单、撮合、结算、查询
│   ├── me_server.c/.h      rpc 服务：收包、分发、回包编码
│   ├── me_writer.c/.h      写线程（nw_exe）和写命令
│   ├── me_reader.c/.h      读线程（nw_exe）和读命令
│   ├── me_binlog.c/.h      状态变化日志：记录、刷新、归并、重放
│   ├── me_snapshot.c/.h    快照：屏障、fork、写入、加载、清理
│   ├── me_message.c/.h     输出：订单、成交、余额变更写本地文件
│   └── me_cli.c/.h         命令行：状态、暂停市场、重载费率等
├── test/
│   └── me_bench.c          压测客户端
└── doc/
    └── matchengine_design.md
```

与 coinex 的对应：

| coinex | 新 | 说明 |
|--------|----|------|
| `me_update` | `me_funds` | coinex 里它做的是余额变更和业务去重，"update" 太泛；改名后和 `me_balance`（余额的存取）分开 |
| `me_trade` | `me_market` | coinex 的 `me_trade` 管的是市场表（加载、查找、市场锁），名字和内容不符 |
| `me_market` | `me_match` | coinex 的 `me_market` 是订单簿和撮合，改名后一看就知道 |
| `me_dump` + `me_load` + `me_persist` | `me_snapshot` | 快照的写入、加载、清理放在一起 |
| `me_history` | 并入 `me_message` | 历史记录也写本地文件 |
| `me_request` | 去掉 | 不再从 HTTP 拉配置 |
| — | `me_fee` | 新增：用户费率 |

命令号、错误码等各服务共用的定义放在 `utils/ut_define.h`，不放在 matchengine 里。


---

## 3. 配置文件

所有配置来自本地文件，用 `ut_config` 读取。资产和市场只在启动时加载。

**config.json**（主配置）

```json
{
    "log":       { "path": "/var/log/me/me", "flag": "fatal, error, info", "shift": "day", "keep": 7 },
    "svr":       { "bind": "tcp@0.0.0.0:7316", "max_pkg_size": 1048576, "thread_count": 4, "heartbeat_timeout": 3 },
    "cli":       { "bind": "tcp@127.0.0.1:7317" },
    "writer_num": 8,
    "reader_num": 4,
    "writer_queue": 4194304,
    "lock_spin_us": 20,
    "worker_spin_us": 0,
    "rpc_checksum": false,
    "assets":    "assets.json",
    "markets":   "markets.json",
    "fee":       "fee.json",
    "default_taker_fee": "0.002",
    "default_maker_fee": "0.001",
    "data_dir":  "/var/lib/me",
    "binlog_flush_interval": 0.05,
    "snapshot_interval": 3600,
    "snapshot_keep": 3,
    "update_keep_days": 7,
    "message": { "dir": "/var/lib/me/message", "shift": "hour", "keep": 3 }
}
```

**assets.json**

```json
[
    { "id": 1, "name": "BTC",  "prec": 8 },
    { "id": 2, "name": "USDT", "prec": 8 },
    { "id": 3, "name": "SHIB", "prec": 2 }
]
```

**markets.json**

```json
[
    { "id": 1, "name": "BTCUSDT",  "stock": "BTC",  "money": "USDT", "price_prec": 2, "amount_prec": 6, "min_amount": "0.0001" },
    { "id": 2, "name": "SHIBUSDT", "stock": "SHIB", "money": "USDT", "price_prec": 8, "amount_prec": 0, "min_amount": "10000" }
]
```

**fee.json**（特殊费率表，不在表里的用户用默认费率）

```json
[
    { "user_id": 10001, "taker": "0.0005", "maker": "0" },
    { "user_id": 10002, "taker": "0.001",  "maker": "0.0002" }
]
```

费率不允许为负（不做返佣）。

`lock_spin_us`：市场锁被占用时，先自旋这么久（微秒）再睡眠，默认 20，0 表示直接睡眠。见第 16 节第 1 条。

`worker_spin_us`：写线程、读线程的任务队列空了以后，先空转这么久（微秒）再睡眠（`nw_exe` 的 `spin_timeout`），默认 0。请求间隔小于这个值时线程不睡，省掉每个请求的唤醒，延迟更低，代价是这段时间一直占着一个核。适合独占机器、线程数不超过核数的部署。

`rpc_checksum`：回包是否带 crc32，默认 false。请求带了 crc32 的照样校验，没带（为 0）的不校验。撮合引擎只在交易所内网里被访问，TCP 自身的校验已经够用；crc32 在收发两端都要算，按压测程序的测量，约占客户端 CPU 的 28%（回包是几百字节的订单 JSON）。

**启动时校验**（不通过就拒绝启动，并通过 `cfg_error()` 报出具体位置）

- 资产：id 不重复、名字不重复；`0 ≤ prec ≤ 18`。
- 市场：stock、money 是已配置的资产；`amount_prec ≤ stock.prec`；`price_prec ≤ 18`；`min_amount > 0`，且其小数位数不超过 `amount_prec`。
- 费率：`0 ≤ 费率 < 1`，不允许为负；小数位数不超过 18。
- 数值范围：每个市场按配置算出下单数量和价格的上限（替代 coinex 写死的 `mpd_maximum = 1e17`），保证冻结额、成交额都放得进 int64。

---

## 4. 线程与请求流

```
IO 线程 × thread_count（rpc_svr + nw_hub）
   收包 → hijson 解析参数 → 按命令分发
   │
   ├─ 写命令 → nw_exe_add(writer[user_id % writer_num])   同一用户的写操作有序
   ├─ 读命令 → nw_exe_add(reader[轮询])
   └─ 回包：on_hub_send 收到结构化结果，在 IO 线程上编码 JSON

写线程 × writer_num（nw_exe）     市场锁 + 资产锁；生成 binlog 记录和输出事件
读线程 × reader_num（nw_exe）     读锁；锁内复制数据，锁外编码
binlog 线程 × 1（nw_exe）         刷新、归并、写文件
输出线程 × 1（nw_exe）            把事件写到本地文件
主线程                            cli、定时器（刷新标记、快照、去重表过期）
```

- 队列满时（`nw_exe_add` 返回 -1）立即回"服务忙"，不排队等待。
- 回包编码在 IO 线程上做：写线程、读线程通过 `rpc_hub_send` 交出结果（订单、余额的结构体或 ut_pack 打包的数据），`on_hub_send` 里编码成 JSON 再 `rpc_send`。市场锁内不生成 JSON。

---

## 5. 数据结构

所有数值用 `dec_t`，每个字段的精度固定：余额用资产精度，价格用 `price_prec`，数量用 `amount_prec`。

**资产**（启动后只读，不加锁）

```c
typedef struct asset_t {
    uint32_t id;
    char     name[16];
    int      prec;
} asset_t;
/* 名字 → asset_t：ut_dict；id → asset_t：ut_dict。只在请求入口处查一次 */
```

**用户资产**

```c
typedef struct balance_t {
    dec_t available;
    dec_t frozen;
    dec_t lock;
} balance_t;
```

- `dict_balance`：`ut_dict_mt`，键 user_id，值是这个用户的 `ut_dict`。
- 每个用户的 `ut_dict`：键是资产 id（`dict_hash_u32`），值是 `balance_t`。只有实际持有的资产才有记录，三个字段都为 0 时删除这条记录。
- 写余额的函数统一把结果调整到资产精度（`DEC_ROUND_DOWN`）。

**市场**

```c
typedef struct market_t {
    char        name[32];
    asset_t    *stock;
    asset_t    *money;
    int         price_prec;
    int         amount_prec;
    dec_t       min_amount;
    dec_t       max_amount;     /* 启动时算出的上限 */
    dec_t       max_price;
    uint32_t    status;         /* 正常 / 暂停 */
    dec_t       last;           /* 最新成交价 */
    skiplist_t *asks;           /* 价格升序，同价按订单号 */
    skiplist_t *bids;           /* 价格降序，同价按订单号 */
    ut_dict    *orders;         /* order_id → order_t */
    ut_dict    *user_orders;    /* user_id → 该用户在本市场的挂单（skiplist，按订单号） */
} market_t;
```

- 市场在启动后不再增删：`market_t` 里直接放一把读写锁作为市场锁，按名字查找用只读的 `ut_dict`（实现时的简化，见第 16 节）。
- `order.pending` 按市场查询，用户的挂单索引放在每个市场的 `user_orders` 里，不需要 coinex 的全局 `dict_user_info`。

**订单**

```c
typedef struct order_t {
    uint64_t  id;
    market_t *market;
    uint32_t  user_id;
    uint32_t  side;             /* 1 卖 2 买 */
    uint32_t  option;           /* 预留 */
    double    create_time;
    double    update_time;
    dec_t     price;
    dec_t     amount;
    dec_t     left;
    dec_t     frozen;           /* 卖单：基础货币；买单：定价货币 */
    dec_t     deal_stock;
    dec_t     deal_money;
    dec_t     money_fee;        /* 以定价货币付的手续费 */
    dec_t     stock_fee;        /* 以基础货币付的手续费 */
    char      source[32];
} order_t;
```

- 订单号、成交号由全局原子计数器分配；计数器的当前值随 binlog 和快照保存。
- 没有单个用户的挂单数上限、单个市场的挂单数上限：挂单受用户余额限制。
- 时间戳由写线程取（`current_timestamp()`），写进订单和 binlog；恢复时不重新计算。

---

## 6. 锁

层级与规则沿用 coinex（`coinex_exchange_server/doc/matchengine_concurrency.md` 第 1.3 节），去掉全局 `binlog_global` 锁：

| 层级 | 锁 | 持有方式 |
|------|----|---------|
| 1 | 业务去重表条目（`dict_update`） | 余额变更全程，内部再拿资产锁 |
| 1 | 市场锁（`market_t.lock`） | 写请求全程写锁；读请求读锁 |
| 2 | 用户资产锁（`dict_balance` 条目） | 短锁：每次修改余额拿一次，改完写 binlog 后立即释放 |

规则：

1. 加锁顺序：层级 1 → 层级 2。
2. 层级 2 的锁是叶子，持有时不再获取任何其他锁。
3. 一次请求只锁一个市场。
4. 同一时刻最多持有一个用户的资产锁。
5. 费率表不加锁：见第 7.4 节。

`ut_dict_mt` 本身保证不会出现"持表锁等条目锁"（查找时 pin 住条目，放开表锁后再等条目锁）。

---

## 7. 撮合与结算

### 7.1 下单（限价）

1. 入口校验（IO 线程上）：参数类型；数量、价格的小数位数不超过市场精度（超出直接拒绝，不截断）；`min_amount ≤ 数量 ≤ max_amount`；`0 < 价格 ≤ max_price`。
2. 写线程：拿市场写锁；市场暂停则拒绝。
3. 冻结（拿资产锁，改完即放）：
   - 卖单：冻结 `数量` 的基础货币；
   - 买单：冻结 `价格 × 数量`，**向上取整**（`DEC_ROUND_UP`）到定价货币精度。
   - 可用余额不足则拒绝。
4. 撮合（见 7.2），剩余部分挂单或结束。
5. 生成 binlog 记录和输出事件；释放市场锁；回包。

### 7.2 每笔成交

成交价 `p` = 挂单方价格，成交量 `a` = min(吃单方剩余, 挂单方剩余)。

- 成交额 `deal = p × a`，**向零截断**（`DEC_ROUND_DOWN`）到定价货币精度。买方付出和卖方收到的是同一个 `deal`。
- 卖方：冻结的基础货币减 `a`；可用定价货币加 `deal`。
- 买方：冻结的定价货币减 `deal`；可用基础货币加 `a`。
- 手续费见 7.3。
- 订单结束（全部成交或撤单）时，剩余的冻结额全部退回可用余额。

**安全性**：一个买单各次成交的 `deal` 之和 ≤ 下单价 × 总量 ≤ 冻结额，所以冻结一定够付；买卖双方的 `deal` 相同，资产守恒。每笔成交最多少算 1 个最小单位（对买方有利），成交额截断为 0 时不做特殊处理。

### 7.3 手续费

费率在**成交时**按用户取：吃单方用自己的吃单费率，挂单方用自己的挂单费率（第 7.4 节）。

| 方向 | 手续费 |
|------|--------|
| 卖方 | `deal × 费率`，从收到的定价货币中扣 |
| 买方 | 若**可用**定价货币 ≥ `deal × 费率`，从可用定价货币中扣；否则改为 `a × 费率`，从收到的基础货币中扣 |

手续费一律**向零截断**到所扣资产的精度（同 coinex）。扣下的手续费计入系统用户（user_id = 0，同 coinex）的可用余额。费率不允许为负，所以不存在返佣的支付。

### 7.4 费率表

- 特殊费率表是一个不可变的 `ut_dict`（user_id → {taker, maker}），通过一个原子指针发布。
- 写线程读取时只做一次原子读，不加锁。
- cli 重新加载：读文件、校验、建新表，原子替换指针；旧表延迟一段时间（如 10 秒）后释放，确保没有线程还在用它。
- binlog 记录的是状态变化（余额、订单的绝对值），不需要记录费率变更。

### 7.5 撤单

拿市场写锁 → 从订单簿和索引中移除 → 退回剩余冻结额（拿资产锁）→ binlog、输出事件 → 回包。

---

## 8. rpc 命令

请求体是 JSON 数组（参数按位置），回包是 `{"error": null | {"code", "message"}, "result": ..., "id": ...}`，与 coinex 相同。命令号沿用 coinex。

| 命令 | 号 | 读/写 | 参数 | 结果 |
|------|----|------|------|------|
| `asset.list` | 101 | 读 | — | 资产列表 `[{id, name, prec}]` |
| `asset.query` | 103 | 读 | `user_id, [asset_id ...]` | `{名字: {id, available, frozen, lock}}`，不传资产时返回全部 |
| `asset.update` | 104 | 写 | `user_id, asset_id, business, business_id, change, detail` | `"success"`；重复的业务 id 返回错误码；`change` 为负（提现）而可用余额不足时直接拒绝（同 coinex） |
| `asset.lock` | 106 | 写 | `user_id, asset_id, business, business_id, amount` | 同上 |
| `asset.unlock` | 107 | 写 | `user_id, asset_id, business, business_id, amount` | 同上 |
| `order.put_limit` | 201 | 写 | `user_id, market_id, side, amount, price, source, option` | 订单详情（含 `market_id` 和 `market`） |
| `order.cancel` | 203 | 写 | `user_id, market_id, order_id` | 订单详情 |
| `order.depth` | 205 | 读 | `market_id, limit` | `{asks: [[price, amount] ...], bids: [...]}` |
| `order.pending` | 206 | 读 | `user_id, market_id, offset, limit` | 用户挂单列表 |
| `order.pending_detail` | 207 | 读 | `market_id, order_id` | 订单详情 |
| `market.list` | 301 | 读 | — | 市场列表和配置，含市场和两个资产的 id 与名字 |
| `market.status` | 303 | 读 | `market_id` | id、名字、状态、最新价、买一卖一 |

资产和市场在请求里一律用 id（配置文件指定，大于 0，不重复）；名字保留在配置、回包、输出流水和日志里，供人看和数据库查询。binlog 和快照里引用市场也用 id：改市场名字不影响重启恢复。

错误码沿用 coinex：1 参数错误、2 内部错误、3 服务不可用（含队列满）、10 余额不足、11 数量太小、市场暂停等。命令号和错误码定义在 `utils/ut_define.h`。

---

## 9. binlog

### 9.1 记录内容（状态变化，绝对值）

| 类型 | 内容 |
|------|------|
| 余额 | user_id、asset_id、available、frozen、lock |
| 订单创建 / 更新 | 订单的全部字段 |
| 订单删除 | order_id、market |
| 市场 | market、status、last |
| 去重表新增 | user_id、asset_id、business、business_id、时间 |
| 全局数据 | 订单号、成交号计数器 |

每条记录带全局序号（原子递增，在持有对应资产锁或市场锁时分配）。用 `ut_pack` 序列化，`dec_t` 用 `pack_dec`（1 字节精度 + 8 字节系数）。

### 9.2 写入（不停顿）

1. 每个写线程有自己的 binlog 缓冲；一次请求的所有记录（包括挂单方的结算）都写在执行它的线程的缓冲里。
2. binlog 线程每 `binlog_flush_interval` 秒向每个写线程投递一个"刷新标记"任务；写线程处理到它时正处在请求边界，交出缓冲，并带上水位线（当时全局序号计数器的值）。
3. 收齐一轮后，`C = min(各线程的水位线)`；把各批次按序号归并，**序号 ≤ C 的部分**写入文件，其余留到下一轮。
4. 文件内容因此是全局序号的一个连续、无空洞的前缀；每条记录带长度和校验和，恢复时丢弃末尾写了一半的记录。
5. 回包不等落盘（同 coinex）。

### 9.3 文件

- 单一有序文件，按大小或时间切分：`data_dir/binlog/<起始序号>.bin`。
- 序号是单调递增的 64 位数，不归零。

---

## 10. 快照与恢复

### 10.1 快照

1. 主线程向所有写线程、读线程各投递一个"快照"任务，所有线程在屏障上会合（都处在请求边界、不持有任何锁）。
2. 记录当前全局序号 S，切换 binlog 文件，`fork()`。
3. 父进程放开屏障，继续处理请求。
4. 子进程把余额、订单、市场状态、去重表、全局计数器写成 `data_dir/snapshot/<S>.snap`（`ut_pack`），写完再改名，避免留下写了一半的文件。
5. 保留最近 `snapshot_keep` 个快照；早于最旧快照的 binlog 可以删除。

### 10.2 恢复

1. 找到最新的完整快照，加载，得到 S。
2. 从序号 S + 1 起顺序重放 binlog，直到文件末尾。
3. 校验：每个用户的冻结额与其挂单对得上；资产守恒（可选，作为启动自检）。
4. 启动 rpc 服务。

---

## 11. 输出（代替 Kafka 和历史库）

- 写线程生成事件结构体，交给输出线程（`nw_exe`），由它用 hijson 编码并写文件。
- 三类文件，每行一条 JSON，用 `ut_log`（dlog）的切分和保留功能，**按小时切分，保留 3 天**：
  - `orders`：**只记录有成交的订单**，在它结束时记一次：完全成交，或部分成交后被撤销。没有任何成交就撤销的订单不记录（同 coinex 的历史库：`append_order_history` 只在 `amount > left` 时调用）。
  - `deals`：每笔成交（含双方订单号、价格、数量、成交额、双方手续费和费率）。
  - `balances`：**余额流水，只在用户某个资产的总额（可用 + 冻结 + 锁定）变化时记录**：充值、提现、成交的收付、手续费。冻结、解冻、锁定、解锁只是在三个字段之间移动，总额不变，不记录。
- 事件带 binlog 序号，下游可按序号去重。
- 这里说的"不记录"只针对输出文件。binlog 和快照照常保存所有挂单和余额，恢复不受影响。

---

## 12. cli 命令

| 命令 | 作用 |
|------|------|
| `status` | 各线程队列长度、市场数、挂单数、用户数、市场锁的等待和睡眠次数 |
| `market suspend <id 或名字>` / `market resume <id 或名字>` | 暂停、恢复交易（写 binlog） |
| `fee reload` | 重新加载 fee.json |
| `fee show <user_id>` | 查看用户当前费率 |
| `snapshot` | 立即做一次快照 |
| `log level <flags>` | 调整日志级别 |

---

## 13. 实现顺序

1. **utils**：`ut_define.h`；移植 `ut_skiplist`（及 `ut_list`）。
2. **骨架**：`me_config`、`me_asset`、`me_fee`、`me_main`，能读取全部配置并校验。
3. **资产**：`me_balance`、`me_funds`，单元测试（并发下的守恒）。
4. **市场**：`me_market`、`me_match`，单元测试（下单、撮合、撤单、手续费、冻结退回）。
5. **服务**：`me_server`、`me_writer`、`me_reader`，可以通过 rpc 下单和查询。
6. **输出**：`me_message`。
7. **持久化**：`me_binlog`、`me_snapshot`，故障注入测试（随机 kill 后恢复，校验守恒）。
8. **cli**：`me_cli`。
9. **压测**：`test/me_bench.c`，测吞吐和延迟。

每一步都带测试，在 ASan / TSan 下运行。

---

## 14. 已确定的取舍

| 问题 | 结论 |
|------|------|
| 挂单费率能否为负（返佣） | 不能 |
| 系统用户的 user_id | 0（同 coinex） |
| 用户挂单数、市场挂单数上限 | 不设，受余额限制 |
| 提现时可用余额不足 | 直接拒绝（同 coinex） |
| 输出文件 | 按小时切分，保留 3 天 |
| 余额流水 | 只在资产总额变化时记录 |
| 订单历史 | 只记录有成交的订单，在结束时记录 |
| 命令号、错误码 | 放在 `utils/ut_define.h` |
| 模块命名 | `me_funds`、`me_market`（市场表）、`me_match`（订单簿） |
| 锁定、解锁是否记余额流水 | 不记（总额不变） |

---

## 16. 实现说明

实现时与上文不同或补充的地方：

1. **市场锁**：市场只在启动时加载，`market_t` 里直接放锁，没有用 `ut_dict_mt`。锁是 `utils/ut_rwlock`，不是 `pthread_rwlock_t`：
   - 市场锁每次只持有几微秒。`pthread_rwlock` 抢不到就进内核睡眠，一次睡眠加唤醒的代价远大于等待本身，多个写线程碰到同一个市场时吞吐反而下降。
   - `ut_rwlock` 抢不到时先自旋（只读检查锁状态，空闲了才 CAS），超过 `lock_spin_us` 才用 futex 睡眠；写优先：有写者在等时新的读者也等，解锁时先唤醒睡眠的写者。读者在写者持续到来时可能饿死，市场锁读请求少，可以接受。
   - 状态字只通过 CAS 改变；睡眠方先登记再复查锁状态，解锁方先放锁再看登记数，都用顺序一致的原子操作，不会丢失唤醒。
2. **回包**：
   - 写线程的回包（订单、成功、错误）通过 `rpc_hub_send` 把值交给连接所在的 IO 线程，由 IO 线程生成 JSON 和 rpc 包（含校验和）。写线程上不生成 JSON。
   - 读线程在释放市场锁、资产锁之后，自己生成 JSON 并用 `rpc_svr_send` 发出（读线程可以多开，不是瓶颈）。
   - `asset.list`、`market.list` 是不变的数据，在 IO 线程直接回答。
3. **binlog**：
   - 同一次持有用户资产锁期间，同一资产的多次变化只在释放锁时记一条（最终值），每笔订单的记录数从约 9.4 条降到 7 条。
   - 记录的 crc32 由 binlog 线程在写文件前计算，不在写线程的锁内计算。
   - binlog 线程按序号做多路归并（各批次本身有序），不排序。
   - 订单号、成交号计数器只在变化时记录，空闲时 binlog 不增长。
4. **输出**：成交引起的余额流水，detail（市场、订单号、成交号）由输出线程生成文本，不在市场锁内 `snprintf`。
5. **停止**：`SIGTERM` → 拒绝新请求 → 写线程处理完队列 → 最后一轮 binlog（`final`，水位线取全部）→ 输出线程写完 → 关闭连接。
6. **测试**：`test/me_test.py`（功能、重启恢复、kill -9 恢复、资产守恒），在 ASan/UBSan、TSan 下都通过；`test/me_bench.c` 压测。

**压测结果**（4 核虚拟机，压测客户端和引擎共用这 4 个核；单个市场 BTCUSDT；1 万用户；价格在中间价附近，约一半订单成交；2 个 IO 线程）：

| 写线程数 | 吞吐 | 延迟 p50 / p99 |
|---------|------|---------------|
| 1 | 约 12.2 万笔/秒 | 6.2 ms / 13.4 ms |
| 2 | 约 9.4 万笔/秒 | 6.5 ms / 27.5 ms |

- 单个市场时，多个写线程争抢同一把市场锁，反而更慢；多写线程的收益要靠多个市场。
- 延迟主要是压测客户端的窗口（每个连接 200 个请求在途）造成的排队，不是单笔处理时间。
- 此时输出线程（订单、成交、余额流水的 JSON）是单个线程里最忙的，约 1 个核；没有丢弃事件。

**市场锁换成 `ut_rwlock` 之后**（同一台机器；1% 订单成交；撤单让每个市场每个方向的挂单数保持稳定；4 个连接、每个 500 个请求在途；2 个 IO 线程）：

| 场景 | 写线程 | pthread_rwlock | ut_rwlock |
|------|-------|----------------|-----------|
| 1 个市场，每方向 1 万单 | 1 | 21–26 万请求/秒 | 22–24 万 |
| | 2 | 15 万 | 20 万 |
| 4 个市场均匀，每方向 1 万单 | 1 | 20 万 | 19 万 |
| | 2 | 15 万 | 24 万 |
| 100 个市场，BTC 占 20%（每方向 1 万单），其余均分（每方向 1000 单） | 1 | 14 万 | 14 万 |
| | 2 | 19 万 | 26 万 |

- 请求是下单和撤单各一半。
- 1 个写线程时两者持平（机器波动约 ±10%）；2 个写线程时 `ut_rwlock` 高 30–50%，p99 也更低。
- 4 核要同时跑压测客户端、IO 线程和写线程，更多写线程的扩展性在这台机器上测不出来。

**写线程、读线程空转（`worker_spin_us`）**（同上的 100 个市场场景，2 个写线程；延迟是单个请求的往返时间）：

| 负载 | worker_spin_us | 吞吐 | p50 | p99 |
|------|----------------|------|-----|-----|
| 1 个连接，1 个请求在途 | 0 | 1.1 万/秒 | 82 µs | 170 µs |
| | 500 | 2.7 万/秒 | 34 µs | 82 µs |
| 4 个连接，各 1 个请求在途 | 0 | 4.0 万/秒 | 91 µs | 221 µs |
| | 500 | 6.5 万/秒 | 54 µs | 159 µs |
| 4 个连接，各 500 个在途（满载） | 0 | 21.4 万/秒 | — | — |
| | 500 | 21.9 万/秒 | — | — |

- 低负载时延迟降低 40–60%：省掉的是"IO 线程唤醒写线程"这一次 eventfd 写入、epoll 返回和调度。
- 满载时写线程本来就不睡，空转不起作用，吞吐不变。
- 这是虚拟机，客户机里没有 C-state；物理机上睡眠还要加上核从节能状态唤醒的时间，空转的收益可能更大（推断）。

