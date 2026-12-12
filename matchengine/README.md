# matchengine

现货撮合引擎 demo：限价单、用户资产（可用、冻结、锁定）、按用户的费率，状态变化 binlog 加本地快照持久化。设计见 [`doc/matchengine_design.md`](../doc/matchengine_design.md)。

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
| `asset.query` | 103 | `user_id[, asset ...]` |
| `asset.update` | 104 | `user_id, asset, business, business_id, change, detail` |
| `asset.lock` / `asset.unlock` | 106 / 107 | `user_id, asset, business, business_id, amount` |
| `order.put_limit` | 201 | `user_id, market, side (1 卖 2 买), amount, price[, source[, option]]` |
| `order.cancel` | 203 | `user_id, market, order_id` |
| `order.depth` | 205 | `market, limit` |
| `order.pending` | 206 | `user_id, market, offset, limit` |
| `order.pending_detail` | 207 | `market, order_id` |
| `market.list` | 301 | — |
| `market.status` | 303 | `market` |

数量、价格、金额一律写成字符串（`"0.001"`），小数位数超过精度的请求会被拒绝，不做截断。

## cli

`telnet 127.0.0.1 7317` 或 `nc`：

| 命令 | 作用 |
|------|------|
| `status` | 用户数、挂单数、binlog 序号、队列长度、丢弃的输出事件 |
| `market` / `market suspend <name>` / `market resume <name>` | 查看、暂停、恢复市场 |
| `fee reload` / `fee show <user_id>` | 重新加载 fee.json、查看用户的费率 |
| `snapshot` | 立即做一次快照 |
| `log <levels>` | 调整日志级别 |

## 测试

```
cd ../test
python3 me_test.py ../matchengine/matchengine         # 功能测试：结算、手续费、重启恢复、kill -9 恢复
gcc -O2 -o me_bench me_bench.c -lpthread
./me_bench 127.0.0.1 7316 4 10 200 10000             # 压测：连接数、秒数、窗口、用户数
```
