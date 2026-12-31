# cache_server

`cache_server` 是一个用 C++20 实现的内存键值缓存服务。它使用 Redis 的 RESP2 协议处理客户端请求，支持字符串、哈希、集合、有序集合，以及键过期、游标扫描和异步主从复制。客户端应使用下文列出的命令子集。缓存数据保存在进程内存中，进程重启后从空缓存开始。

## 构建

需要 Git、GNU Make、CMake 3.16 或以上版本，以及支持 C++20 的编译工具链。子模块地址使用 GitHub SSH，首次拉取时需要配置相应的 SSH 访问。

```sh
make init
make build
```

构建生成 `build/cache_server`、`build/cache_tests` 和 `build/server_lifecycle_test`。默认启用 `CACHE_SERVER_HARDEN=ON`（仅在未开启 Sanitizer 时生效，启用 ABI 兼容的 `libc++` `_LIBCPP_HARDENING_MODE_FAST` 或 `libstdc++` `_GLIBCXX_ASSERTIONS`、`-ftrivial-auto-var-init=zero` 与 `-fstack-protector-strong`，可传 `-DCACHE_SERVER_HARDEN=OFF` 关闭）；另提供可选 `-DCACHE_SERVER_TRAP_UB=ON`（对越界/非法移位/除零/空解引用生成确定性 trap）。默认关闭 jemalloc。启用时，先在 `thirdparty/jemalloc/obj` 下构建出 `lib/libjemalloc.a`，再用 `cmake -S . -B build -DCACHE_SERVER_USE_JEMALLOC=ON` 配置并运行 `cmake --build build -j`。此配置需要链接器支持 `--whole-archive` 和 `--no-whole-archive`。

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

使用选项时，先按顺序填齐三个位置参数。监听地址固定为 `127.0.0.1`。位置参数采用严格整数范围校验：端口须在 `0..65535`（`0` 由系统分配临时端口），工作线程数与每线程连接协程数须 `>= 1`；任一非法参数直接报错并以退出码 `2` 退出。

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

完整提交前门禁需要 Bash、`tclsh`、`lsof`、Python 3、`clang-format`、`clang-tidy`、支持 `-fsanitize=fuzzer` 的 LLVM `clang++`（macOS 可通过 `brew install llvm` 安装 `clang-tidy` 与 `clang++`；Linux 可通过 `apt install clang clang-format clang-tidy` 安装）、本机 Docker（运行 GenMC）以及 Lean 4（`spec/lean/lean-toolchain`）。首次构建前先执行 `make init`，提交代码前必须在仓库根目录运行全量门禁：

```sh
make test
```

`make test` 通过 [`scripts/run_test_gate.py`](scripts/run_test_gate.py) 按**快失败分层并发**强制执行以下全部提交前检查（先跑阶段 1 `test-fast`，通过后并发执行阶段 2 全部本机与 Linux 轨道；任一阶段失败即中止其余任务并输出根因日志，不静默跳过；可传 `TEST_SERIAL=1` 退回串行模式）：

1. **`make test-fast`**（阶段 1 快失败门禁）：以严格编译器告警（`-Werror`，Clang 额外启用 `-Wthread-safety`、`-Wdangling`、`-Wdangling-gsl`、`-Wshorten-64-to-32` 及 `repl_frame.cpp`·`binlog.cpp`·`parse_utils.cpp`·`glob_match.cpp` `-Wunsafe-buffer-usage`，隔离 `thirdparty/`）与默认生产加固（`CACHE_SERVER_HARDEN=ON`）构建项目并生成 `build/compile_commands.json`，通过并发 CTest（`ctest -j`）运行全部 16 项用例（C++ 单测、`server_lifecycle_test`、Lint 自测、Redis 兼容用例、网络 I/O 与多 Worker/慢客户端回压用例、复制集成用例、黑盒复制故障与 `--binlog-budget=0` 快照同步用例、对抗式黑盒复制故障用例、数据比对工具单测及已注册 libco 用例），随后运行 `scripts/lint.sh all build`（`.clang-format` 与带精确传递头文件内容哈希增量缓存的 `.clang-tidy`，含 `tests/formal/fuzz_public_contracts.cpp`；可传 `LINT_NO_CACHE=1` 强制全量重扫）。
2. **`make test-debug-stl`**：Debug STL 模式（`build-debug-stl`，libc++ DEBUG / libstdc++ `_GLIBCXX_DEBUG`）运行 `cache_tests`。
3. **`make test-trap`**：`Release` + `CACHE_SERVER_HARDEN=ON` + `CACHE_SERVER_TRAP_UB=ON`（`build-trap`）并发运行全量二进制 CTest（与构建无关的脚本自测仅在 `test-fast` 执行）。
4. **`make spec-proof`**：单文件 Lean 4 校验 `CACHE.REPL` 复制协议不变量（`0 sorry`）。
5. **`make spec-genmc`**：并发运行 4 个 Docker GenMC 容器，在 RC11 与 ARMv8 弱内存模型下穷尽检验 EBR 槽读协议与 SPSC 退休环/退出交接模型。
6. **`make spec-chaos`**：Release 多线程主从复制 + 过期清理 + 动态 binlog 预算混沌收敛检验。
7. **Sanitizer 全套（`make test-sanitizers` / 并发轨道）**：运行合并的 `test-asan-ubsan`（`build-asan-ubsan`，同时启用 ASan + UBSan，`cache_tests` 启用栈 UAR 检测）、`test-tsan`（`build-tsan`），以及 Clang 下的 `test-integer`（`build-integer`）。注：Linux 下仅第三方子模块测试 `thirdparty/libco` 的 `test_runtime_boundaries` 在 ASan/UBSan/TSan 中禁用，其余全部 `cache_server` 测试满血运行；仍保留独立 `make test-asan` / `make test-ubsan` / `make spec-chaos-asan` 供按需单跑与 CI 使用。
8. **`make spec-chaos-asan-ubsan`**：ASan（含栈 UAR 检测）+ UBSan 混沌收敛检验。
9. **`make spec-chaos-tsan`**：TSan 混沌收敛检验。
10. **`make spec-fuzz`**：在持久化增量目录 `build-fuzz/` 并行编译并运行 LLVM libFuzzer + ASan/UBSan/Integer 黑盒契约模糊测试（加载只读版本化种子库 [`tests/formal/fuzz_corpus/`](tests/formal/fuzz_corpus/)，默认 `FUZZ_TIME=20`，可覆写）。
11. **`make spec-diff-redis`**：以官方 Docker Redis（默认 `redis:7.0-alpine`）作为外部黑盒 Oracle，对边界探针、晋升集合与有状态随机命令流做全量 RESP2 差分校验（同样在 GitHub CI 中运行）。
12. **`make test-linux`**（非 Linux 宿主机在阶段 2 与本机轨道并发触发）：通过 [`scripts/test_linux_docker.sh`](scripts/test_linux_docker.sh) 在本地 Ubuntu 24.04 Clang + libstdc++ Docker 容器中（只读挂载源码 + 持久化增量构建卷，不污染宿主机 `build*/`）以受控并发复跑 Linux 全套检查（`test-fast`、`test-debug-stl`、`test-trap`、`spec-chaos`、`test-asan-ubsan` + `spec-chaos-asan-ubsan`、`test-tsan` + `spec-chaos-tsan`、`test-integer`、`spec-fuzz`），验证 Linux 专有路径（`_FORTIFY_SOURCE=3`、`_GLIBCXX_ASSERTIONS`/`_GLIBCXX_DEBUG`、`SYS_membarrier`、`TCP_QUICKACK`）。可单独运行 `make test-linux`（支持 `LINUX_TEST_PLATFORM=linux/amd64` 测 x86_64、`LINUX_TEST_CLEAN=1` 清空容器构建卷）。此外，GitHub CI（[`.github/workflows/ci.yml`](.github/workflows/ci.yml)）额外包含 Linux GCC（Release Hardened / `test-trap` / `test-debug-stl` / `spec-chaos`）构建与测试任务。

安装仓库自带的 Git `pre-commit` 钩子（[`scripts/hooks/pre-commit`](scripts/hooks/pre-commit)，通过 `git config core.hooksPath scripts/hooks` 在每次 `git commit` 前自动运行 `make test`）：

```sh
make install-hooks
```

开发编码期需要快速自测时，可运行轻量入口或单独格式化/静态检查（不替代提交前的 `make test`）：

```sh
make test-fast  # 仅 Release Hardened 16 项 CTest + lint（数秒级）
make format
make lint
```

单独运行各专项加固、Sanitizer 与 Debug STL 目标（使用独立构建目录 `build-asan-ubsan`、`build-asan`、`build-ubsan`、`build-tsan`、`build-integer`、`build-debug-stl`、`build-trap`、`build-fuzz`，Sanitizer 与 Debug STL 均不可与 `CACHE_SERVER_USE_JEMALLOC=ON` 联用）：

```sh
make test-asan-ubsan  # ASan + UBSan 联合构建与测试（make test / test-sanitizers 默认采用）
make test-asan
make test-ubsan
make test-tsan
make test-integer     # 仅 Clang：-fsanitize=integer（含无符号回绕与隐式截断检测）
make test-debug-stl   # Debug STL 模式（libc++ DEBUG / libstdc++ _GLIBCXX_DEBUG）
make test-trap        # Release + HARDEN + CACHE_SERVER_TRAP_UB=ON
make test-sanitizers
make coverage         # Clang llvm-cov 覆盖率快照（输出至 build-cov/coverage.txt）
```

复制集成测试默认自动分配空闲临时端口（支持多套测试并发运行），如需固定端口，可通过 `CACHE_SERVER_MASTER_PORT`、`CACHE_SERVER_REPLICA_A_PORT` 和 `CACHE_SERVER_REPLICA_B_PORT` 显式指定。

单独跑 Redis 兼容用例时，执行 `make test-redis`。

也可以将已启动的专用实例地址传给测试脚本。用例选自 Redis 6.2，取舍记录见测试清单。[测试清单](tests/redis/unit/manifest.json)

```sh
bash tests/redis/run_unit_tests.sh 127.0.0.1 6399
```

运行数据比对脚本的单元测试。

```sh
python3 -B tests/compare_cache_servers_test.py
```

### 形式化协议证明与黑盒寻错检验

下列形式化证明、混沌压测、模糊测试与外部 Redis 差分目标均已纳入提交前强制门禁 `make test`，也可按需单独执行：

```sh
make spec-proof       # 单文件 Lean 4.33.1 校验 CACHE.REPL 协议不变量（0 sorry，无 Lake 工程）
make spec-chaos       # 多线程主从复制 + 过期清理 + 动态 binlog 预算混沌收敛检验
make spec-chaos-asan  # 在 ASan（含栈 UAR 检测）下运行混沌收敛检验
make spec-chaos-tsan  # 在 TSan 下运行混沌收敛检验
make spec-fuzz        # LLVM libFuzzer + ASan/UBSan/Integer 黑盒模糊测试（RESP2 / 复制帧 / 快照 / Glob / 47 条命令 / Binlog 与副本状态机）
make spec-genmc       # Docker GenMC 在 RC11 与 ARMv8 弱内存模型下穷尽检验 EBR 槽读协议与 SPSC 退休环/退出交接模型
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
