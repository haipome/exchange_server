# exchange_server：给编码 agent 的说明

一个现货撮合引擎的示例实现（`matchengine/`），以及它用到的通用库：网络框架 `asnw/`、工具库 `utils/`。设计见 `doc/matchengine_design.md`（WebSocket 推送服务的草案见 `doc/websocket_design.md`），用法见 `matchengine/README.md`。asnw 有自己的说明 `asnw/AGENTS.md`。

这个仓库是示例：只保留核心功能，非核心的不要加。

## 代码风格

最重要的一条：**清晰比简短重要。行数多一点没关系，读的人一眼看懂才重要。**

### 1. 一行只做一件事，控制流不要隐含

- 不要在一个条件里串起多个有副作用的调用（`a() < 0 || b() < 0 || ...`）。每一步单独一个判断，各自报错、各自清理。
- 不要用三元运算符在两个函数调用之间选择，改用 if/else。
- 不要在复合条件里赋值。比如不要写 `while (x && (node = next()) != NULL)`，把取值放进循环体，取不到时 break。
- `i++`、`n++` 不要埋在别的表达式里。
- 例外：单纯的迭代器循环 `while ((e = dict_next(&iter)) != NULL)` 可以保留，这是标准写法，条件里只做"取下一个"一件事。

```c
/* 不要 */
if ((write ? writer_post(task->user_id, task, size) : reader_post(task, size)) < 0)
    reply_error(task, ERR_SERVICE_BUSY);

/* 要 */
int posted;
if (write)
    posted = writer_post(task->user_id, task, size);
else
    posted = reader_post(task, size);
if (posted < 0)
    reply_error(task, ERR_SERVICE_BUSY);
```

### 2. 按顺序执行的步骤，每步单独判断

初始化、创建、登记、写入这类"前一步成功才做下一步"的操作，每步一个 if，各自有错误信息。比如 `me_main.c` 的启动：

```c
if (init_asset(settings.assets_path) < 0)
    return fail("assets: see stderr");
if (init_market(settings.markets_path) < 0)
    return fail("markets: see stderr");
```

### 3. 逐项读取，用 ut_misc.h 的错误宏

- 读配置、解码 binlog 记录，都是一行读一个字段。
- 读取函数失败时直接返回的，用 `ERR_RET_LN(x)`，失败返回负的行号，能看出是哪一项。
- 失败时还要清理的，用 `ERR_GOTO(x, label)` 跳到函数末尾唯一的出口。
- 一个对象的字段读取放进一个小函数（`read_market`、`read_asset`、`read_rate`、`read_settings`），调用方只判断一次。

```c
static int read_asset(const json_val *node, asset_t *a, char **name)
{
    ERR_RET_LN(read_cfg_uint32(node, "id", &a->id, true, 0));
    ERR_RET_LN(read_cfg_str(node, "name", name, true, NULL));
    ERR_RET_LN(read_cfg_int(node, "prec", &a->prec, true, 0));
    return 0;
}
```

### 4. 请求参数逐个检查

每个参数前一行注释说明它是什么、有什么限制，下面跟它自己的读取和检查。可选参数用 `has_param` 判断。见 `me_server.c` 的 `check_*` 函数：

```c
/* side: 1 ask, 2 bid */
if (get_uint32(params, 2, &task->put.side) < 0)
    return ERR_INVALID_ARGUMENT;
if (task->put.side != MARKET_ORDER_SIDE_ASK && task->put.side != MARKET_ORDER_SIDE_BID)
    return ERR_INVALID_ARGUMENT;
```

### 5. 按命令或类型分支：switch 加每种一个函数

请求命令、任务类型、binlog 记录类型、输出事件类型、回包种类，都用 switch 分发到每种一个函数（`do_put_limit`、`apply_balance`、`text_trade`……），不用 if 链，也不把处理逻辑直接写在 case 里。

### 6. 结构体不嵌套定义

- 每个结构体在顶层单独定义。
- 需要 union 时，union 的成员用已经定义好的结构体类型，不在 union 里面现写 struct。见 `me_server.h` 的 `me_task` 和 `task_funds`、`task_put` 等。
- 不同类型的事件、记录可以各自一个结构体，第一个字段是类型，按类型 switch，见 `me_message.c`。

### 7. 文件布局

一个 .c 文件依次是：头部说明注释、include、宏、类型定义、**全部全局变量**（包括 static 的）、函数。全局变量不要散落在函数之间。只在一个函数里用的 static 变量（比如线程局部缓冲区）可以留在函数里。

### 8. 命名

- utils 下的文件以 `ut_` 开头，matchengine 下的以 `me_` 开头。
- 模块对外的函数以模块名做前缀：`order_put_limit`、`market_get_id`、`depth_get`、`binlog_order`。
- 变量名单字母只用在十行以内的小作用域，以及循环下标 `i`、`j`、`k`。用得更久的变量取有含义的名字，一般就是类型名：`market`、`order`、`task`、`user`、`json`、`buf`。
- 请求里资产和市场一律用 id；名字保留在配置、回包、输出流水和日志里，给人看和查询用。

### 9. 出错时不要假装成功

- 不能部分成功后照常继续，然后返回看似完整的结果。比如只读到一部分文件列表、快照缺了几项、binlog 写了一半。
- 持久化出错时，宁可拒绝服务或拒绝启动，也不要写出重启不了的数据，或者从错误的状态启动。见 `me_binlog.c` 的 broken 状态、`list_files` 返回 -1。
- 例外：下架的资产或市场，重启恢复时丢弃它们的数据，只记一条日志，这是预期行为。
- 配置错误由 ut_config 直接打印到 stderr，格式是 `config: 段.字段: 原因`。调用方只需停止，能补充位置时再加一行，比如 `markets: item 2 is wrong`。

### 10. 其他约定

- 代码注释用英文。文档（`doc/`、README）用中文。
- 命令号、错误码放在 `utils/ut_define.h`。
- 配置文件（`*.json`）每行一个字段，缩进 4 格。
- 提交说明用英文，说清楚改了什么、为什么。

## 构建和测试

```
cd matchengine && make                 # 同时编译 asnw 和 utils
cd test && make                        # 压测程序 me_bench
python3 test/me_test.py matchengine/matchengine    # 功能测试，含重启恢复
cd test && python3 me_crash_test.py ../matchengine/matchengine ./me_bench   # 崩溃测试：压测中 kill -9、截断 binlog
cd utils/test && make test             # utils 的测试，约 6 分钟
```

- 撮合引擎可以用 `make SAN=1`（ASan/UBSan）或 `make TSAN=1` 编译。**切换编译方式前先清掉两个库**，`make clean` 不会清它们，否则会链接到没插桩的旧库，TSan 会误报：

  ```
  make -C asnw clean; make -C utils clean; make -C matchengine clean
  ```
- 改了并发、锁、线程交接，要在普通、ASan、TSan 三种构建下都跑功能测试；必要时跑压测加并发查询，在 TSan 下确认 0 警告。
- 改了 binlog、快照或恢复，要跑崩溃测试。
- 改 asnw 或 utils 时，它们也是独立的上游仓库，要说明改了什么，方便同步过去。
- `utils/ut_dec.c`、`ut_dec.h` 和 `utils/test` 里的 dec 测试是 [sdec](https://github.com/haipome/sdec) 的副本，只改了文件名和 include。要改先改 sdec，再复制过来。
- `asnw/` 是 [asnw](https://github.com/haipome/asnw) 仓库 `asnw/` 目录的副本；`utils/ut_rpc*`、`ut_crc32*` 是同一个仓库 `rpc/` 目录的副本。要改先改上游，再复制过来。
