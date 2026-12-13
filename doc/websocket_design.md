# WebSocket 推送服务设计（草案）

把行情和用户自己的订单、成交、余额实时推给客户端（浏览器、App、API 程序）。由两个服务组成：

- **ws 服务：** 基于 asnw 的 `nw_ws`，多线程，可以部署多个实例。
- **cachecenter：** 统一向撮合引擎查询深度，同时广播给所有 ws 实例。

状态：**设计中，未实现**。标"估算"的数字没有实测，实现后要压测确认。

---

## 1. 范围

**要做的**

- 公共频道：深度、最新成交。
- 私有频道（要先鉴权）：自己的订单、成交、余额。
- 深度按用户等级分两档：VIP 连接收到即推，普通连接延迟 `delay_time` 推送（第 5.3 节）。

**不做的**

- 下单、撤单：走网关和撮合引擎的 rpc，不经过 ws 服务。
- 历史数据查询：走历史库。

---

## 2. 整体结构

```
            输出                  ┌────────── ws 服务（每个实例） ─────────────────────┐
撮合引擎 ────────▶ Kafka ───────▶ │ Kafka 线程：读一批，压缩，nw_hub_post                │
   │  ▲                           │ 主线程：收 cachecenter 的深度，nw_hub_post；          │
   │  │ order.depth（定时）        │         每秒查在线用户的余额                         │
   │  └──── cachecenter ── 广播 ─▶ │        ▼                                            │
   │        （一份结果发给所有实例）│ 工作线程 0 … N-1（on_hub_post）                      │
   │                              │   各自的连接、各自的订阅表，发给本线程的订阅者       │──▶ 客户端
   └──── asset.query ◀────────────│                                                     │
                                  └─────────────────────────────────────────────────────┘
```

三种输入：

| 输入 | 内容 | 来源 |
|---|---|---|
| 事件 | 成交、结束的订单、余额流水 | 撮合引擎的输出，经 Kafka |
| 深度 | 每个市场、每种合并精度的前 N 档 | cachecenter 广播（第 5 节） |
| 余额 | 在线用户每种资产的可用和冻结 | ws 服务每秒向撮合引擎查询（第 6 节） |

撮合引擎现在的输出是本地文件（`orders`、`trades`、`balances`），要先加 Kafka 输出，或者写一个把文件转发到 Kafka 的桥接程序。

---

## 3. ws 服务的线程模型

### 3.1 线程

| 线程 | 做什么 |
|---|---|
| 工作线程 0 … N-1 | `nw_ws_svr_cfg` 的 `thread_count` 个。连接分布在这些线程上，一个连接的所有回调都在它所属的线程执行。每个线程维护自己那些连接的订阅表，只有本线程读写，不加锁 |
| Kafka 线程 | 读 Kafka，每读到一批，编码、压缩一次，用 `nw_hub_post` 交给所有工作线程 |
| 主线程 | 创建 ws 服务器；连接 cachecenter，收到深度后用 `nw_hub_post` 交给所有工作线程；每秒收集在线用户、查询余额（第 6 节） |

### 3.2 用到的 asnw 接口

| 要做的事 | 接口（`nw_ws.h`、`nw_hub.h`） | 运行在哪个线程 |
|---|---|---|
| 每个线程建自己的订阅表 | `on_thread_start(svr, index)`，`on_thread_stop` 释放 | 工作线程 |
| 每个连接记住用户、等级、订阅了什么 | `on_privdata_alloc`、`on_privdata_free`，用 `nw_ws_privdata(ses)` 取 | 连接所在线程 |
| 鉴权、订阅、退订 | `on_message` | 连接所在线程 |
| 断开时清掉它的订阅 | `on_close`，这时 privdata 还有效 | 连接所在线程 |
| 一份数据交给所有工作线程 | `nw_hub_post(svr->hub, data, size)`：复制一次，各线程共享 | 任何线程调用 |
| 工作线程收到这份数据 | `on_hub_post(svr, index, data, size)`：每个工作线程各调用一次；`data` 只在回调期间有效 | 工作线程 |
| 发给本线程的订阅者 | `nw_ws_send_deflated(ses, ...)`，带原文和压缩后的数据，按连接是否协商了压缩选择 | 工作线程 |
| 收集各线程的数据 | `nw_hub_run(svr->hub, on_job, on_finish, on_cleanup, privdata)`：`on_job` 在每个工作线程各跑一次，全部完成后 `on_finish` 在主线程调用 | 主线程调用 |

### 3.3 推送的流程

1. 发布方（Kafka 线程或主线程）把一批消息编码成 JSON，用 `nw_ws_deflate` 压缩一次，原文和压缩后的数据放进一个缓冲区，调用一次 `nw_hub_post`。一批消息一次调用，不逐条调用。
2. 每个工作线程的 `on_hub_post` 在本线程的订阅表里查订阅者，逐个 `nw_ws_send_deflated`。
3. `nw_hub_post` 返回 -1，表示有工作线程没收到（队列超过 `queue_limit`，或者内存不足），其他线程已经收到了。这时记日志、计数，不重发，否则收到的线程会收到两次。

骨架：

```c
/* one per worker: only its own thread touches it */
static __thread dict_t *topics;     /* topic -> the connections of this thread on it */

/* the Kafka thread: a batch, compressed once */
nw_hub_post(svr->hub, buf, size);

/* every worker */
static void on_hub_post(nw_ws_svr *worker, uint32_t index, const void *data, size_t size)
{
    /* the subscribers of this thread, one send each */
}
```

---

## 4. 频道

| 频道 | 是否鉴权 | 订阅键 | 数据来源 |
|---|---|---|---|
| 深度 | 否 | 市场 id、合并精度、档数 | cachecenter 广播（第 5 节） |
| 最新成交 | 否 | 市场 id | Kafka `trades` |
| 我的订单 | 是 | user_id | Kafka：`trades` 里的 `ask_user`、`bid_user`，`orders` 里结束的订单 |
| 我的成交 | 是 | user_id | Kafka `trades` |
| 我的余额 | 是 | user_id | 每秒向撮合引擎查询（第 6 节） |

- 私有频道要先鉴权。连接的 privdata 里记下它的 user_id 和等级（VIP 或普通），订阅表按 user_id 索引。
- 撮合引擎的 `orders` 只记录结束的订单（全部成交，或部分成交后撤单）。部分成交后仍在挂单的订单，进度用 `trades` 累加，或者查 `order.pending_detail`。

---

## 5. 深度：cachecenter 统一查询、统一广播

深度由 cachecenter 定期向撮合引擎查询，同一份结果同时广播给所有 ws 实例。所有 ws 实例在同一时间推同一份深度；撮合引擎的查询量和 ws 实例数无关。

### 5.1 cachecenter

- **独立服务：** 基于 asnw 和 ut_rpc。rpc 服务端接受 ws 实例的订阅，rpc 客户端连撮合引擎。
- **订阅：** ws 实例用 rpc 长连接，按（市场、合并精度）订阅。cachecenter 记下每个订阅键有哪些 ws 实例。
- **定时查询：** 每个周期，对每个有订阅的键调用一次撮合引擎的 `order.depth`，带上次回包里的 `version`。订单簿没变时，回包只有 `{"version", "time", "unchanged": true}`。
- **广播：** 版本变了，把结果编码一次，同一份字节发给所有订阅了这个键的 ws 实例；版本没变时，每隔 `depth_resend_timeout` 也重发一次，让刚连上或者丢过消息的实例对齐。
- **缓存：** 每个键保留最新一份。ws 实例订阅时立即发一份。

### 5.2 ws 实例

- 主线程收到 cachecenter 的深度后，用 `nw_hub_post` 交给所有工作线程（第 3.3 节）。
- 每个工作线程保留每个订阅键的最新一份。客户端订阅时，立即推这一份。
- 给客户端推完整的前 N 档，客户端直接替换。

### 5.3 VIP 和普通连接

- **VIP 连接：** 工作线程收到深度后立即推送。
- **普通连接：** 延迟 `delay_time`（默认 10 毫秒）再推。`on_hub_post` 的数据只在回调期间有效，工作线程把这份深度复制进本线程的延迟队列，到时间后推给本线程的普通订阅者。同一个订阅键在延迟期间又来了新的一份，只推最新的一份。
- 连接的等级在鉴权时确定，记在 privdata 里；未鉴权的连接按普通处理。

---

## 6. 余额：每秒刷新在线用户

ws 服务每秒把所有在线用户的余额查一遍，只推有变化的。

1. **收集在线用户：** 主线程每秒调用一次 `nw_hub_run`。`on_job` 里每个工作线程把本线程已鉴权的用户 id 和连接 id 写进自己那一格（按 `index` 分开），`on_finish` 里主线程汇总。
2. **查询：** 主线程对每个在线用户调用一次 `asset.query`，不带资产 id，返回这个用户所有有余额的资产。查询分散到这一秒里，不集中在同一时刻发出。
3. **只推有变化的：** 主线程记下每个用户上次推送的余额，查到的结果和上次一样就不推。
4. **发送：** 有变化的，用 `nw_ws_send_text_id` 按连接 id 发给这个用户的每个连接。
5. **立即刷新（可选）：** 主线程从 Kafka 的 `trades`、`balances` 里看到某个在线用户有变化，立即查一次，不等下一秒。

量级（估算）：在线 5 万人，每秒约 5 万次 `asset.query`。`asset.query` 由撮合引擎的读线程处理，不加市场锁。

客户端下单后，可以先用下单回包里的 `frozen` 在本地扣减可用余额，以推送为准。

---

## 7. 慢客户端

- `nw_ws_svr_cfg` 的 `buf_limit` 限制每个连接的发送缓冲，`queue_limit` 限制交给每个工作线程的队列。
- 超过上限的连接直接断开，客户端重连后重新订阅。

---

## 8. 压缩

开了 permessage-deflate 时，每条消息只在发布方压缩一次（Kafka 线程或主线程，用 `nw_ws_deflate`），原文和压缩后的数据一起交给工作线程；工作线程用 `nw_ws_send_deflated` 发送，协商了压缩的连接发压缩后的，其他连接发原文。

---

## 9. Kafka

- 每个 ws 实例都要全量消息：每个实例用自己的消费组，或者手动分配全部分区；启动时从最新位置开始读。
- Kafka 线程是单独的线程，阻塞读取不影响事件循环。
- 撮合引擎不等 binlog 落盘就输出，崩溃时最后一个刷盘周期（默认 50 毫秒）内已经推出的事件，可能在恢复后的状态里不存在。余额以第 6 节的定时查询为准。

---

## 10. 待定

- 消息格式：鉴权、订阅、退订、推送的 JSON 结构。
- 深度：cachecenter 的查询周期和重发间隔、档数上限、可选的合并精度；是否按市场分成多个进程。
- 用户等级从哪里来；`delay_time` 是否按等级分多档。
- 最新成交、市场状态是否也走 cachecenter。
- cachecenter 是单点，是否做主备。
- 撮合引擎输出到 Kafka：直接加 Kafka 输出，还是写文件桥接程序。
- 压测：每批 `nw_hub_post` 的开销、单个工作线程能推多少连接、慢客户端的内存上限。
