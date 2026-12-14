# matchengine

现货撮合引擎 demo：限价单和市价单、用户资产（可用、冻结）、按用户的费率，状态变化 binlog 加本地快照持久化。设计见 [`doc/matchengine_design.md`](../doc/matchengine_design.md)。

## 编译

依赖 libev、zlib 和 jemalloc（`apt-get install libev-dev zlib1g-dev libjemalloc-dev`）。普通构建链接 jemalloc，`SAN=1`、`TSAN=1` 构建用 sanitizer 自己的 malloc。

```
make            # 先编译 ../asnw 和 ../utils，再编译 matchengine
make SAN=1      # AddressSanitizer + UBSan
make TSAN=1     # ThreadSanitizer
```

切换编译方式前先 `make clean`，并清理 `../asnw`、`../utils`。

## 运行

```
./matchengine config.json
```

由 systemd 管理：崩溃重启用 `Restart=`，core 和文件数限制用 `LimitCORE=` / `LimitNOFILE=`。`SIGTERM` 按顺序停止：不再接收请求，处理完队列里的请求，写完最后一轮 binlog，然后退出。

| 文件 | 内容 |
|------|------|
| `config.json` | 日志、rpc 服务、cli、深度通知服务（`depth_notify`）和深度周期（`depth_interval_ms`）、线程数、默认费率（`default_taker_fee`、`default_maker_fee`）、市价单的价格保护（`market_order_protect`）、数据目录、binlog 和快照参数 |
| `assets.json` | 资产：`id`、`name`、`prec`（0 到 18） |
| `markets.json` | 市场：`id`、`name`、`stock`、`money`、`price_prec`、`amount_prec`（不超过 stock 的精度）、`min_amount`（不超过 `amount_prec` 位小数）；可选的 `dedicated`：为 true 时这个市场独占一个写线程，否则和其他市场共用 `writer_num` 个写线程；可选的 `market_order_protect`：这个市场的市价单价格保护，默认取 `config.json` 的值 |
| `fee.json` | 特殊费率：`user_id`、`taker`、`maker`；不在表里的用户用默认费率 |

费率都在 [0, 1) 之间，最多 8 位小数。带小数的值写成字符串（`"0.001"`），不写成 JSON 数字，避免中途变成浮点数；整数可以直接写。

`data_dir` 下：`binlog/`（状态变化）、`snapshot/`（快照）、`message/`（输出流水：`orders`、`trades`、`balances` 三类文件，每行一条 JSON，按小时切分，保留 `message_keep_days` 天，字段见下文）。

## rpc

ut_rpc 协议，请求体是参数的 JSON 数组，回包是 `{"error": null | {"code", "message"}, "result": ..., "id": ...}`。命令号和错误码见 [`utils/ut_define.h`](../utils/ut_define.h)。

| 命令 | 号 | 参数 |
|------|----|------|
| `asset.list` | 101 | — |
| `asset.query` | 103 | `user_id[, asset_id ...]` |
| `asset.update` | 104 | `user_id, asset_id, business, business_id, change[, detail]` |
| `order.put_limit` | 201 | `user_id, market_id, side (1 卖 2 买), amount, price[, source[, option]]` |
| `order.put_market` | 202 | `user_id, market_id, side (1 卖 2 买), amount[, source[, option]]`；卖单的 `amount` 是要卖的 stock，买单的是要花的 money |
| `order.cancel` | 203 | `user_id, market_id, order_id` |
| `order.depth` | 205 | `market_id, limit (1 到 1000)[, interval[, version]]` |
| `order.pending` | 206 | `user_id, market_id, offset, limit (1 到 100)`；`market_id` 为 0 时是所有市场的挂单 |
| `order.pending_detail` | 207 | `market_id, order_id` |
| `market.list` | 301 | — |
| `market.status` | 303 | `market_id` |

- 请求里资产和市场一律用 id（整数），id 在 `assets.json`、`markets.json` 里配置，`asset.list`、`market.list` 可以查到。
- 回包和输出流水里 id 和名字都有：订单是 `market_id` 和 `market`，余额流水是 `asset_id` 和 `asset`，成交还有手续费资产的 id 和名字，方便日志和数据库查询展示。输出流水的字段名是缩写（见下文），回包是全名。
- `order.depth` 读的是深度快照，每个市场每 `depth_interval_ms` 毫秒（默认 200）更新一次，订单簿变了才更新；`interval` 是合并的价格步长，比如 `"10"`；带上次回包里的 `version`，订单簿没变时只回 `{"version", "time", "unchanged": true}`。
- 数量、价格、金额一律写成字符串（`"0.001"`），按对应的精度读：精度之外有非 0 小数的请求会被拒绝，不做截断；精度之外只有 0 可以（价格精度 2 位时，`"100.00000"` 等于 `"100.00"`）。
- `asset.update` 的 `change` 有正负，不能为 0；`business` 加 `business_id` 相同的请求只执行一次（保留 `update_keep_days` 天），重复的回 `repeat update`；`detail` 可选，任意 JSON，原样写进余额流水。
- 下单的 `user_id` 不能是 0，0 是收手续费的系统用户。
- 市价单按对手方的价格逐档成交，吃完对手方或者花完钱为止，不挂进订单簿，剩余的冻结额退回；对手方为空时回错误码 16。价格保护：最多吃到离对手方最优价 `market_order_protect`（默认 5%，市场可以单独设置）的价格，买单向上、卖单向下，超过就停止，剩余退回，不报错；订单的 `price` 就是这个保护价。
- binlog 落后超过 `binlog_max_lag` 条、或者输出队列用到 `message_queue` 的 80% 时，写请求直接回"服务忙"（错误码 8），稍后重试即可；查询不受影响。
- 写请求（下单、撤单、`asset.update`）的回包，在 binlog 写下这个请求之后才发出：收到成功回包的，进程崩溃后一定还在（`binlog_fsync` 打开时断电也在）。binlog 每 `binlog_flush_interval_ms` 毫秒（默认 1）刷新一次，回包平均多等半个周期。没有收到回包的请求结果不确定：`asset.update` 可以用同一个 `business_id` 重试，下单重试可能重复下单。查询不等 binlog，可能看到还没写下的状态。
- 顺序：同一个市场的下单、撤单按到达顺序执行。不同市场的订单、充值和下单可能由不同的写线程处理，不保证顺序；后一个请求依赖前一个的结果时（比如先卖 A、再用得到的钱买 B，或者先充值、再下单），要等前一个的回包再发。

## 深度通知

深度通知端口（`depth_notify`，默认 7318）用同样的 rpc 协议。连上后不用发请求，只发心跳；发来别的请求，连接会被断开。

- 某个市场的深度快照更新后，撮合引擎发一个推送包：命令 208，类型 push（2），body 是 `[[market_id, version, time], ...]`，一个包可以有多个市场。订单簿没变的市场不通知。
- 收到通知后按需调用 `order.depth`。回包的 `version` 等于通知里的版本，就是通知说的那一份；更大说明已经有了下一份，等下一条通知。
- 连接跟不上（待发数据超过 `buf_limit`）会被断开。连上和重连后，先查一遍所有关心的市场，再按通知更新。

## 回包和输出的字段

一笔**成交**（trade）是一个 taker 和一个 maker 之间的一次撮合，同时涉及买卖双方；订单的 **filled** 是从这张订单的角度看，它已经成交的部分。数值字段都是字符串，按资产或市场的精度写出全部小数位。

输出文件量大，字段名用缩写，三类文件里同一个缩写意思相同：`i` 自己的 id，`t` 时间，`u` 用户，`m` / `mi` 市场名 / id，`p` 价格，`q` 数量。下面的表里两种名字都列出。

**订单**：`order.put_limit`、`order.put_market`、`order.cancel` 的回包，`order.pending` 的 `records`，`order.pending_detail` 的回包（订单不存在时为 `null`），以及输出文件 `orders`。

| 回包 | `orders` 文件 | 含义 |
|------|------|------|
| `id` | `i` | 订单号 |
| `market_id`、`market` | `mi`、`m` | 市场 |
| `user` | `u` | 用户 |
| `type` | `tp` | 1 限价单，2 市价单 |
| `side` | `s` | 1 卖，2 买 |
| `ctime`、`mtime` | `ct`、`mt` | 创建时间、最后更新时间（Unix 秒，带小数） |
| `price`、`amount` | `p`、`q` | 下单价格、下单数量；市价单的价格是保护价（最差吃到的价格），市价买单的数量是要花的 money |
| `left` | `l` | 还没成交的数量；市价买单是还没花的 money |
| `frozen` | 无 | 还冻结着的资产：卖单是 stock，买单是 money。`orders` 文件里没有：订单结束时冻结已全部退回 |
| `filled_stock`、`filled_money` | `fs`、`fm` | 累计成交的数量（stock）和成交额（money） |
| `money_fee`、`stock_fee` | `mf`、`sf` | 累计付的手续费，按付费资产分开：卖方总是付 money；买方可用 money 够时付 money，不够时从收到的 stock 里扣 |
| `source` | `src` | 下单时带的来源 |

`orders` 文件只记录有过成交的订单，在它结束时（全部成交，或部分成交后撤单）记一次。

**成交**：输出文件 `trades`，每笔成交一行。

| 字段 | 全名 | 含义 |
|------|------|------|
| `i` | id | 成交号 |
| `t` | time | 成交时间 |
| `mi`、`m` | market_id、market | 市场 |
| `ts` | taker_side | taker 的方向：1 卖，2 买 |
| `p` | price | 成交价，即 maker 的价格 |
| `q` | amount | 成交数量（stock） |
| `mn` | money | 成交额，价格 × 数量向下截断到 money 的精度；买方付出和卖方收到的都是这个数 |
| `ao`、`au` | ask order、ask user | 卖方的订单号和用户 |
| `af`、`afi`、`afa` | ask fee、ask fee asset id、ask fee asset | 卖方这笔成交的手续费，和付费资产 |
| `bo`、`bu`、`bf`、`bfi`、`bfa` | bid … | 买方的，同上 |

**余额流水**：输出文件 `balances`，只在用户某个资产的总额（可用 + 冻结）变化时记录：充值、提现、成交的收付、手续费。冻结和解冻不改变总额，不记录。

| 字段 | 全名 | 含义 |
|------|------|------|
| `t`、`u` | time、user | 时间、用户 |
| `ai`、`a` | asset_id、asset | 资产 |
| `b` | business | 业务：`asset.update` 带来的业务名（如 `deposit`），或成交产生的 `trade`、`fee` |
| `c` | change | 变化量，有正负 |
| `bl` | balance | 变化后的可用余额 |
| `d` | detail | `asset.update` 时是请求里的 `detail`，原样写出，没有时不写；成交时是 `{"mi": 市场 id, "m": 市场名, "o": 订单号, "tr": 成交号}` |

系统用户（0）的余额变化都不写流水：每笔成交的手续费都进它的账户，写下来流水量会和成交一样多，也没有下游需要；对它的 `asset.update` 同样不写。

**其他查询的回包**

| 命令 | 回包 |
|------|------|
| `asset.list` | `[{"name", "id", "prec"}, ...]` |
| `market.list` | `[{"id", "name", "stock_id", "stock", "money_id", "money", "stock_prec", "money_prec", "price_prec", "amount_prec", "min_amount"}, ...]` |
| `asset.query` | `{"资产名": {"id", "available", "frozen"}, ...}`；带了资产 id 的都列出，没有余额的为 0；不带时列出用户有余额的资产 |
| `asset.update` | `"success"` |
| `order.depth` | `{"version", "time", "asks": [[价格, 数量], ...], "bids": [...]}`；带的 `version` 没变时是 `{"version", "time", "unchanged": true}` |
| `order.pending` | `{"offset", "limit", "total", "records": [订单, ...]}`，新订单在前；所有市场时按订单号跨市场排，`total` 是各市场之和 |
| `market.status` | `{"id", "name", "status": "normal" 或 "suspended", "last", "ask", "bid", "orders"}`；`last` 是最新成交价，没有成交时为 0；`ask`、`bid` 是买一卖一价，没有挂单时为 `null`；`orders` 是挂单数 |

## cli

`telnet 127.0.0.1 7317` 或 `nc`：

| 命令 | 作用 |
|------|------|
| `status` | 用户数、挂单数、binlog 序号、队列长度、深度快照数和通知连接数、binlog 落后的记录数、输出队列的用量、因此拒绝的写请求数、丢弃的输出事件 |
| `market` / `market suspend <id 或名字>` / `market resume <id 或名字>` | 查看、暂停、恢复市场 |
| `fee reload` / `fee show <user_id>` | 重新加载 fee.json、查看用户的费率 |
| `snapshot` | 立即做一次快照 |
| `log <levels>` | 调整日志级别 |

## 测试

```
cd ../test
python3 me_test.py ../matchengine/matchengine         # 功能测试：结算、手续费、重启恢复、kill -9 恢复
make                                                  # 编译压测程序 me_bench（基于 asnw）
python3 me_crash_test.py ../matchengine/matchengine ./me_bench   # 崩溃测试：压测中 kill -9、截断 binlog，检查守恒、冻结，以及收到回包的下单和撤单都还在
./me_bench -p 7316 -c 16 -w 100 -s 20 -x 1 -m 10 -d 5000   # 压测：闭环，测吞吐上限
./me_bench -p 7316 -c 1024 -w 8 -r 400000 -s 15 -x 1 -m 10 -d 5000   # 压测：固定速率，测这个负载下的延迟
./me_bench --help                                     # 全部参数
```

压测程序的常用参数：

| 参数 | 含义 | 默认 |
|------|------|------|
| `-h` / `--host`、`-p` / `--port` | 服务器地址和 rpc 端口 | 127.0.0.1、7316 |
| `-c` / `--connections`、`-t` / `--threads` | 连接数，连接分布到几个线程 | 4，连接数和 4 取小 |
| `-s` / `--seconds`、`-W` / `--warmup` | 统计的秒数，开始统计前的预热秒数 | 10，有 `-d` 时预热 2 秒 |
| `-w` / `--window` | 每个连接同时在途的请求数；有 `-r` 时是上限 | 100 |
| `-r` / `--rate` | 固定速率，所有连接合计每秒发出的请求数；0 表示闭环 | 0 |
| `-u` / `--users` | 用户数，压测前先给每个用户充值 | 10000 |
| `-x` / `--cross` | 吃单比例（百分比）；-1 表示价格在中间价附近随机，约一半成交 | -1 |
| `-m` / `--markets` | 市场数；第 5 个起是前 4 个的编号副本（BTCUSDT4、ETHUSDT5 ……），服务端要配置同名市场 | 1 |
| `-d` / `--depth`、`-D` / `--depth-other` | 每个市场每个方向维持的挂单数（靠撤单维持），后者用于第一个市场以外的市场 | 0（不撤单） |
| `-H` / `--hot` | 第一个市场（BTCUSDT）占订单的百分比，其余平均分 | -1（全部平均） |
| `-Z` / `--zipf` | 订单按 Zipf 分布到各市场：第 k 个市场（从 0 起）的份额与 1/(k+1)^S 成正比；挂单量按同样的权重从 `-d`（第一个市场）递减到 `-D`。设了它就不用 `-H` | 0（不用） |
| `-S` / `--sweep` | 吃单的数量放大倍数，模拟大单一次吃掉多档 | 1 |
| `-C` / `--checksum` | 发请求带 crc32 校验和 | 不带 |

压测有两种方式：

- **闭环（默认）：** 每个连接始终保持 `-w` 个请求在途，收到一个回包就发下一个请求。测的是吞吐上限，但这时的延迟是排队时间，约等于在途请求总数除以吞吐。
- **固定速率（`-r`）：** 请求按固定间隔到点，每个线程负责一份，到点的请求从本线程里在途不满 `-w` 的连接发出。延迟从请求到点的时刻算起，客户端里的等待也计入（所有连接都满了，或者线程来不及发），测的是服务端在这个负载下的延迟。线程用 timerfd 在下一个请求到点时醒来，既不空转占 CPU，也不受 epoll 只能按毫秒睡眠的影响。实际速率低于目标的 95% 时，结果里会提示没有跑到目标速率，这时的延迟又变成了排队时间。

撮合引擎的回包默认不带校验和（配置 `rpc_checksum`），压测程序的请求默认也不带，两边都不用算 crc32。压测程序是事件循环，每一轮比旧版多一次 `epoll_wait`，在和撮合引擎共用的机器上会多占一些 CPU，最好放在另一台机器上跑。
