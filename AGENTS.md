# cache_server 仓库指南

本仓库是 C++20 内存键值缓存服务，通过本地 TCP（`127.0.0.1`）提供 Redis RESP2 命令子集，支持字符串、哈希、集合、有序集合、过期、扫描和异步主从复制。每个进程从空缓存启动，主节点是写入事实来源，副本维护自己的内存副本。

- [中文架构图](architecture.html) 展示分层总图、客户端请求、槽内发布、过期和主从复制，并链接各条链路的源码。
- [README.md](README.md) 维护对外公开的命令子集、启动参数、构建和运行验证入口。
- [DECISIONS.md](DECISIONS.md) 记录重大架构决策、延期项与修订历史（D001–D007）。

## 仓库地图

| 路径 | 角色与归属 |
| --- | --- |
| `src/` | 核心 C++20 实现：`net/`、`protocol/`、`command/`、`cache/`、`repl/`、`common/`、`main.cpp` |
| `tests/` | C++ 单测（`*_test.cpp`）、Redis 6.2 兼容测试（`tests/redis/`）、网络 I/O 与主从复制集成测试、实例比对工具及可选黑盒/形式化验证（`tests/formal/`） |
| `spec/lean/` | 单文件 Lean 4 复制协议规范（[`ReplSpec.lean`](spec/lean/ReplSpec.lean)，无 Lake 工程） |
| `scripts/` | 格式化与静态分析入口（[`lint.sh`](scripts/lint.sh)）、本地 Linux Docker 验证脚本（[`test_linux_docker.sh`](scripts/test_linux_docker.sh)）及受版本控制的 Git 钩子（[`hooks/pre-commit`](scripts/hooks/pre-commit)） |
| `benchmark/` | 与 `redis-server` 的直连对比压测脚本（[`run_compare.py`](benchmark/run_compare.py)）、原始数据与历史报告 |
| `thirdparty/` | Git 子模块（`libco`、`cpp_util`、`jemalloc`），与本项目 `-Werror` 及 Lint 隔离 |
| `.codegraph/` | 本地 CodeGraph 索引（存在时按全局规则优先用于代码定位） |

文档区分：[README.md](README.md) 为对外使用/配置/验证契约；`AGENTS.md`、[architecture.html](architecture.html) 与 [DECISIONS.md](DECISIONS.md) 为内部工程与架构文档；[benchmark/REPORT.md](benchmark/REPORT.md) 为历史性能对照快照。

## 目标与非目标

- **目标**：在纯内存模型下提供低延迟、高吞吐的 RESP2 键值缓存，保持无锁读、零阻塞槽快照与确定性异步主从收敛。
- **非目标**：不提供磁盘持久化（RDB/AOF，重启即从空缓存开始）；不实现完整 Redis 命令集、Cluster、事务、Pub/Sub、ACL 或公网访问；不提供强一致同步复制（主节点不可达时，副本已上线槽仍可能返回滞后值）。

## 项目红线

以下项目约束不可退让（且不降低 `~/.agents/AGENTS.md` 中的任何全局门禁）：

- **内存与并发安全**：禁止引入 UAF、数据竞争或未定义行为；跨线程共享槽根必须经 `EbrDomain` 保护与 `SlotRoot` 原子发布，槽写操作必须受 `ColdSlot::write_mutex` 串行化；关闭 fd 前必须先执行 `co::FdWatcher::detach()`。
- **复制与过期确定性**：主从重放结果必须确定（如 `SPOP` 记录确定操作而非随机弹出）；副本关闭本地 binlog 并拒绝写命令；未达到批次 `DONE` 目标或仍需快照的槽不得对副本读开放，必须返回 `TRYAGAIN`。
- **协议与格式兼容**：未经明确决策不得破坏 RESP2 线协议、既有错误语义、`CACHE.REPL` 帧格式或 `CACHE.SNAPSHOT.V1` 编码兼容。
- **门禁不可降级**：提交前必须通过全量 `make test`（覆盖 `test-fast`、Debug STL、UB Trap、Lean 4、GenMC、Release/ASan/TSan 混沌压测、全套 Sanitizer、libFuzzer，以及非 Linux 宿主机自动执行的 `test-linux` Ubuntu 24.04 Docker 全套验证），可通过 `make install-hooks` 启用 Git `pre-commit` 钩子自动拦截；禁止通过放宽告警/Lint、跳过用例、削弱断言或以 `make test-fast` 替代 `make test` 换取提交通过。

## 文档写区与规格入口

- **常规同步更新**：架构事实或模块边界变化时更新本文件；每次修改实现后对照源码核对 [architecture.html](architecture.html)；命令、参数、构建或验证入口变化时更新 [README.md](README.md)。
- **仅决策/延期记录**：重大架构决策与重大延期记入 [DECISIONS.md](DECISIONS.md)（保留历史与稳定标题锚点，只追加或带日期修订，不重排历史编号）。
- **仅重测或显式要求时更新**：[benchmark/REPORT.md](benchmark/REPORT.md) 与 `benchmark/results.json` 属历史实测快照，不随普通代码改动手工修改数据。
- **规格/Issue 入口**：本仓库**未声明**独立的任务规格或 Issue 文档区（`spec/lean/` 是协议形式化证明代码，不是任务规格库）；不自行新建额外的架构文件、状态台账或交接文件。

## 当前架构

| 模块 | 职责与状态归属 |
| --- | --- |
| [进程与网络](src/net/server.cpp) | `main` 严格校验启动参数并创建 `CacheEngine`、角色对应的复制器及后台线程（主节点后台每 2 ms 执行一次非阻塞 `ReclaimStep()`，有过期键时按 10 ms 周期轮转清理，每 1 s 维护 binlog）。`Server` 监听 `127.0.0.1`，接收连接后设置非阻塞、`TCP_NODELAY`（Linux 另支持 `TCP_QUICKACK` 与可选 `SO_BUSY_POLL`），经 `FdNotifier` 轮询分发给工作线程。工作线程预热 64 KiB 复用 libco 连接协程池，经持久 `co::FdWatcher` 和去 hook 原始读写驱动 I/O，在协程边界捕获异常防止 fd/槽位泄漏，并以可 `join()` 的成员线程与 `co::co_eventloop` 支持 `RequestStop()` 干净停机；`CACHE.REPL HELLO` 在 `watcher.detach()` 后转交 [MasterReplicationWorker](src/repl/master_replication_worker.cpp) 隔离快照传输；macOS 启用 `QOS_CLASS_USER_INTERACTIVE` P 核倾向，Linux 支持 `--pin-cores` 与 `--busy-poll-us`。[D002](DECISIONS.md#d002-网络层改用持久-fdwatcher去-hook-原始读写fdnotifier-与零拷贝-resp-视图路径) · [D007](DECISIONS.md#d007-低延迟尾时延隔离零拷贝直写紧凑槽根平坦日志与有序集合索引) |
| [RESP 编解码](src/protocol/resp_codec.cpp) | 每条连接持有 `RespCodec`，通过 `PrepareReadBuffer` / `CommitReadBytes` 支持 `RawRead` 零拷贝直读入内部缓冲，对固定形态 `GET` 与三参数纯 `SET` 走内联快路径，其余命令通过零分配函数指针 `NextCommandViews` 单遍拆出完整的 bulk string 视图数组并在批末压紧。客户端响应与复制帧/快照统一经快速直接编码原语（短 bulk 单次拼装、整数/浮点栈缓冲格式化、连续 `SET` 批量 `+OK\r\n`）写入复用输出缓冲后按请求顺序回写。[D004](DECISIONS.md#d004-零-binlog-预算关闭槽写日志并引入固定形态-resp2-getset-快路径) · [D007](DECISIONS.md#d007-低延迟尾时延隔离零拷贝直写紧凑槽根平坦日志与有序集合索引) |
| [命令分派](src/command/command_dispatcher.cpp) | `CommandDispatcher` 持有全部 47 条命令的注册、读写分类、参数数量检查与统一零拷贝直写入口（`Execute` / `ExecuteReadOnly`，全路径直写 RESP2 输出缓冲，无中间 `Response` 树；`MGET` 复用 32 键分块预取 `GetBatchVisit`，有序集合排名/计数/范围查询统一委托 `IndexedZSet` 隐藏索引切换）。主节点在网络层将 `CACHE.REPL HELLO` 转交 `MasterReplicationWorker`。 |
| [缓存与过期](src/cache/cache_engine.cpp) | `CacheEngine` 按 `FNV-1a 64 % 100003` 路由，将 781 KiB 原子热根数组 `hot_roots_` 与 64 B 对齐的私有冷槽数组 `ColdSlot`（`write_mutex`、`slot_seq`、平坦打包 `BinlogBuffer`、原子 `min_deadline_us` 与 `retained_log_bytes`）分离，统一对外提供键级读写、槽级快照、轮转过期清理（`SweepExpiredSlots` / `DeleteExpiredInSlot`）与日志维护接口。不可变 [SlotRoot](src/cache/slot_root.h) 共用 16 B 无虚表头部并独占双态读写与晋升逻辑：纯字符串小槽（≤32 条、≤4096 B）使用单次分配的 `CompactSlotRoot`（1 B 指纹 + 可选内联过期表），超限或含集合时自动晋升为 `TreeSlotRoot`。非对称 EBR（[`EbrDomain`](src/cache/ebr.h)）为每线程提供缓存行隔离的 4096 槽无锁 SPSC 退休环，由后台线程 `ReclaimStep()` 在锁外推进纪元并执行析构。`RedisObject`（`32 B`）持有值变体（`ZSetValue` 为 `8 B` 句柄的 [`IndexedZSet`](src/cache/zset_value.h)，内聚 `ScoreBTree` 索引与小集合查询）及绝对过期时间。读取时按请求时间过滤过期对象；引擎维护原子 `any_expiring_keys_` 与每槽 `min_deadline_us` 提示，无到期候选时零锁跳过，主节点后台每 10 ms 调用 `SweepExpiredSlots(1000, now_us)`，删除前在写锁下再次检查并追加单键 `DEL` 日志。[D005](DECISIONS.md#d005-热冷槽分离非对称-ebr-无锁批读与零拷贝接收) · [D007](DECISIONS.md#d007-低延迟尾时延隔离零拷贝直写紧凑槽根平坦日志与有序集合索引) |
| [主节点复制](src/repl/master_replicator.cpp) | `MasterReplicator` 持有副本会话、各槽确认位置和发送进度，由独立 [MasterReplicationWorker](src/repl/master_replication_worker.cpp) 线程以非阻塞 `poll()` 多路复用响应 `CACHE.REPL HELLO` 并隔离慢副本。后台维护按最小确认位置、原子日志字节提示与全局保留预算裁剪日志；当 `--binlog-budget=0` 时直接关闭各槽写日志并清空缓冲，跳过后台扫描，副本通过槽快照收敛。 |
| [副本轮询](src/repl/replication_link.cpp)与[应用](src/repl/slave_replicator.cpp) | `PollReplicaOnce` 主动连接主节点并逐帧交给 `SlaveReplicator`。后者持有会话、各槽已应用序号和可读状态，通过 `std::shared_mutex` 并发服务副本只读直写查询（`ExecuteReadViews`），同时独占串行化复制帧应用。 |

### 关键行为与边界

- 主节点固定形态连续 `GET` 经 `RespCodec::TryNextFastCommand` 聚批送入 `CacheEngine::GetBatchVisit`（单次 `EbrGuard` + 32 键分块 4 路展开哈希预取 `hot_roots_` 与 `SlotRoot`）并直写输出缓冲，纯 `SET` 经 `SetPlainString` + 批量 `+OK\r\n` 回写；其余命令统一经 `CommandDispatcher::Execute` 零拷贝直写输出缓冲。副本请求经 `SlaveReplicator::ExecuteReadViews`。主节点命令只等待本地执行和响应写出，复制进度在独立线程推进。
- `CacheEngine` 在内部冷槽 `ColdSlot::write_mutex` 下串行化变更。主节点先构造不可变 `SlotRoot`（小纯字符串槽单次分配 `CompactSlotRoot`，否则 `TreeSlotRoot`），再统一通过零拷贝视图接口 `BinlogBuffer::AppendViews` 追加平坦内存日志并原子发布到 `hot_roots_`，旧根推入当前线程无锁 SPSC EBR 环由后台线程延迟回收；读路径与 `SnapshotSlot()` 无锁捕获同一 `SlotRoot`。跨槽命令逐键或逐槽操作。
- 每个小型 HASH、SET 或 ZSET 在一个按键排序的不可变字节块中保存条目。HASH、SET 和 ZSET 批写在命令执行期间借用请求字节，新版本拥有写入的数据。空集合和紧凑集合的批写、批删直接构建最终版本。条目数或含头部字节数超过默认上限（128 条、4096 字节）时晋升为 **8 路位图压缩持久化 Hash-Trie + 紧凑叶（每叶默认 ≤32 条、≤2048 B）**；ZSET（[`IndexedZSet`](src/cache/zset_value.h)）在成员数 `> 128` 时额外维护持久化 16 路单块叶 `ScoreBTree` 分数索引，提供 $O(\log N + k)$ `ZRANGE` 与 $O(\log N)$ `ZRANK`/`ZREVRANK`/`ZCOUNT`。晋升后的 `HASH`/`SET` 按哈希序遍历，`ZRANGE BYLEX` 与 `CACHE.SNAPSHOT.V1` 快照编码在冷路径排序以维持契约与线协议兼容。持有旧版本即可继续读取原字段视图和分数。[存储策略](src/cache/redis_object.h) · [D001](DECISIONS.md#d001-小集合使用单块字节存储超限后晋升为-avl) · [D003](DECISIONS.md#d003-大集合晋升改用-8-路持久化-hash-trie-与紧凑叶叠加槽层透明查找与延迟日志) · [D007](DECISIONS.md#d007-低延迟尾时延隔离零拷贝直写紧凑槽根平坦日志与有序集合索引)
- 对象过期使用 Unix 纪元微秒。主节点增量日志携带写入时刻和绝对截止时刻。副本按主节点写入时刻重放，恢复绝对截止时刻，并按读取时刻判断对象是否可见。随机弹出 `SPOP` 在弹空集合时记录 `DEL`，否则记录实际成员对应的 `SREM`，使重放结果确定。
- 复制协议由 [`repl_frame.h`](src/repl/repl_frame.h) 和 [`repl_frame.cpp`](src/repl/repl_frame.cpp) 定义。副本发送 `CACHE.REPL HELLO`，主节点返回 `BEGIN`、零或多条 `LOG` / `SNAPSHOT` 和 `DONE`。`DONE` 是本批的逐槽目标，只有达到目标且无需快照的槽才可进入 `Online`。后续 `HELLO` 上报应用位置。
- 副本关闭本地 binlog 并拒绝客户端写入。开启 `--replica-reads` 后只读 `Online` 槽。`MGET`、`EXISTS` 检查所有目标槽，`SCAN` 检查走到的槽。遇到同步中的槽返回 `TRYAGAIN`。主节点不可达时副本无法推进，已上线且未因同步状态变化而下线的槽仍可能返回滞后值。

## C++20 编码约定

- **安全边界视图**：非所有权序列与只读视图用 `std::span`，定长缓冲用 `std::array`（配合已开启的 stdlib Hardening 获低开销越界检查），替代裸 `T* + size_t`、C 数组与 `const std::vector<T>&`。指针区间 API（如 `from_chars`/`to_chars`）用 `std::to_address(s.begin()/end())`；无底层单块头依赖的源文件保持 `-Wunsafe-buffer-usage -Werror` 零告警且不靠 `#pragma` 屏蔽。
- **整数与模板约束**：跨符号/位宽范围检查用 `std::in_range<T>` 或 [`checked_int.h`](src/common/checked_int.h)，禁止手写嵌套极值比较；模板约束与能力探测用 Concepts / `if constexpr (requires { ... })`，不再新增 SFINAE。
- **清晰初始化与常用原语**：多同类型字段聚合体按声明顺序使用指派初始化（非标量成员补 `{}` 防 Clang 18/GCC `-Wmissing-field-initializers`）；前缀判断用 `starts_with`/`ends_with` + `remove_prefix`；有序二分/冷路径排序用 `std::ranges` 投影，定长字节转换用 `std::bit_cast`；热路径 `[[likely]]`/`[[unlikely]]` 仅在 A/B 压测无回归时保留。
- **禁区边界**：不引入 C++20 协程（与 `libco` 冲突）、Modules、热路径 `std::format` 与 `std::jthread`（macOS 旧 SDK / `clang-tidy` 兼容，后台线程用 RAII `std::thread` + `condition_variable`）；不拆散 [`slot_root.h`](src/cache/slot_root.h)/[`zset_value.h`](src/cache/zset_value.h) 的 D007 单块紧凑布局。

## 修改与验证

- 遵循用户目录 `~/.agents/AGENTS.md` 的文件访问边界、设计范围控制、工程流程、复核与提交授权规则。
- 维护边界时从规则归属处修改：协议改动核对 [`RespCodec`](src/protocol/resp_codec.h)、网络入口与协议集成用例；命令改动核对分派的读写分类、副本读检查与复制重放；存储改动核对槽锁、EBR、序号与过期语义；复制改动核对主节点批次、线协议、副本应用及客户端可见性。
- 每次提交代码前，必须在仓库根目录运行全量 `make test` 确认全部提交前门禁通过（可通过 `make install-hooks` 安装 [`scripts/hooks/pre-commit`](scripts/hooks/pre-commit) 在 `git commit` 前机械触发）。`make test` 通过 [`scripts/run_test_gate.py`](scripts/run_test_gate.py) 按快失败分层并发强制执行：阶段 1 先跑 `test-fast`（`-Werror` + Clang `-Wthread-safety`/`-Wdangling`/`-Wdangling-gsl`/`-Wshorten-64-to-32`/`repl_frame.cpp`·`binlog.cpp`·`parse_utils.cpp`·`glob_match.cpp` `-Wunsafe-buffer-usage` + `CACHE_SERVER_HARDEN=ON` + 16 项并发 CTest + 带精确内容哈希增量缓存的 `scripts/lint.sh all build`），通过后并发执行阶段 2 全部独立轨道：`test-debug-stl`、`test-trap`（`CACHE_SERVER_TRAP_UB=ON`）、`spec-proof`（Lean 4）、`spec-genmc`（4 模型并发 Docker RC11 & ARMv8 槽读与 SPSC 退休环）、`spec-chaos` + `spec-diff-redis`（外部 Docker Redis 黑盒差分）、`test-asan-ubsan` + `spec-chaos-asan-ubsan`、`test-tsan` + `spec-chaos-tsan`、`test-integer`（Clang）、`spec-fuzz`（`build-fuzz/` 并行增量构建 + 只读种子库 `tests/formal/fuzz_corpus/` + libFuzzer），以及非 Linux 宿主机同步并发执行的 `test-linux`（[`scripts/test_linux_docker.sh`](scripts/test_linux_docker.sh)，Ubuntu 24.04 Clang + libstdc++ 容器内受控并发全套验证；Linux ASan/UBSan/TSan 下仅禁用第三方子模块测试 `thirdparty/libco` 的 `test_runtime_boundaries`，其余全部 `cache_server` 测试满血执行；与构建变体无关的 `lint_self_test` 与 `compare_cache_servers_test` 仅在基础 Release `test-fast` 执行；配套并行 CI 配置见 [`.github/workflows/ci.yml`](.github/workflows/ci.yml)，另含 Linux GCC 与独立 Redis 差分 job）。按需生成源码覆盖率快照可运行 `make coverage`。开发期快速自测可用 `make test-fast`、`make format`、`make lint`，但不替代提交前 `make test`。[构建说明](README.md#构建) · [测试与 Lint 说明](README.md#测试与-lint) · [Redis 6.2 命令兼容范围](tests/redis/unit/manifest.json)
- 复制一致性变更同时核对 [C++ 回归用例](tests/replication_regression_test.cpp)、[主从进程集成用例](tests/replication_integration_test.sh)、[黑盒故障/快照集成用例](tests/replication_fault_test.py) 与 [对抗式黑盒复制用例](tests/replication_adversarial_test.py)；比对工具单测入口为 `python3 -B tests/compare_cache_servers_test.py`。
- 上述形式化与黑盒寻错目标均可单独复跑（[验证说明](README.md#形式化协议证明与黑盒寻错检验) · [D006](DECISIONS.md#d006-精简-lean-4-形式化证明至单文件复制协议规范并以三类无耦合黑盒工具主攻生产缺陷)）。
- 热点变更可按 [性能压测](README.md#性能压测) 使用 [`benchmark/run_compare.py`](benchmark/run_compare.py) 对照相同负载。
