# cache_server

`cache_server` 是一个用 C++17 实现的内存键值缓存服务。它使用 Redis 的 RESP2 协议处理客户端请求，支持字符串、哈希、集合、有序集合，以及键过期、游标扫描和异步主从复制。客户端应使用下文列出的命令子集。缓存数据保存在进程内存中，进程重启后从空缓存开始。

## 构建

需要 Git、GNU Make、CMake 3.16 或以上版本，以及支持 C++17 的编译工具链。子模块地址使用 GitHub SSH，首次拉取时需要配置相应的 SSH 访问。

```sh
make init
make build
```

构建生成 `build/cache_server` 和 `build/cache_tests`。默认关闭 jemalloc。启用时，先在 `thirdparty/jemalloc/obj` 下构建出 `lib/libjemalloc.a`，再用 `cmake -S . -B build -DCACHE_SERVER_USE_JEMALLOC=ON` 配置并运行 `cmake --build build -j`。此配置需要链接器支持 `--whole-archive` 和 `--no-whole-archive`。

## 快速开始

在仓库根目录启动服务，默认监听 `127.0.0.1:6399`。

```sh
./build/cache_server
```

在另一个终端使用 `redis-cli` 写入一个 60 秒后过期的键，再读取值和剩余存活时间。`GET` 返回 `hello`，`TTL` 以秒为单位。

```sh
redis-cli -p 6399 SET greeting hello EX 60
redis-cli -p 6399 GET greeting
redis-cli -p 6399 TTL greeting
```

## 支持的命令

| 类别 | 命令 |
| --- | --- |
| 字符串 | `SET`、`GET`、`MGET`、`SETNX`、`GETSET`、`STRLEN`、`APPEND`、`INCR`、`DECR`、`INCRBY`、`DECRBY` |
| 哈希 | `HSET`、`HGET`、`HDEL`、`HEXISTS`、`HLEN`、`HSTRLEN`、`HMGET`、`HMSET`、`HGETALL`、`HKEYS`、`HVALS`、`HINCRBY` |
| 集合 | `SADD`、`SISMEMBER`、`SREM`、`SCARD`、`SMEMBERS`、`SMISMEMBER`、`SPOP`、`SRANDMEMBER` |
| 有序集合 | `ZADD`、`ZSCORE`、`ZREM`、`ZCARD`、`ZRANK`、`ZREVRANK`、`ZCOUNT`、`ZINCRBY`、`ZRANGE` |
| 键与过期 | `EXISTS`、`TYPE`、`SCAN`、`DEL`、`EXPIRE`、`TTL`、`PTTL` |

扫描从 `SCAN 0` 开始。每次用响应中的游标继续，直到游标再次为 `0`。`SCAN` 支持 `MATCH`、`COUNT` 和 `TYPE`。

## 启动参数

```text
./build/cache_server [端口 [工作线程数 [每线程连接协程数]]] [选项...]
```

使用选项时，先按顺序填齐三个位置参数。监听地址固定为 `127.0.0.1`。

| 参数 | 默认值 | 用途 |
| --- | --- | --- |
| 端口 | `6399` | 本地 TCP 监听端口 |
| 工作线程数 | `2` | 处理客户端连接的工作线程数 |
| 每线程连接协程数 | `1024` | 每个工作线程按需创建并复用的连接协程上限 |
| `--replica` | 默认启动为主节点 | 将当前进程启动为副本 |
| `--master=<IPv4 地址>:<端口>` | `127.0.0.1:0`（未配置复制来源） | 指定副本的复制来源 |
| `--replica-reads` | 关闭 | 允许副本读取已同步的槽 |
| `--replica-id=<标识>` | `127.0.0.1:<监听端口>` | 为同一主节点上的各副本指定不同标识 |
| `--binlog-budget=<字节数>` | `67108864`（64 MiB） | 设置主节点复制日志的保留预算 |
| `--low-latency` | 关闭 | 低延迟预设（禁用批合并并启用 `--pin-cores`） |
| `--coalesce` / `--no-coalesce` | 默认关闭 | 显式启用或禁用 macOS 多工作线程事件批合并 |
| `--pin-cores` | 关闭 | 在 Linux 上将各工作线程绑定到独立 CPU 核（`pthread_setaffinity_np`）；macOS 默认已启用 `QOS_CLASS_USER_INTERACTIVE` P 核倾向 |
| `--busy-poll-us=<微秒>` | `0`（上限 `10000`） | 启用事件循环与 Linux `SO_BUSY_POLL` 忙轮询窗口（macOS 下不建议开启） |

## 主从复制

副本在后台轮询主节点，按哈希槽同步数据。可用的复制日志用于增量追赶，缺少所需日志时使用槽快照。写请求由主节点处理。开启副本读之后，读取仍在同步的槽会收到 `TRYAGAIN`。

在两个终端分别启动主节点和副本。

```sh
./build/cache_server 7401 1 64
```

```sh
./build/cache_server 7402 1 64 --replica --master=127.0.0.1:7401 --replica-id=replica-a --replica-reads
```

向主节点写入，然后从副本读取。复制是异步的，副本尚未读到 `hello` 时稍后重试。

```sh
redis-cli -p 7401 SET replica:demo hello
redis-cli -p 7402 GET replica:demo
```

### 比对两个实例

使用 Python 3.10 或以上版本运行比对脚本。它双向扫描两个实例，报告缺失键、类型差异、值差异，以及键集合和数据内容的 Jaccard 相似度。脚本按扫描时读到的数据比较。比较结果可能随并发写入和键过期而变化。

```sh
python3 tests/compare_cache_servers.py 127.0.0.1:7401 127.0.0.1:7402
```

## 测试与 Lint

完整测试需要 Bash、`tclsh`、`lsof`、Python 3、`clang-format` 与 `clang-tidy`（macOS 可通过 `brew install llvm` 安装 `clang-tidy`，Linux 可通过 `apt install clang-tidy` 安装）。首次构建前先执行 `make init`，然后在仓库根目录运行以下命令。

```sh
make test
```

该命令以严格编译器告警（`-Werror`，仅作用于本项目目标，隔离 `thirdparty/`）构建项目并生成 `build/compile_commands.json`，通过 CTest 运行 C++ 用例、Lint 自测用例、Redis 兼容用例、网络 I/O 用例（`server_io_test`）、复制集成用例、数据比对工具单元测试和已注册的 libco 用例，随后执行全仓 C++ 格式校验（`.clang-format`）与 `clang-tidy` 静态分析（`.clang-tidy`）。Redis 兼容用例会自动启动使用系统分配端口的专用实例，并在测试结束后关闭它。

单独执行代码格式化或静态检查：

```sh
make format
make lint
```

运行 ASan / UBSan / TSan 构建与全量 CTest（使用独立构建目录 `build-asan`、`build-ubsan`、`build-tsan`，也可通过 CMake 参数 `-DCACHE_SERVER_SANITIZER=asan|ubsan|asan_ubsan|tsan` 配置，且不可与 `CACHE_SERVER_USE_JEMALLOC=ON` 联用）：

```sh
make test-asan
make test-ubsan
make test-tsan
make test-sanitizers
```

复制集成测试会自行启动主节点和两个副本，默认使用 `7401`、`7402`、`7403`，运行前应释放这三个端口。用 `CACHE_SERVER_MASTER_PORT`、`CACHE_SERVER_REPLICA_A_PORT` 和 `CACHE_SERVER_REPLICA_B_PORT` 可以指定其他端口。

单独跑 Redis 兼容用例时，执行 `make test-redis`。

也可以将已启动的专用实例地址传给测试脚本。用例选自 Redis 6.2，取舍记录见测试清单。[测试清单](tests/redis/unit/manifest.json)

```sh
bash tests/redis/run_unit_tests.sh 127.0.0.1 6399
```

运行数据比对脚本的单元测试。

```sh
python3 -B tests/compare_cache_servers_test.py
```

### 形式化协议证明与黑盒寻错检验（可选）

形式化规范与黑盒寻错入口均独立于 `src/` 内部实现，且不影响默认 `make test`：

```sh
make spec-proof       # 单文件 Lean 4.33.1 校验 CACHE.REPL 协议不变量（0 sorry，无 Lake 工程）
make spec-chaos       # 多线程主从复制 + 过期清理 + 动态 binlog 预算混沌收敛检验（建议配合 TSan/ASan 运行）
make spec-fuzz        # LLVM libFuzzer + ASan/UBSan 黑盒模糊测试（RESP2 / 复制帧 / 快照 / Glob / 47 条命令）
make spec-genmc       # Docker GenMC 在 RC11 与 ARMv8 弱内存模型下穷尽检验 EBR + 槽无锁读协议
make spec-diff-redis  # 以真实 Docker Redis 为外部黑盒 Oracle，对边界用例与随机命令流做 RESP2 差分校验
```

`make spec-proof` 仅需 `lean`（详见 `spec/lean/lean-toolchain`）；`make spec-fuzz` 需支持 `-fsanitize=fuzzer` 的 LLVM `clang++`（可通过 `FUZZ_CXX=... FUZZ_TIME=30` 覆盖）；`make spec-genmc` 与 `make spec-diff-redis` 需本机 Docker（后者可通过 `REDIS_DIFF_IMAGE=... REDIS_DIFF_STEPS=3000` 覆盖）。

## 性能压测

### 与 `redis-server` 直连对比（macOS）

仓库提供 [`benchmark/run_compare.py`](benchmark/run_compare.py)，使用 `proxy-benchmark` 与本机 `redis-server` 对照测量内存（Group A）、String（Group B）、Hash（Group C）、Set（Group D）、ZSet（Group E）与稳定性复测（Group R）。需要 Python 3.10+、本机 `redis-server` 与 `proxy-benchmark`（可通过 `--bench-bin`、`--redis-bin` 指定路径）。最新对比口径与结果见[性能对比报告](benchmark/REPORT.md)。

```sh
# 校准检查（macOS proc_pid_rusage 与 ps 对齐）
python3 -B benchmark/run_compare.py --calibrate --out benchmark/results.json

# 仅跑内存与 String 对比
python3 -B benchmark/run_compare.py --groups A,B --out benchmark/results.json

# 全量复跑（A/B/C/D/E/R）
python3 -B benchmark/run_compare.py --groups A,B,C,D,E,R --out benchmark/results.json
```

### 快速 `redis-benchmark` 冒烟压测

安装 `redis-benchmark` 后，可用单工作线程启动独立实例，在另一终端以流水线深度 64 执行 `SET` / `GET` 冒烟测量：

```sh
./build/cache_server 6380 1 1024
```

```sh
redis-benchmark -h 127.0.0.1 -p 6380 -t set,get -n 100000 -P 64 -q
```

`redis-benchmark` 可能提示 `Could not fetch server CONFIG`，这是其读取 Redis 配置产生的提示，不影响 `SET` 和 `GET` 吞吐输出。
