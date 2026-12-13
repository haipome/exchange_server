# matchengine

现货撮合引擎 demo：限价单、用户资产（可用、冻结）、按用户的费率，状态变化 binlog 加本地快照持久化。设计见 [`doc/matchengine_design.md`](../doc/matchengine_design.md)。

## 编译

依赖 libev 和 zlib（`apt-get install libev-dev zlib1g-dev`）。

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
| `config.json` | 日志、rpc 服务、cli、线程数、默认费率、数据目录、binlog 和快照参数 |
| `assets.json` | 资产：`id`、`name`、`prec`（0 到 18） |
| `markets.json` | 市场：`name`、`stock`、`money`、`price_prec`、`amount_prec`（不超过 stock 的精度）、`min_amount` |
| `fee.json` | 特殊费率：`user_id`、`taker`、`maker`；不在表里的用户用默认费率 |

`data_dir` 下：`binlog/`（状态变化）、`snapshot/`（快照）、`message/`（订单、成交、余额流水，每行一条 JSON，按小时切分）。

## rpc

ut_rpc 协议，请求体是参数的 JSON 数组，回包是 `{"error": null | {"code", "message"}, "result": ..., "id": ...}`。命令号和错误码见 [`utils/ut_define.h`](../utils/ut_define.h)。

| 命令 | 号 | 参数 |
|------|----|------|
| `asset.list` | 101 | — |
| `asset.query` | 103 | `user_id[, asset_id ...]` |
| `asset.update` | 104 | `user_id, asset_id, business, business_id, change, detail` |
| `order.put_limit` | 201 | `user_id, market_id, side (1 卖 2 买), amount, price[, source[, option]]` |
| `order.cancel` | 203 | `user_id, market_id, order_id` |
| `order.depth` | 205 | `market_id, limit[, interval[, version]]` |
| `order.pending` | 206 | `user_id, market_id, offset, limit` |
| `order.pending_detail` | 207 | `market_id, order_id` |
| `market.list` | 301 | — |
| `market.status` | 303 | `market_id` |

- 请求里资产和市场一律用 id（整数），id 在 `assets.json`、`markets.json` 里配置，`asset.list`、`market.list` 可以查到。
- 回包和输出流水里 id 和名字都有：订单是 `market_id` 和 `market`，余额流水是 `asset_id` 和 `asset`，成交还有手续费资产的 id 和名字，方便日志和数据库查询展示。
- `order.depth` 读的是深度快照，最多晚 `depth_refresh_ms` 毫秒（默认 5）；`interval` 是合并的价格步长，比如 `"10"`；带上次回包里的 `version`，订单簿没变时只回 `{"version", "time", "unchanged": true}`。
- 数量、价格、金额一律写成字符串（`"0.001"`），小数位数超过精度的请求会被拒绝，不做截断。

## cli

`telnet 127.0.0.1 7317` 或 `nc`：

| 命令 | 作用 |
|------|------|
| `status` | 用户数、挂单数、binlog 序号、队列长度、丢弃的输出事件 |
| `market` / `market suspend <id 或名字>` / `market resume <id 或名字>` | 查看、暂停、恢复市场 |
| `fee reload` / `fee show <user_id>` | 重新加载 fee.json、查看用户的费率 |
| `snapshot` | 立即做一次快照 |
| `log <levels>` | 调整日志级别 |

## 测试

```
cd ../test
python3 me_test.py ../matchengine/matchengine         # 功能测试：结算、手续费、重启恢复、kill -9 恢复
make                                                  # 编译压测程序 me_bench（基于 asnw）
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
| `-S` / `--sweep` | 吃单的数量放大倍数，模拟大单一次吃掉多档 | 1 |
| `-C` / `--checksum` | 发请求带 crc32 校验和 | 不带 |

压测有两种方式：

- **闭环（默认）：** 每个连接始终保持 `-w` 个请求在途，收到一个回包就发下一个请求。测的是吞吐上限，但这时的延迟是排队时间，约等于在途请求总数除以吞吐。
- **固定速率（`-r`）：** 请求按固定间隔到点，每个线程负责一份，到点的请求从本线程里在途不满 `-w` 的连接发出。延迟从请求到点的时刻算起，客户端里的等待也计入（所有连接都满了，或者线程来不及发），测的是服务端在这个负载下的延迟。线程用 timerfd 在下一个请求到点时醒来，既不空转占 CPU，也不受 epoll 只能按毫秒睡眠的影响。实际速率低于目标的 95% 时，结果里会提示没有跑到目标速率，这时的延迟又变成了排队时间。

撮合引擎的回包默认不带校验和（配置 `rpc_checksum`），压测程序的请求默认也不带，两边都不用算 crc32。压测程序是事件循环，每一轮比旧版多一次 `epoll_wait`，在和撮合引擎共用的机器上会多占一些 CPU，最好放在另一台机器上跑。
