# cache_server 仓库指南

本仓库是 C++17 内存键值缓存服务，通过本地 TCP 提供 Redis RESP2 命令子集，支持字符串、哈希、集合、有序集合、过期、扫描和异步主从复制。每个进程从空缓存启动，主节点是写入事实来源，副本维护自己的内存副本。

- [中文架构图](architecture.html) 展示分层总图、客户端请求、槽内发布、过期和主从复制，并链接各条链路的源码。
- [README.md](README.md) 维护支持的命令、启动参数、构建和运行验证入口。

## 当前架构

| 模块 | 职责与状态归属 |
| --- | --- |
| [进程与网络](src/net/server.cpp) | `main` 创建 `CacheEngine`、角色对应的复制器及后台线程。`Server` 监听 `127.0.0.1`，接收连接后设置非阻塞与 `TCP_NODELAY`，经 `FdNotifier` 轮询分发给工作线程。工作线程持有待处理 fd 队列和按需创建并复用的 libco 连接协程池（上限由每线程连接协程数控制），通过持久 `co::FdWatcher` 和绕过 hook 的原始非阻塞读写驱动 I/O，协程池打满时由结束连接的协程直接接手排队 fd；macOS 多工作线程场景在事件循环末尾运行受速率与流水线护栏约束的自适应滞回批合并以降低 `kevent` 唤醒争用。[D002 网络与协议热路径决策](DECISIONS.md#d002-网络层改用持久-fdwatcher去-hook-原始读写fdnotifier-与零拷贝-resp-视图路径) |
| [RESP 编解码](src/protocol/resp_codec.cpp) | 每条连接持有 `RespCodec`，通过 `PrepareReadBuffer` / `CommitReadBytes` 支持 `RawRead` 零拷贝直读入内部缓冲，对固定形态 `GET` 与三参数纯 `SET` 走内联快路径，其余命令单遍零拷贝拆出完整的 bulk string 视图数组并在批末压紧。响应经几何预留的快速编码路径（短 bulk 单次拼装、连续 `SET` 批量 `+OK\r\n`）写入复用输出缓冲后按请求顺序回写。[D004 零预算关日志与 RESP2 快路径](DECISIONS.md#d004-零-binlog-预算关闭槽写日志并引入固定形态-resp2-getset-快路径) |
| [命令分派](src/command/command_dispatcher.cpp) | `CommandDispatcher` 持有命令注册、读写分类和参数数量检查。各命令处理类型、参数和响应语义，经 `CacheEngine` 访问数据。主节点在网络层将 `CACHE.REPL HELLO` 分流到复制器。 |
| [缓存与日志](src/cache/hash_slot.cpp) | `CacheEngine` 按 `FNV-1a 64 % 100003` 路由，将 781 KiB 原子热根数组 `hot_roots_`（指向不可变 `SlotRoot{ObjectMap, published_seq}`）与冷槽数组 `HashSlot`（`write_mutex_`、`slot_seq_`、`BinlogBuffer`）分离，并由非对称 EBR（[`EbrDomain`](src/cache/ebr.h)，每线程 4-Epoch 独立环形队列 + 细水长流回收，Linux 非 TSan 自动启用 `SYS_membarrier`）保护全部无锁读与 `Snapshot()`。`HashSlot` 通过 `MutateKey` 在写入生效且开启日志时延迟构造 `BinlogRecord`。`RedisObject` 持有类型、值及绝对过期时间。[D005 热冷分离与 EBR 无锁批读](DECISIONS.md#d005-热冷槽分离非对称-ebr-无锁批读与零拷贝接收) |
| [过期清理](src/expire/expire_sweeper.cpp) | 读取时按请求时间过滤过期对象。主节点后台按槽轮转，删除前在写锁下再次检查，删除成功后追加单键 `DEL` 日志。 |
| [主节点复制](src/repl/master_replicator.cpp) | `MasterReplicator` 持有副本会话、各槽确认位置和发送进度。根据已发布序号和保留日志选择增量或槽快照。后台维护按最小确认位置和全局保留预算裁剪日志；当 `--binlog-budget=0` 时直接关闭各槽写日志并清空缓冲，跳过后台扫描，副本通过槽快照收敛。 |
| [副本轮询](src/repl/replication_link.cpp)与[应用](src/repl/slave_replicator.cpp) | `PollReplicaOnce` 主动连接主节点并逐帧交给 `SlaveReplicator`。后者持有会话、各槽已应用序号和可读状态，并串行化复制应用与副本客户端读。 |

### 关键行为与边界

- 主节点固定形态连续 `GET` 经 `RespCodec::TryNextFastCommand` 聚批送入 `CacheEngine::GetBatchVisit`（单次 `EbrGuard` + 32 键分块 4 路展开哈希预取 `hot_roots_` 与 `SlotRoot`）并直写输出缓冲，纯 `SET` 经 `SetPlainString` + 批量 `+OK\r\n` 回写；其余普通请求沿 `Server` → `RespCodec` → `CommandDispatcher` → `CacheEngine` → `HashSlot` 执行，`Response` 经 `PackResponse` 沿原 TCP 连接返回。副本请求先经 `SlaveReplicator::ExecuteReadViews`。主节点命令只等待本地执行和响应写出，复制进度独立推进。
- `HashSlot` 在槽写锁下串行化变更。主节点先构造不可变 `SlotRoot{ObjectMap, published_seq}`，再追加内存日志并原子发布到 `hot_roots_`，旧根交由 `EbrDomain` 延迟回收；读路径与 `Snapshot()` 无锁捕获同一 `SlotRoot`。跨槽命令逐键或逐槽操作。
- 每个小型 HASH、SET 或 ZSET 在一个按键排序的不可变字节块中保存条目。HASH、SET 和 ZSET 批写在命令执行期间借用请求字节，新版本拥有写入的数据。空集合和紧凑集合的批写、批删直接构建最终版本。条目数或含头部字节数超过默认上限（128 条、4096 字节）时晋升为 **8 路位图压缩持久化 Hash-Trie + 紧凑叶（每叶默认 ≤32 条、≤2048 B）**，批写与快照解码按桶递归合并以单次提交受触及路径，删空后重新选型。晋升后的 `HASH`/`SET` 直接按哈希序遍历（符合 Redis 契约），`ZRANGE BYLEX` 与 `CACHE.SNAPSHOT.V1` 快照编码在冷路径排序以维持契约与线协议兼容。持有旧版本即可继续读取原字段视图和分数。[存储策略](src/cache/redis_object.h) · [D001 小集合紧凑存储](DECISIONS.md#d001-小集合使用单块字节存储超限后晋升为-avl) · [D003 大集合 Hash-Trie 决策](DECISIONS.md#d003-大集合晋升改用-8-路持久化-hash-trie-与紧凑叶叠加槽层透明查找与延迟日志)
- 对象过期使用 Unix 纪元微秒。主节点增量日志携带写入时刻和绝对截止时刻。副本按主节点写入时刻重放，恢复绝对截止时刻，并按读取时刻判断对象是否可见。随机弹出 `SPOP` 在弹空集合时记录 `DEL`，否则记录实际成员对应的 `SREM`，使重放结果确定。
- 复制协议由 [`repl_frame.h`](src/repl/repl_frame.h) 和 [`repl_frame.cpp`](src/repl/repl_frame.cpp) 定义。副本发送 `CACHE.REPL HELLO`，主节点返回 `BEGIN`、零或多条 `LOG` / `SNAPSHOT` 和 `DONE`。`DONE` 是本批的逐槽目标，只有达到目标且无需快照的槽才可进入 `Online`。后续 `HELLO` 上报应用位置。
- 副本关闭本地 binlog 并拒绝客户端写入。开启 `--replica-reads` 后只读 `Online` 槽。`MGET`、`EXISTS` 检查所有目标槽，`SCAN` 检查走到的槽。遇到同步中的槽返回 `TRYAGAIN`。主节点不可达时副本无法推进，已上线且未因同步状态变化而下线的槽仍可能返回滞后值。

## 修改与验证

- 遵循 `~/.codex/AGENTS.md` 的访问边界、设计范围和工程流程。首次修改代码前说明方案并取得明确确认。新增或改变可观察行为时，先用独立用例复现，再用同一用例验收。纯重构在前后运行同一组相关检查。
- 维护边界时从规则归属处修改。协议改动核对 [`RespCodec`](src/protocol/resp_codec.h)、网络入口和协议集成用例。命令改动核对分派的读写分类、副本读检查和必要的复制重放。存储改动核对槽锁、序号和过期语义。复制改动核对主节点批次、线协议、副本应用及客户端可见性。
- 每次提交代码前，必须在仓库根目录运行 `make test`，确认所有测试与 Lint 门禁通过后再提交。该命令在严格编译器告警（`-Werror`，隔离 `thirdparty/`）下构建项目，通过 CTest 运行 C++ 用例、Redis 兼容用例、复制集成用例、数据比对工具单元测试、Lint 自测用例和已注册的 libco 用例，并执行 `make lint`（`.clang-format` 格式校验与 `.clang-tidy` 静态分析）。日常格式化与单独检查可运行 `make format`、`make lint`；涉及内存安全、并发或未定义行为变更时可运行 `make test-asan`、`make test-ubsan`、`make test-tsan` 或 `make test-sanitizers`。[构建说明](README.md#构建) · [测试与 Lint 说明](README.md#测试与-lint) · [Redis 6.2 命令兼容范围](tests/redis/unit/manifest.json)
- 复制一致性变更同时核对 [C++ 回归用例](tests/replication_regression_test.cpp) 与 [主从进程集成用例](tests/replication_integration_test.sh)。比对工具有独立入口 `python3 -B tests/compare_cache_servers_test.py`。热点变更可按 [单线程压测](README.md#单线程压测) 对照相同负载。
- 每次修改实现后对照源码核对 [architecture.html](architecture.html)，在同一变更更新受影响部分。架构事实变化时同步更新本总览。使用、配置和验证契约维护在 [README.md](README.md)。重大架构决策与重大延期在首次需要时记录到根目录 `DECISIONS.md`，并从相关架构说明链接对应条目。
