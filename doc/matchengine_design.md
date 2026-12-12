# matchengine 设计方案（草案）

撮合引擎 demo 的设计。进程模型和模块划分参考 coinex_exchange_server 的 matchengine，在其基础上简化，并采纳 `coinex_exchange_server/doc/matchengine_concurrency.md` 中讨论过的改进。

状态：**待确认**。确认后按第 13 节的顺序实现。

---

## 1. 范围

**要做的**

- 多 IO 线程、多写线程、多读线程，共享内存加锁（同 coinex）。
- 现货限价单：下单、撤单、查询；自成交允许，不做防护。
- 用户资产：可用、冻结、锁定三个字段；充值、提现（按业务 id 去重）、锁定、解锁。
- 费率跟随用户：默认费率在主配置，特殊费率在独立文件，可通过 cli 重新加载。
- 持久化：状态变化 binlog + 本地文件快照，重启后恢复。
- 输出：订单、成交、余额变更写本地文件（每行一条 JSON），代替 Kafka 和历史库。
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
│   ├── ut_skiplist.c/.h    从 coinex 移植，订单簿用
│   └── ut_list.c/.h        从 coinex 移植（如需要）
├── matchengine/
│   ├── makefile
│   ├── config.json         主配置
│   ├── assets.json         资产
│   ├── markets.json        市场
│   ├── fee.json            特殊费率表
│   ├── me_main.c           入口：加载配置、初始化顺序、退出
│   ├── me_config.c/.h      主配置（settings）
│   ├── me_define.h         公共常量：错误码、命令号、上限
│   ├── me_asset.c/.h       资产表：id、名字、精度
│   ├── me_fee.c/.h         费率：默认费率、特殊费率表、重新加载
│   ├── me_balance.c/.h     用户资产：按用户加锁、三个字段
│   ├── me_update.c/.h      余额变更、锁定、解锁、业务 id 去重
│   ├── me_market.c/.h      市场：订单簿、下单、撤单、撮合、结算、查询
│   ├── me_trade.c/.h       市场表：加载、按名字查找、市场锁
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

与 coinex 的对应：`me_dump` + `me_load` + `me_persist` 合并为 `me_snapshot`；`me_history` 并入 `me_message`；`me_request`（从 HTTP 拉配置）去掉；新增 `me_fee`、`me_define`。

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
    { "name": "BTCUSDT",  "stock": "BTC",  "money": "USDT", "price_prec": 2, "amount_prec": 6, "min_amount": "0.0001" },
    { "name": "SHIBUSDT", "stock": "SHIB", "money": "USDT", "price_prec": 8, "amount_prec": 0, "min_amount": "10000" }
]
```

**fee.json**（特殊费率表，不在表里的用户用默认费率）

```json
[
    { "user_id": 10001, "taker": "0.0005", "maker": "0" },
    { "user_id": 10002, "taker": "0.001",  "maker": "-0.0001" }
]
```

是否允许负的挂单费率（返佣）：**待定**，见第 14 节。

**启动时校验**（不通过就拒绝启动，并通过 `cfg_error()` 报出具体位置）

- 资产：id 不重复、名字不重复；`0 ≤ prec ≤ 18`。
- 市场：stock、money 是已配置的资产；`amount_prec ≤ stock.prec`；`price_prec ≤ 18`；`min_amount > 0`，且其小数位数不超过 `amount_prec`。
- 费率：`0 ≤ 费率 < 1`；费率的小数位数作为 `fee_prec`，不超过 18。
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
- 回包编码在 IO 线程上做：写线程、读线程通过 `rpc_hub_send` 交出结果（订单、余额的结构体或 packf 打包的数据），`on_hub_send` 里编码成 JSON 再 `rpc_send`。市场锁内不生成 JSON。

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

- `dict_market`：`ut_dict_mt`，键是市场名。条目锁就是市场锁。
- 全局 `dict_user_info`：`ut_dict_mt`，键 user_id，值是用户在各市场的挂单数等信息，供"查询用户全部挂单"使用（同 coinex）。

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
- 时间戳由写线程取（`current_timestamp()`），写进订单和 binlog；恢复时不重新计算。

---

## 6. 锁

层级与规则沿用 coinex（`coinex_exchange_server/doc/matchengine_concurrency.md` 第 1.3 节），去掉全局 `binlog_global` 锁：

| 层级 | 锁 | 持有方式 |
|------|----|---------|
| 1 | 业务去重表条目（`dict_update`） | 余额变更全程，内部再拿资产锁 |
| 1 | 市场锁（`dict_market` 条目） | 写请求全程写锁；读请求读锁 |
| 2 | 用户资产锁（`dict_balance` 条目） | 短锁：每次修改余额拿一次，改完写 binlog 后立即释放 |
| 2 | 用户挂单索引锁（`dict_user_info` 条目） | 市场锁内短暂持有 |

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

手续费一律**向零截断**到所扣资产的精度（同 coinex）。扣下的手续费计入系统用户（user_id = 0）的可用余额。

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
| `asset.list` | 101 | 读 | — | 资产列表 `[{name, prec}]` |
| `asset.query` | 103 | 读 | `user_id, [asset ...]` | `{asset: {available, frozen, lock}}`，不传资产时返回全部 |
| `asset.update` | 104 | 写 | `user_id, asset, business, business_id, change, detail` | `"success"`；重复的业务 id 返回错误码 |
| `asset.lock` | 106 | 写 | `user_id, asset, business, business_id, amount` | 同上 |
| `asset.unlock` | 107 | 写 | `user_id, asset, business, business_id, amount` | 同上 |
| `order.put_limit` | 201 | 写 | `user_id, market, side, amount, price, source, option` | 订单详情 |
| `order.cancel` | 203 | 写 | `user_id, market, order_id` | 订单详情 |
| `order.depth` | 205 | 读 | `market, limit` | `{asks: [[price, amount] ...], bids: [...]}` |
| `order.pending` | 206 | 读 | `user_id, market, offset, limit` | 用户挂单列表 |
| `order.pending_detail` | 207 | 读 | `market, order_id` | 订单详情 |
| `market.list` | 301 | 读 | — | 市场列表和配置 |
| `market.status` | 303 | 读 | `market` | 状态、最新价、买一卖一 |

错误码沿用 coinex：1 参数错误、2 内部错误、3 服务不可用（含队列满）、10 余额不足、11 数量太小、市场暂停等。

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

每条记录带全局序号（原子递增，在持有对应资产锁或市场锁时分配）。用 `ut_packf` 序列化，`dec_t` 直接写两个 int64。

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
4. 子进程把余额、订单、市场状态、去重表、全局计数器写成 `data_dir/snapshot/<S>.snap`（`ut_packf`），写完再改名，避免留下写了一半的文件。
5. 保留最近 `snapshot_keep` 个快照；早于最旧快照的 binlog 可以删除。

### 10.2 恢复

1. 找到最新的完整快照，加载，得到 S。
2. 从序号 S + 1 起顺序重放 binlog，直到文件末尾。
3. 校验：每个用户的冻结额与其挂单对得上；资产守恒（可选，作为启动自检）。
4. 启动 rpc 服务。

---

## 11. 输出（代替 Kafka 和历史库）

- 写线程生成事件结构体，交给输出线程（`nw_exe`），由它用 hijson 编码并写文件。
- 三类文件，每行一条 JSON，用 `ut_log`（dlog）的切分和保留功能：
  - `orders`：订单创建、更新、完成；
  - `deals`：成交（含双方订单号、价格、数量、成交额、双方手续费和费率）；
  - `balances`：余额变更流水（业务类型、变化量、变更后余额）。
- 事件带 binlog 序号，下游可按序号去重。

---

## 12. cli 命令

| 命令 | 作用 |
|------|------|
| `status` | 各线程队列长度、市场数、挂单数、用户数 |
| `market pause <name>` / `market resume <name>` | 暂停、恢复交易（写 binlog） |
| `fee reload` | 重新加载 fee.json |
| `fee show <user_id>` | 查看用户当前费率 |
| `snapshot` | 立即做一次快照 |
| `log level <flags>` | 调整日志级别 |

---

## 13. 实现顺序

1. **utils**：移植 `ut_skiplist`（及 `ut_list`）。
2. **骨架**：`me_config`、`me_asset`、`me_fee`、`me_main`，能读取全部配置并校验。
3. **资产**：`me_balance`、`me_update`，单元测试（并发下的守恒）。
4. **市场**：`me_trade`、`me_market`，单元测试（下单、撮合、撤单、手续费、冻结退回）。
5. **服务**：`me_server`、`me_writer`、`me_reader`，可以通过 rpc 下单和查询。
6. **输出**：`me_message`。
7. **持久化**：`me_binlog`、`me_snapshot`，故障注入测试（随机 kill 后恢复，校验守恒）。
8. **cli**：`me_cli`。
9. **压测**：`test/me_bench.c`，测吞吐和延迟。

每一步都带测试，在 ASan / TSan 下运行。

---

## 14. 待确认

1. 挂单费率是否允许为负（返佣）？允许的话，返佣从系统用户支付，向零截断。
2. 系统用户的 user_id 是否用 0（同 coinex）？
3. 用户订单数量上限、每个市场挂单数上限，是否需要（防止单个用户占满内存）？
4. `asset.update` 的 `change` 为负（提现）时，可用余额不足直接拒绝（同 coinex），对吗？
5. 输出文件按小时切分、保留 3 天，可以吗？
