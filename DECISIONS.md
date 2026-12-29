# 架构决策

## D001 小集合使用单块字节存储，超限后晋升为 AVL

2026-12-10 已采纳。适用范围为每个 HASH、SET 和 ZSET 的内容。键空间仍由各槽的不可变 AVL 管理。

短集合原先为每个成员分配 AVL 节点，长字段和值还需分别分配字符串。小集合用一个引用计数块持有有序字节、偏移表和 ZSET 的分数。写入产生新版本。读取者持有版本期间，字段视图和分数指针保持有效。逐项保存 `PackedString` 的候选布局会保留长串的独立分配和析构成本。

条目数和含头部的块字节数各有一个编译期上限。写入超过任一上限时，从有序条目直接构造平衡 AVL，随后按路径复制。非空树经删除后保留树表示，以避免边界附近反复重建。删空后，下次写入重新选择表示。空集合和紧凑块上的批写只构建一个最终版本，树上的批写沿用逐项更新。该选择保持 `RedisObject` 为 40 字节，命令、binlog 和 `CACHE.SNAPSHOT.V1` 继续使用既有表示。

三类集合均已接入，默认上限为 **128 条、4096 字节**，恰好达到上限仍用紧凑块。macOS arm64 上对 12 种条数与字节组合各测六轮，以活跃堆和命令耗时等权选择。单次跨界插入需要重建整棵树，其延迟曾记录于 `bench/collections/RESULTS.md`（该历史基准目录已于提交 `aa515ec` 移除）。小集合以不超过 8 条为线性查找界限，再大使用二分。[存储实现](thirdparty/cpp_util/immutable_container/include/immutable_container/adaptive_immutable_tree.h) · [快照兼容用例](tests/snapshot_codec_test.cpp)

更改阈值需要重编译。回退存储实现只需替换进程二进制，各进程启动时重建内存状态。若实际写入分布、分配器或长时间持有的小集合快照显著改变，按相同负载重测复制开销、峰值和回收后的活跃堆，再考虑调整阈值或降级策略。

2026-12-10 复测。首次计时为恢复样本保留了旧槽根，将普通写入在命令返回前释放旧版本的成本移出了窗口。修正后的阈值扫描对每种策略使用独立预填的集合，将回收计入普通写耗时。持有快照的写入在三版本配对实验中单列。12 组策略各运行六轮，HASH、SET 和 ZSET 的最低综合分仍在 128 条、4096 字节（原复测负载与结果见提交 `aa515ec` 前的 `bench/collections/RESULTS.md`）。

2026-12-10 部分替代说明：小集合单块紧凑存储（128 条 / 4096 字节上限）保持有效；超限后的晋升数据结构由平衡 AVL 替换为 8 路持久化 Hash-Trie + 紧凑叶，详见 [D003 大集合晋升改用 8 路持久化 Hash-Trie 与紧凑叶，叠加槽层透明查找与延迟日志](#d003-大集合晋升改用-8-路持久化-hash-trie-与紧凑叶叠加槽层透明查找与延迟日志)。

## D002 网络层改用持久 `FdWatcher`、去 hook 原始读写、`FdNotifier` 与零拷贝 RESP 视图路径

2026-12-10 已采纳（Phase 1 与 Phase 2 均已实施；Phase 2 已于 2026-12-29 移除）。适用范围为 [src/net/server.cpp](src/net/server.cpp)、`src/net/adaptive_coalescer.h`（已移除）、[src/protocol/resp_codec.cpp](src/protocol/resp_codec.cpp) 与网络入口命令分派路径。

`benchmark/REPORT.md` 显示在 `B1 GET d1`（2 线程、100 连接、流水线深度 1）下，`cache_1w` 吞吐仅为 56.7k QPS（`avg 1.756 ms`、CPU 49.6%、`8.75 µs/op`），`cache_4w` 达 `13.95 µs/op`。对运行中的 `cache_1w` 执行 macOS `sample` 剖析（1,781 个工作线程样本）表明：一次性 `co_poll` 内的 `::poll(0)` 占 52.0%（926 样本）、`EpollCtx::add` 的同步 `kevent(EV_ADD)` 与哈希表分配占 9.0%（160 样本）；短读后多余 `read -> EAGAIN` 占 ~10%；开启 `co_enable_hook_sys()` 使每次 `read`/`write` 争抢全局 `g_hook_fd_mutex`；`ReapFdsRoutine` 以 1 ms `poll(nullptr, 0, 1)` 轮询唤醒；次级热路径中 `UnpackBulkArray` 每条命令调用两次 `redis::UnpackOne`（2×3 KiB `memset`），每条命令拷贝 `vector<string>`，每轮新建超出 libc++ 22B SSO 的 `std::string out`。

参照同机 `redis_proxy`（D010 / D011）演进经验，决定保留 libco 协程模型并实施以下改造：

1. **网络 I/O**：移除 `server.cpp` 中全部 `co_enable_hook_sys()` 与 `co_accept()`，改用 `::accept()`、`SetNonBlocking`、`SetTcpNoDelay` 与经 `dlsym(RTLD_NEXT)` 解析的 `RawRead`/`RawWrite` 绕过 libco hook 与全局锁；监听、连接读写及工作线程通知全部切换为 `thirdparty/libco` 持久 `co::FdWatcher`（关闭 fd 前严格先 `detach()`，`co_poll` 仅保留用于 `EMFILE`/`ENFILE` 50 ms 退避）；`ReapFdsRoutine` 改用 `conn_util::FdNotifier` 事件唤醒，协程池打满时由结束连接的 `ConnectionRoutine` 通过 `TryPopPendingFd()` 直接接手排队 fd；短读（`ret < 16 KiB`）后下轮先走 `watcher.waitRead` 消除必返 `EAGAIN` 的探测读；每协程复用 `out`（64 KiB 保留上限）与 `args`（256 容量保留上限）。
2. **协议与分派**：`UnpackBulkArray` 改写为单遍零 `memset` 扁平 bulk-array 解析，小数组（`count <= 16`）跳过 `/ 6` 提前截断以立即拒绝短非法尾元素，大数组保留 `accept` 先验拒绝与防内存放大检查；`RespCodec` 引入 `read_offset_` 游标、`NextCommandViews()` 与批末 `Compact()`（64 KiB 保留上限），`CommandDispatcher::ExecuteReadOnly` 与 `SlaveReplicator::ExecuteReadViews` 均直接消费 `string_view`，仅 `CACHE.REPL` 分支按需构造 `vector<string>`。
3. **延期决定（Phase 2：macOS 多 Worker 自适应 `nanosleep` 批合并）**：`cache_server` 无后端 Redis 转发跳数，本次暂不引入 `redis_proxy` D011 中的 macOS `nanosleep(50–125 µs)` 批合并窗口，以避免给低延迟/高流水线路径引入定时启发式复杂度。

**实测对照**（Apple M5 Max, macOS arm64, Release, `CACHE_SERVER_USE_JEMALLOC=OFF`, `benchmark/run_compare.py --groups B`, 200K 16B/16B 键，全部场景 `failed = 0`）：`B1 GET d1` 中 `cache_1w` 从 56.7k → **260.3k QPS（4.59×）**、`avg 1.756 → 0.337 ms`、CPU `49.6% → 101.2%`（`8.75 → 3.89 µs/op`，对齐同机 `redis` 的 271.4k QPS / `3.66 µs/op`），`cache_2w` 从 100.1k → **341.0k QPS（`avg 0.225 ms`）** 反超单线程 `redis`；`B5 GET d1` 固定 40k QPS 下 `cache_1w` CPU 从 `46.0% → 28.4%`（`redis` 27.7%）；`B2 GET d64` 中 `cache_1w` 从 1.33M → **2.37M QPS（+78%）**，`cache_2w` 达 **4.99M QPS**。`sample` 复查确认 `::poll(0)`、`kevent(EV_ADD/DEL)` 与 `g_hook_fd_mutex` 采样全部归零。

**复核触发条件**：实测观察到 `cache_4w` 在 `B1 GET d1`（268.6k QPS / 305.3% CPU / `11.37 µs/op`）低于 `cache_2w`（341.0k / 195.4% / `5.73 µs/op`），呈现与 `redis_proxy` D011 类似的 macOS XNU 多 Worker 回环锁与 `kevent` IPI 现象。若生产或压测目标明确要求在 macOS 上以 `4+` Worker 跑非流水线 `d1` 且需压低多核 CPU，再按同机 `4w` `sample` 证据单独评估是否引入平台专属自适应批合并；回退只需还原网络与协议编解码层，无数据格式或线协议兼容性影响。[网络实现](src/net/server.cpp) · [协议解析](src/protocol/resp_codec.cpp) · [网络回归用例](tests/server_io_test.py)

**独立复核**：独立只读审查者（[Independent Code Reviewer](conversation://5f34d4b4-997a-4d8d-aa3d-123229321520)）核对了网络 I/O、fd/watcher 生命周期、`FdNotifier`/协程饱和交接、RESP 解析边界、测试与架构文档；首轮检出的 1 项 P1（池化协程复用 `args` 无容量上限）、1 项 P2（小数组短非法尾元素误判 `kNeedMore`）与全部 4 项 P3 建议均已修复并通过全量 `ctest`（12/12）复验，最终结论 **Approve**，待修复项为零。

2026-12-10 Phase 2 修订（macOS 多 Worker 自适应事件批合并）。对 Phase 1 后的 `cache_4w` 在 `B1 GET d1` 下执行 `sample` 剖析（4 Worker 合计约 6,800 样本），确认 ~95.6% 耗时仍在内核 `write`（2,182）、`read`（2,027）与 `kevent`（~1,938，28.5%，对比 `1w` 仅 4.7%），全部用户态仅 ~4.4%。据此在 `#if defined(__APPLE__)` 且 `worker_count > 1` 路径下通过 `co::co_eventloop(&Worker::OnLoopTick, this)` 接入 `AdaptiveCoalescer`（原 `src/net/adaptive_coalescer.h`）滞回批合并（非 Apple 平台不编译该状态；单 Worker 不注册事件循环回调与睡眠）。相较 `redis_proxy` D011，新增两项保护护栏：以完整 tick 周期（含自身睡眠，避免自锁）计算每事件到达间隔（阈值 `22 µs/event`）防止 `B5/B7 40k` 等开环低速延迟劣化，并在 `commands > io_events * 2` 时立即退零保护 `d64` 流水线。

同机两轮调优实测（`benchmark/run_compare.py --groups B`, 200K 键, 全场景 `failed = 0`）：第 1 轮（`24 / 50–125 µs / 30 µs/event`，不含睡眠计时）使 `cache_4w` `B1 GET d1` 升至 295.5k QPS、CPU 305.3% → 176.3%，但 `cache_2w` 在 `B5 40k` 出现速率护栏自锁（`0.016 → 0.105 ms`）；第 2 轮修正为完整 tick 周期计时并收敛为 **`16 / 25–75 µs / 22 µs/event`** 后，`cache_4w` `B1 GET d1` 达 **312.3k QPS（+16.2%，反超同机 `redis` +16.0%）/ `avg 0.248 ms` / CPU `232.3%`（`7.44 µs/op`）**、`B3 SET d1` 达 **301.4k QPS / `avg 0.257 ms` / CPU `254.5%`**，`cache_2w` 保持 **335.4k QPS / `0.233 ms` / CPU `184.9%`** 且 `B5/B7 40k` 恢复至 **`0.016–0.017 ms`（p99 `0.029–0.033 ms`）**，`cache_1w`（266.8k）与 `B2/B4 d64`（`4w` 5.00M GET / 3.94M SET）零劣化；补充低并发验证 `4w + 1c @ 100 QPS`（`avg 0.087–0.095 ms`）与 `4w + 100c @ 20 QPS`（`avg 0.154–0.166 ms`）均 0 失败 0 丢弃。若未来迁移至 `io_uring` 或高并发 XNU 调度变化导致合并窗口收益消失，移除 `#if defined(__APPLE__)` 回调即可零风险回退（原状态机实现 `src/net/adaptive_coalescer.h` 与单测 `tests/server_coalescer_test.cpp` 已于 2026-12-29 移除）。

**Phase 2 独立复核**：独立只读审查者（[Phase 2 Independent Reviewer](conversation://910d56d6-f709-489d-8825-4252fa05c0ee)）核对了 `AdaptiveCoalescer` 边界与溢出安全、完整 tick 周期防自锁、`ActiveConnectionGuard` 生命周期、非 Apple 编译隔离、`libco` `co_eventloop` 协作及文档同步，结论 **Approve**（0 Critical / 0 P1 / 0 P2，已顺手采纳参数命名与注释打磨建议）。

2026-12-29 默认策略修订：为面向低延迟交易场景默认消除人工微秒级批合并睡眠，macOS `AdaptiveCoalescer` 先调整为默认关闭（D007），随后经全仓复杂度审查确认该平台专属路径无实际调用方且在 macOS `d1` 下 `2w` 无合并已优于 `4w` 合并，故按原回退条件彻底移除 `AdaptiveCoalescer`、`--coalesce`/`--no-coalesce` 及 `server.cpp` 中的 `#if defined(__APPLE__)` 合并钩子与 `tests/server_coalescer_test.cpp`。Phase 1 网络与协议改造保持有效。

## D003 大集合晋升改用 8 路持久化 Hash-Trie 与紧凑叶，叠加槽层透明查找与延迟日志

2026-12-10 已采纳（Phase 1 与 Phase 2 均已实施；部分替代 [D001](#d001-小集合使用单块字节存储超限后晋升为-avl) 超限后的 AVL 表示）。适用范围为每个 HASH、SET 和 ZSET 的大集合存储以及 [HashSlot](src/cache/hash_slot.h) / [ObjectMap](src/cache/redis_object.h) 读写热路径。

`benchmark/REPORT.md` 显示 8 元素向 10,000 元素切换时，`cache_1w` `HSET d64` 单请求 CPU 由 `1.152 → 2.761 µs/op`（`+140%`），`HGET d64` 由 `0.690 → 1.172 µs/op`（`+70%`），Hash 稳态内存达 `130.9 B/elem`（Redis `hashtable` 为 `73.7 B/elem`）。根因为两层叠加：(1) 10,000 元素 AVL 树高 ~14，且 `PackedString::kInlineCapacity = 14 < 16 B`，每次 `HSET` 路径复制 14 个祖先节点时深拷贝未改动祖先键/值，触发约 42 次 `malloc`/`free` 与 ~56 次原子引用计数操作，读路径也需 ~14–28 次指针跳转；(2) 外层 `ObjectMap` 原使用 `std::less<PackedString>` 导致每次读写 `>14 B` 键名都堆分配临时 `PackedString`，写命令在进槽前提前构造 `BinlogRecord`，且 `ImmutableTree::WriteNode` 按 `const&` 拷贝而非移动 `RedisObject`。

决定保留 [D001](#d001-小集合使用单块字节存储超限后晋升为-avl) 的小集合单块 `CompactBlock`（≤128 条、≤4096 B）与完全无锁读/零阻塞快照并发模型，实施两项改造：

1. **外层槽与命令热路径（Phase 1）**：`ObjectMap` 切换透明比较器 `PackedStringLess`，为 `ImmutableTree`/`ImtMap` 补充 `SetAs`/`EraseAs` 与右值转发；`HashSlot` 新增 `MutateKey` 以只读借用当前槽内 `RedisObject*` 并在 `log_writes_ && changed` 时延迟构造 `BinlogRecord`，为 `RedisObject::WithDeadline` 增加右值重载消除多余拷贝。
2. **大集合存储（Phase 2）**：在 `thirdparty/cpp_util/immutable_container` 新增 [AdaptiveImmutableHash](thirdparty/cpp_util/immutable_container/include/immutable_container/immutable_hash_trie.h)。超限后晋升为 **8 路（3-bit）位图压缩持久化 Hash-Trie + 紧凑叶子（`LeafMaxEntries = 32`、`LeafMaxBytes = 2048`、`uint32_t` 偏移）**。分支与叶子共用单一 `16 B` 无虚表 `TrieNode` 头部，`AdaptiveImmutableHash` 句柄保持 `16 B`、`RedisObject` 保持 `40 B`。批量读写（`SetBatchViews`/`InsertBatchViews`/`EraseBatch`）与快照解码（`FromEntryViews`）采用按哈希桶递归合并构建，整批只复制受触及路径一次；超大单值独占单条目叶子，64 位哈希碰撞在 `shift > 60` 后退化为叶子内有序存储；叶子删空折叠单叶分支，集合删空后重新按 D001 选型。
3. **顺序契约与兼容**：晋升后的 `HASH`/`SET` 遍历改为哈希序（与 Redis 协议一致）；冷路径 `CACHE.SNAPSHOT.V1` 编码（非紧凑态排序输出）与 `ZRANGE BYLEX`（过滤后按成员字典序排序）保持 100% 兼容。
4. **延期决定（Phase 3：独占路径 `rc == 1` 就地变更 + 短锁点查）**：Phase 1 + Phase 2 保持现有纯持久化无锁读模型已消除 8 → 10K 规模衰减并使 4 核写吞吐全面反超单线程 Redis；若未来业务进一步要求单核大集合写逼近 Redis `0.59 µs/op`，可在同一 Hash-Trie 结构上评估引入全链路 `rc == 1` 就地修改与短锁点查。

**定参与实测对照**（Apple M5 Max, macOS arm64, Release, `CACHE_SERVER_USE_JEMALLOC=OFF`）：
- 微基准扫描 4/8/16 路与叶子上限（1K / 10K / 100K，普通写窗口内计入旧版本释放）：`8-way leaf=32/2K` 在 10K 下读 `57.7–65.5 ns`（AVL `97.7–104.7 ns`）、写 `201.6–213.5 ns`（AVL `915.1–960.0 ns`，**4.5×–4.8×**）、活跃快照写 `205.4 ns`、堆 `44.8 B/elem`（AVL `95.1–96.8 B/elem`），且在 100K 下写速（`323.4 ns` vs AVL `1409.1 ns`）与堆密度（`45.4 B/elem`）均最优，选作默认策略。
- 端到端压测（`benchmark/run_compare.py --groups A,C,D`，含当前工作树已有的 D002 网络/协议改动）：8 → 10K 规模切换衰减从 `HSET +140%` 收敛为 **`+1.8%`**（`0.880 → 0.896 µs/op`），`HGET 10K d64` 达 `2.49M QPS`（`1w`, `0.403 µs/op`）/ `5.00M QPS`（`4w`），`HSET 10K d64` `1w` `1.15M QPS`（`0.896 µs/op`）/ `4w` **`2.10M QPS`**（反超 Redis `1.69M`），`SADD 10K d64` `1w` `964k QPS`（`1.073 µs/op`）/ `4w` **`2.11M QPS`**（反超 Redis `1.55M`）；稳态内存 `A2-L Hash 10K` 由 `130.9 → 76.4 B/elem`（Redis `73.7`），`A3-L Set 10K` 由 `94.6 → 44.1 B/elem`（低于 Redis `57.4` 23%）。

**回退与复核条件**：回退只需将 [redis_object.h](src/cache/redis_object.h) 的集合别名切回 `AdaptiveImmutableTree`，不涉及持久化格式或线协议变更。若后续需要高频大集合字典序范围遍历（而非仅 `ZRANGE BYLEX`）或单核写进一步下探至 `<0.6 µs/op`，再按实测决定是否引入有序多路树或 Phase 3 独占就地写。[容器实现](thirdparty/cpp_util/immutable_container/include/immutable_container/immutable_hash_trie.h) · [容器单测](thirdparty/cpp_util/immutable_container/tests/immutable_hash_trie_test.cpp) · [并发快照测试](tests/hash_slot_test.cpp)

**独立复核**：独立只读审查者（[Independent Code Reviewer](conversation://1709d645-170d-4f77-a219-e2229d0d96b8)）核对了 `immutable_hash_trie.h` C++17 生命周期/对齐/溢出安全/折叠不变量、`HashSlot::MutateKey` 并发与 binlog 原子性、全部 Redis 命令与快照编解码兼容及文档同步，结论 **Approve with minor notes**（0 Critical / 0 P1）。检出的 1 项 P2（极端全 64 位哈希碰撞叶子写入时高度 `1 ↔ 22` 抖动，已以 `CanCollapseLeaf` 门控修复并补测）与 3 项 P3（晋升后 `ZRANGE BYLEX` / `BYLEX REV LIMIT` 回归用例、单条超 2 GiB 快速失败、`ImmutableTree::SetAs`/`EraseAs` 独立单测）均已落实并通过全量验证。

## D004 零 Binlog 预算关闭槽写日志并引入固定形态 RESP2 `GET`/`SET` 快路径

2026-12-15 已采纳。适用范围为 [MasterReplicator](src/repl/master_replicator.cpp)、[CacheEngine](src/cache/cache_engine.h) / [HashSlot](src/cache/hash_slot.h)、[RespCodec](src/protocol/resp_codec.cpp) 与 [Server::ProcessInput](src/net/server.cpp)。

在 Linux ARM64 与 macOS ARM64 `proxy-benchmark` 对照剖析中发现两项高收益瓶颈：(1) `--binlog-budget=0` 仅依赖后台每秒 `MasterReplicator::Maintain()` 事后裁剪，`HashSlot::log_writes_` 仍保持开启，导致高吞吐写入期间每条命令构造并缓存 `BinlogRecord`（`B4 SET d64` 峰值 1.8–2.6 GiB、`4KB SET` 峰值 5.0 GiB、`p99 167 ms`），拖累写吞吐并在停止突发后引发尾延迟抖动；(2) 主节点高频 `GET` 与三参数纯 `SET` 仍走通用 `ParseFlatBulkArray`（多次 `memchr` + `std::vector<string_view>`）→ `CommandDispatcher` 二分查找 → `RedisObject` 深拷贝 → `Response` 临时 `std::string` → 多次 `push_back`/`append`。

决定在不改变任何 RESP2 线协议、错误处理、TTL 或主从复制语义的前提下实施两项改动：

1. **零预算关闭槽写日志**：`CacheEngine` 新增 `SetBinlogEnabled(bool)`；`MasterReplicator::SetGlobalBinlogBudget(0)` 立即关闭全部 100,003 槽的 `log_writes_` 并清空既有 `BinlogBuffer`，同时将滞后副本槽标记 `need_snapshot = true`，`CollectGarbage()` 与 `EnforceBudget()` 在 `!binlog_enabled_` / `budget == 0` 时直接返回；恢复正预算时重新开启。`published_seq` 正常推进，副本仍经槽快照完整收敛。`budget > 0`（含默认 64 MiB）行为不变。
2. **固定形态 RESP2 快路径与快速响应编码**：`RespCodec::TryNextFastCommand()` 对 `*2\r\n$3\r\nGET\r\n...` 与 `*3\r\n$3\r\nSET\r\n...` 走内联解析（严格校验 `max_bulk_bytes` / `max_array_elements` 与无符号溢出边界，任何不完整或异常均无副作用回退 `NextCommandViews`）；`HashSlot::VisitString` 对 `<= 4096 B` 字符串在 `value_mutex_` 内直接回调写入响应缓冲、对 `> 4096 B` 仅 O(1) pin 住不可变 `ObjectMap` 根并在释放锁后读取（全程零字符串深拷贝与零 `Response` 分配）；`HashSlot::SetPlainString` 复用 `MutateKey`；`AppendBulkStringFast`（`< 100 B` 栈上单次拼装、`>= 100 B` 几何预留防二次扩容退化）、`AppendOkRun`（连续纯 `SET` 批量 `memcpy` `32 × "+OK\r\n"`）并统一用于 `PackResponse`。主节点单批复用 `batch_now_us`；副本路径保持 `SlaveReplicator::ExecuteReadViews` 不变。

**实测对照**（`proxy-benchmark`，全部 `failed = 0`）：
- **原生 macOS ARM64**（Apple M5 Max，`benchmark/run_compare.py --groups A,B`）：`A1 String 200K` 峰值物理内存 `406.55 → 49.25 MiB`（**-87.9%**，稳态 `167.2 → 49.25 MiB`、`129.3 B/key`）；`A1 String 1M` 峰值 `552.0 → 147.69 MiB`（**-73.2%**）；`B2 GET d64` 单核 `cache_1w` `2.92M → 4.95M QPS`（**+69.5%**，`0.347 → 0.204 µs/op`，单核反超 Redis 3.83M +29%）；`B4 SET d64` `cache_1w` `1.42M → 2.04M`（+44%）、`cache_2w` `2.28M → 2.98M`（+31%，反超 Redis 2.68M）、`cache_4w` `4.45M → 4.95M` 且内存 `1,805 → 496 MiB`；固定 `40k SET` CPU 降至 `27.1%–28.6%`（低于 Redis `29.3%`）。
- **Linux ARM64 容器**（GCC 12.2 Release，`glibc malloc`，无 5M 封顶）：`B2 GET d64` `cache_1w` `2.09M → 2.95M`（+41%）、`cache_4w` `8.86M → 14.87M`（**+67.8%**，`3.66×` Redis `4io`）；`B4 SET d64` `cache_1w` `695k → 1.60M`（**+130%**）、`cache_4w` `3.10M → 7.10M`（**+129%**，`2.56×` `cbtree_4w`、`2.13×` Redis `4io`），RSS `2,610 → 117 MiB`（**-95.5%**）；`S2 4KB SET d16` `cache_4w` `154k → 1.79M`（**11.56×**，`p99 167 → 0.643 ms`，RSS `5,022 → 158 MiB`）；`S2 4KB GET d16` `cache_4w` `3.33M → 4.36M`（+31%）。

**回退条件**：两项改动均无持久化格式或线协议变更，回退只需还原相关源文件。[复制预算](src/repl/master_replicator.cpp) · [槽直读/写](src/cache/hash_slot.h) · [RESP 快路径](src/protocol/resp_codec.cpp) · [网络入口](src/net/server.cpp)

**独立复核**：独立只读审查者（[Independent Optimization Reviewer](conversation://243cd106-5e20-4ddd-9150-d99ee689b226)）逐行核查了全量 diff、锁序与并发安全、RESP2 边界与错误一致性、复制语义及复杂度收敛；首轮检出的 1 项 P1（`AppendBulkStringFast`/`AppendOkRun` 精确 `reserve` 破坏几何扩容，已改为 `ReserveGeometric`）、1 项 P2（`FastParseBulk` 在 `3 <= max_bulk_bytes <= 8` 且含前导零长度时 `limit - digit` 下溢，已加 `digit > limit` 保护并补测）及 4 项 P3 建议（`VisitString` 大值 O(1) pin `ObjectMap` 根、`CollectGarbage` `!binlog_enabled_` 早退、复用 `command::kWrongTypeError`、文档同步）均已落实并经复核与全量门禁复验。

## D005 热/冷槽分离、非对称 EBR 无锁批读与零拷贝接收

2026-12-15 已采纳。适用范围为 [EbrDomain](src/cache/ebr.h)、[SlotRoot](src/cache/slot_root.h)、[CacheEngine](src/cache/cache_engine.h) / [HashSlot](src/cache/hash_slot.cpp)、[RespCodec](src/protocol/resp_codec.cpp)、[Server](src/net/server.cpp)、[MasterReplicator](src/repl/master_replicator.cpp) 与 [main.cpp](src/main.cpp)。

在 D004 之后，Linux ARM64 同容器对照 `cbtree` 显示小值高流水线读（`B2 GET d64` `2.95M` vs `12.66M`，`S1 GET 3B d32` `3.99M` vs `10.21M`）存在 2.6–4.3× 差距，其中 75%–86% 耗在用户态：(1) 100,003 个 `HashSlot` 将热指针与冷互斥锁、`BinlogBuffer` 混排超 L2 容量；(2) 每次 `GET` 与 `Snapshot()` 获取 `value_mutex_` 导致原子 RMW 与 MESI 抖动；(3) 流水线 `GET` 逐键串行访存且 `ConnectionRoutine` 经 16 KiB 栈缓冲二次拷贝入 `RespCodec`。

决定在本期**保持 `ObjectMap` 与第三方容器不变**，先实施低复杂度、全平台受益的无锁读基础设施：

1. **热/冷槽分离与不可变 `SlotRoot`**：`CacheEngine` 独立持有 781 KiB 原子指针表 `hot_roots_[100003]`（L2 常驻）指向不可变 `SlotRoot{ObjectMap, published_seq}`，与冷数组 `HashSlot`（`write_mutex_`、`slot_seq_`、`BinlogBuffer`）分离；彻底移除 `HashSlot::value_mutex_`。写入仍由 `write_mutex_` 串行，先分配 `std::make_unique<SlotRoot>` 再追加 binlog、推进 `slot_seq_` 并以 `seq_cst` 原子发布新根，旧根交由 EBR 回收；`Snapshot()` 与 `PublishedSeq()` 无锁原子捕获同一 `SlotRoot`。
2. **非对称 4-Epoch 每线程 EBR + 细水长流回收（`EbrDomain`）**：64B 对齐的 256 线程槽（超限走 `overflow_readers_` 回退，线程退出经 `ThreadRegistry` 转移至 `orphaned_`，`main.cpp` 周期调用 `engine.TryReclaim()`）；Linux 非 TSan 自动启用 `SYS_membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED)` 使读端 `Enter()` 零硬件屏障，macOS/TSan/受限内核使用成对 `seq_cst` StoreLoad 屏障。每线程维护独立 4-Epoch 环形退休队列与 `ready_to_free`，每次 `Retire()` 仅细水长流释放 1–2 个就绪项（消除全局锁争用及批量释放击穿 glibc 7 槽 `tcache` 的写回归），按 `bucket_epoch + 3 <= cur_epoch` 保证跨线程无锁安全。
3. **32 键分块预取 `GetBatchVisit` 与 `RespCodec` 零拷贝直读**：`Server::ProcessInput` 将主节点连续 `kGet` 聚批（最多 64 键）送入 `CacheEngine::GetBatchVisit`，整批共用 1 次 `EbrGuard`，按 32 键分块 4 路展开 `Fnva64 % 100003` 并依次预取 `hot_roots_` 与 `SlotRoot` 后按序回写；`RespCodec` 改用原始字节缓冲并提供 `PrepareReadBuffer` / `CommitReadBytes`（32 KiB 读窗口、扩容免零填充），`RawRead` 直接写入内部缓冲消除二次拷贝。

**实测对照**（`proxy-benchmark`，全部 `failed = 0`）：
- **Linux ARM64 容器**（GCC 12.2 Release，`glibc malloc`，同环境对比 D004 与 `cbtree-redis --no-sync`）：
  - `S1 GET 3B d32`（100K, 16B/3B）：`1w` `3.99M → 9.43M`（**2.37×**，达 `cbtree_1w` `10.21M` 的 **92.4%**，用户态 `48.8 ns` vs `45.8 ns`）；`2w` `9.76M → 17.36M`（**1.78×**，**96.0%** `cbtree_2w`）；`4w` `15.96M → 29.90M`（**1.87×**，**96.8%** `cbtree_4w` `30.87M`，用户态 `50.0 ns` vs `48.2 ns`）。
  - `B2 GET d64`（200K, 16B/16B）：`1w` `2.95M → 6.83M`（**2.31×**，`345 → 149 ns`）；`2w` `6.56M → 15.68M`（**2.39×**）；`4w` `14.87M → 32.62M`（**2.19×**，达 `cbtree_4w` `41.51M` 的 **78.6%**，内核态 `45.4 ns` 已追平 `cbtree_4w` `44.9 ns`）。
  - `S2 4KB GET d16`：`1w` `0.93M → 1.50M`（**1.61×**，**3.76×** `cbtree`）；`4w` `4.36M → 4.96M`（**2.86×** `cbtree_4w`）。
  - `S2 4KB SET d16`：`4w` `1.79M → 2.05M`（**1.15×** D004，**23.2×** `cbtree_4w`）。
  - `B4 SET d64`（16B/16B）：每写新增 16B `SlotRoot` 及 3-Epoch 延迟释放冷回收，细水长流改造后 `4w` 为 `4.68M`（较 D004 `7.10M` 回落 `-34%`，仍为 `cbtree_4w` `2.77M` 的 **1.69×**）；`B3 SET d1 4w` 提升至 `949k`（**1.34×** `cbtree_4w`）。内存 `G4` 200K 稳态 `110.66 MiB`（`174.2 B/key`，与 D004 持平）。
- **原生 macOS ARM64**（Apple M5 Max，`benchmark/run_compare.py --groups B`）：`B2 GET d64` 单核 `cache_1w` 顶满 **5.00M QPS**（`avg 0.246 ms`、`phys 49.8 MiB`）；`B4 SET d64 4w` `4.92M QPS` 且物理内存 `496 → 171.9 MiB`；固定 `40k` CPU `25.1%–27.2%`。

**后续演进判断**：`S1`（3B 内联值）与 `B2`（16B 堆分配 `PackedString`）的对照定量证明，当前 4w 内核态（`45.4 ns`）已追平 `cbtree`（`44.9 ns`），剩余差距（`B2 4w` 用户态 `77.8 vs 51.1 ns` 与 `B4 SET` 写分配）集中于外层 `ObjectMap` 的 AVL 节点与 `PackedString`（14B 内联上限）堆指针跳转，后续如需继续追平并反超 `cbtree` 的 `B2` 与 `B4`，下一期可引入单块紧凑槽存储（`CompactSlotBlock`）替代纯字符串小槽的外层 `ObjectMap`。

**回退条件**：无持久化格式或复制线协议变更，回退只需恢复 `HashSlot::value_mutex_` 并移除 `ebr.{h,cpp}` 与 `slot_root.h`。[非对称 EBR](src/cache/ebr.h) · [不可变槽根](src/cache/slot_root.h) · [缓存引擎](src/cache/cache_engine.h) · [零拷贝解码](src/protocol/resp_codec.cpp)

**独立复核**：独立只读审查者（[Independent EBR Concurrency Reviewer](conversation://e96fe4ff-02ed-4684-9082-4c99082e3669)）针对 EBR 内存序、生命周期、锁序与零拷贝缓冲边界开展了两轮审查：首轮检出的 2 项 P1（非 `membarrier` 与 overflow 路径缺少成对 `seq_cst` StoreLoad 屏障、`pending[64]` 在 OOM 下的越界风险）及 3 项 P2（`RespCodec` 默认移动破坏不变量、`HashSlot` 分配失败先改 `slot_seq_`/`binlog_buffer_` 的异常安全缺口、空闲周期回收缺失）和 3 项 P3 均已落实并改为每线程 4-Epoch 环形细水长流回收；二轮复核结论 **Approve**（0 Critical / 0 P1 / 0 P2，仅余 2 条极端 OOM 非阻塞 P3 提示），Release / ASan / UBSan / TSan 全部 13/13 CTest 与 `make lint`（37/37）通过。

2026-12-15 后续简化与空闲回收修订：在全仓审查中发现每线程 EBR 队列模式下，主节点后台线程调用 `engine.TryReclaim()` 无法回收存活但空闲的 `Worker` 线程本地退休槽根；据此在 `Worker::ReapFdsRoutine` 接入 1 s 周期 `engine_->TryReclaim()`，并让 `EbrDomain::TryReclaim()` 先按当前 epoch 收割、仅在仍有未安全桶或孤儿桶时推进 epoch 以避免空闲无谓屏障。同时移除 `RedisObject::type_` 冗余标签（`Type()` 直接由 `std::variant::index()` 推导，`RedisObject` 布局由 `40 B` 收敛至 `32 B`）、移除 `HashSlot::local_root_` 与测试专用全局单例 `DefaultEbrDomain()`，并清理 `HashSlot` / `CacheEngine` / `RespCodec` / `SlaveReplicator` 中的零生产调用与重复实现。

## D006 精简 Lean 4 形式化证明至单文件复制协议规范，并以三类无耦合黑盒工具主攻生产缺陷

2026-12-15 已采纳。适用范围为 [spec/lean/ReplSpec.lean](spec/lean/ReplSpec.lean)、[tests/formal/](tests/formal/)、[CMakeLists.txt](CMakeLists.txt)、[Makefile](Makefile) 与 [scripts/lint.sh](scripts/lint.sh)，对 `src/` 生产实现零侵入。

初版方案引入了 3,626 行 Lean 4 工程（Lake 构建、RESP/Repl/KV 三套模型及三个 C++ 差分驱动），虽然证明和变异自检均通过，但发现真实生产缺陷的效率很低（0 个生产 bug）：大量代码消耗在重写已有 340+ 用例覆盖的 RESP/KV 参考模型与序列化胶水上，而高风险并发、弱内存序、解析器崩溃面和未覆盖的语义角落并未被有效冲击。

据此收敛为**极简协议证明 + 高效黑盒寻错组合**，保持独立可选门禁（不改变默认 `make test`）：

1. **极简 Lean 4 单文件协议规范（[spec/lean/ReplSpec.lean](spec/lean/ReplSpec.lean)，568 行，无 Lake 工程）**：仅保留单测难以穷尽的多步 `Master × Wire × Slave` 复制协议安全与活性证明（任意可达状态前缀安全、多槽 `TRYAGAIN` 读契约、会话重置清空、快照收敛活性，0 `sorry`，仅依赖标准核心公理），通过 `make spec-proof` 单命令校验。
2. **四项零实现耦合黑盒寻错检验（[tests/formal/](tests/formal/)）**：
   - **`make spec-fuzz`（[fuzz_public_contracts.cpp](tests/formal/fuzz_public_contracts.cpp)）**：覆盖引导 `libFuzzer + ASan/UBSan` 直接冲击 `RespCodec`（含 `accept` 回调、紧流限与快慢路径等价）、`repl::DecodeFrame`、`repl::DecodeSnapshotPayload`、`common::GlobMatch` 与 47 条公开命令。实测 39 万+ 次执行（覆盖 3,654 条边），0 崩溃、0 ASan/UBSan 错误。
   - **`make spec-chaos`（[repl_expire_chaos_test.cpp](tests/formal/repl_expire_chaos_test.cpp)）**：多线程并发写入（含 >128 条晋升 Hash-Trie、真实 1 s `EXPIRE`/`SET EX`/`KEEPTTL`/`SPOP`/`ZINCRBY`）、`ExpireSweeper`、`MasterReplicator::Maintain` 与动态 `--binlog-budget`（`0 / 512 B / 1 MiB`）、双副本线协议轮询（含丢帧、强制会话重置）及并发无锁批读与副本 `TRYAGAIN` 校验，停写后校验主从三方全键精确收敛。实测 ASan+UBSan（5.24M 写 / 136M 读 / 17 轮询）、TSan（1.84M 写 / 12.2M 读 / 11 轮询）与 Release 5 次连跑均 0 错误且一致收敛。
   - **`make spec-genmc`（[genmc_ebr_slot_test.c](tests/formal/genmc_ebr_slot_test.c)）**：通过 Docker `genmc/genmc`（v0.20.0）在 RC11（601 条完备执行）与 ARMv8（567 条完备执行）弱内存模型下穷尽检验 `EbrDomain` + `HashSlot` 无锁读原子协议（含 `high_water_` 注册、`seq_cst` StoreLoad 屏障、overflow 读路径与线程退出回收）；变异自检（弱化 `Enter()` 屏障或移除 `atomic_thread_fence(seq_cst)`）均在 0.5 s 内捕获 UAF。注：GenMC 内置 `pthread.h` 无法直接编译 libstdc++ `<memory>`/`<mutex>`/`thread_local`，故检验的是精确 C11 原子协议模型，真实 C++ 容器路径由 TSan/ASan 混沌测试覆盖。
   - **`make spec-diff-redis`（[diff_redis.py](tests/formal/diff_redis.py)）**：以官方 Docker Redis（默认 `redis:7.0-alpine`）作为外部黑盒 Oracle，通过标准 RESP2 TCP 对边界探针、晋升集合与有状态随机命令流做全量响应差分。首轮即独立检出 3 处生产语义缺陷（`ParseInt64` 误接受 `"-0"`/前导零、`ZADD`/`ZINCRBY` 拒绝 `+/-inf` 及非规格化浮点 `1e-320`、`SCAN ... COUNT 0` 未报语法错误），现均已修复并纳入回归测试。

**回退与复核条件**：`spec/lean/` 与 `tests/formal/` 完全独立于生产代码，移除对应目录与 [Makefile](Makefile)/[CMakeLists.txt](CMakeLists.txt) 可选条目即可零影响回退。若未来修改 `CACHE.REPL` 协议状态机、快照收敛条件或 `EbrDomain` 原子内存序，应同步更新对应规范/模型并重跑 `make spec-proof`、`make spec-genmc` 与 `make spec-chaos`；若新增或改动公开 Redis 命令语义，应重跑 `make spec-fuzz` 与 `make spec-diff-redis`。

## D007 低延迟尾时延隔离、零拷贝直写、紧凑槽根、平坦日志与有序集合索引

2026-12-29 已采纳。适用范围为 [EbrDomain](src/cache/ebr.h)、[SlotRoot](src/cache/slot_root.h)、[BinlogBuffer](src/cache/binlog.h)、[IndexedZSet](src/cache/zset_value.h)、[HashSlot](src/cache/hash_slot.h) / [CacheEngine](src/cache/cache_engine.h)、[CommandDispatcher](src/command/command_dispatcher.cpp) 与 26 条热命令直写处理器、[RespCodec](src/protocol/resp_codec.cpp)、[parse_utils](src/common/parse_utils.cpp)、[Server](src/net/server.cpp)、[SlaveReplicator](src/repl/slave_replicator.cpp)、[ExpireSweeper](src/expire/expire_sweeper.cpp) 与 [main.cpp](src/main.cpp)。

面向股票交易等极低延迟调用方场景，在保持现有无锁读 + 不可变槽根 + 异步主从复制架构与跨平台兼容（Linux x86_64/ARM64、macOS ARM64）的前提下，基于复用 `proxy-benchmark` 1 ns HDR 直方图的 13 场景基线与 macOS `sample` 剖析定位出五类主要延迟/抖动根因：(1) macOS `AdaptiveCoalescer` 人工 `nanosleep`、工作线程 `ReapFdsRoutine` 1 s 定时回收与同步 `CACHE.REPL` 快照发送在工作线程引入微秒到毫秒级抖动；(2) `ExpireSweeper` 扫描零 TTL 槽、`MasterReplicator::Maintain` 锁扫日志及 `EbrDomain` 在业务线程执行析构与 `SYS_membarrier` 争抢热槽/业务线程；(3) 除 `GET`/`SET` 外的 24 条高频命令（含 `GET`/`SET` 共 26 条直写入口）仍构造临时 `Response` 树与 `std::ostringstream`/`std::locale::classic()` 浮点格式化，`MGET` 逐键独立进入 EBR 与查找；(4) 外层纯字符串小槽沿 `SlotRoot → ObjectMap → AVL Node → PackedString` 多级指针追逐，且 `BinlogBuffer` 每写分配独立 `BinlogRecord` 与多个 `std::string`；(5) 大型有序集合（>128 成员）缺少按分索引，`ZRANGE`/`ZRANK`/`ZCOUNT` 退化为 $O(N \log N)$ 全量扫描与排序。

分四阶段实施以下改造：

1. **尾延迟隔离与线程/事件循环优化（Stage 1）**：
   - `EbrDomain` 改用每线程缓存行隔离（Apple Silicon `128 B` / 其他平台 `64 B`）的无锁 4096 槽 SPSC 退休环，`Retire()` 仅 O(1) 写入本地环，零堆分配、零析构与零 `SYS_membarrier`；移除工作线程 1 s 定时回收，改由主节点后台线程每 2 ms 调用 `ReclaimStep()` 无锁扫环 + `has_orphans_` 并在所有锁外统一执行析构。
   - 新增每槽原子 `min_deadline_us_` + 引擎级 `any_expiring_keys_` 与原子 `retained_log_bytes_`，使无过期键时的 `ExpireSweeper` 及空日志槽的 `MasterReplicator` 查询/确认零锁跳过；`CACHE.REPL HELLO` 在 `watcher.detach()` 后转交独立 `ReplicationWorker` 后台线程执行 `Poll` 与快照发送；`SlaveReplicator` 切换 `std::shared_mutex` 支持副本并发只读。
   - macOS `AdaptiveCoalescer` 默认关闭（保留 `--coalesce` 显式开启）；工作线程预热 64 KiB（Sanitizer 下 256 KiB）libco 协程池；新增 `--low-latency`、`--coalesce`/`--no-coalesce`、`--pin-cores`（Linux `pthread_setaffinity_np`）、`--busy-poll-us=N`（Linux `SO_BUSY_POLL` + `TCP_QUICKACK`）。
   - **实测淘汰项**：macOS 下 `--busy-poll-us=50` 因 XNU kqueue 内核锁争用导致 `L1 p50 +56.6%` 与 `L2 p9999` 飙升，故默认保持 `0` 且不纳入 `--low-latency`；macOS `THREAD_AFFINITY_POLICY` 在 Apple Silicon 已弃用且在 `--low-latency` 5 轮对比中伴随 `L3`/`L4`/`L5` 频发 `p9999` 尖刺（去掉后 5 轮中位显著收敛，仅留个别桌面 OS 调度偶发尖刺），故移除该调用，macOS 仅保留 `QOS_CLASS_USER_INTERACTIVE` P 核倾向。
2. **零拷贝直写、零分配解析格式化与槽对齐（Stage 2）**：
   - `alignas(64) HashSlot` 消除相邻冷槽写锁伪共享；`parse_utils` 新增栈缓冲 `ParseRedisDouble` 与基于 `std::to_chars`/`snprintf` 的 `FormatInt64ToBuffer`/`FormatDoubleToBuffer`（彻底消除 `std::ostringstream` 与全局 `locale` 锁）；`RespCodec` 新增 `NextCommandViewsFn` 函数指针接口消除每读 `std::function` 包装，并开放快速直接编码原语。
   - `CacheEngine` 新增零拷贝 `VisitString`/`VisitCollection`/`LookupMeta`/`CountLiveKeys`；`CommandDispatcher` 新增 `ExecuteDirect`/`ExecuteReadOnlyDirect` 覆盖 26 条热命令（`MGET` 复用 32 键分块预取 `GetBatchVisit`、`ZADD` 单成员零分配快路径、`ZRANGE` 栈上 Top-K 堆 `k <= 64` + `partial_sort`）。
3. **紧凑小槽根与平坦打包日志（Stage 3）**：
   - `SlotRoot` 统一为 `16 B` 无虚表头部，分为 `CompactSlotRoot`（≤32 条纯字符串且 ≤4096 B，单次连续分配含 1 B `Fnva64 >> 56` 键指纹、`uint16` 偏移、可选内联过期表与键值连续区）与 `TreeSlotRoot`（包装不可变 `ObjectMap`，含集合或超限时自动晋升，删空保留 `published_seq > 0`），使常规小槽 `SET` 降为单次分配、`GET` 仅访问 1–2 个缓存行。
   - `BinlogBuffer` 改用连续打包 `arena_` + `index_` 索引数组并提供 `AppendViews()`（`SetPlainString`/`Del`/`DeleteExpired` 零 `BinlogRecord`/`std::string` 分配），保持字节估算口径与空态释放契约不变。
4. **有序集合持久化 B+Tree 分数索引（Stage 4）**：
   - 新增 [IndexedZSet](src/cache/zset_value.h)（`8 B` 单 `SharedPtr` 句柄，保持 `sizeof(RedisObject) == 32`），成员数 `> 128` 时自动维护持久化 16 路 `ScoreBTree`（单次平坦分配叶子 `kLeafMax=32`、内联 `BranchNode`、`string_view max_member` 由不可变子树保障生命周期、删除时自动合并过稀叶子），将 `ZRANGE`（rank/score/REV/LIMIT）降至 $O(\log N + k)$、`ZRANK`/`ZREVRANK`/`ZCOUNT` 降至 $O(\log N)$。

**实测对照**（Apple M5 Max, macOS 25.5 arm64, Release, `CACHE_SERVER_USE_JEMALLOC=OFF`, 5 轮严格同参交替 A/B `baseline` vs `optimized`，全部 12 个开环场景 `failed = 0, dropped = 0`，单位 `ns`）：
- **流水线与多键读**（穿透 macOS ~13.5–14.5 µs 回环 TCP RTT 下限）：`L13_get_d16_200k` `p50 47,871 → 14,399 (-69.9%)`、`p99 118,271 → 68,095 (-42.4%)`；`L5_mget8_d1_20k` `p50 17,279 → 13,439 (-22.2%)`、`p99 27,391 → 23,807 (-13.1%)`。
- **有序集合与大哈希**：`L9_zrange10_2k_d1_5k` `p50 52,735 → 18,943 (-64.1%)`、`p99 68,095 → 43,263 (-36.5%)`、`p9999 127,999 → 95,743 (-25.2%)`；`L7_hset_10k_d1_20k` `p50 15,167 → 14,143 (-6.8%)`、`p999 47,615 → 41,471 (-12.9%)`；`L8_zscore_2k_d1_40k` `p999 59,391 → 45,823 (-22.9%)`、`p9999 741,375 → 95,231 (-87.2%)`。
- **单请求读/写与尾时延**：`L2_get_d1_40k` `p9999 901,119 → 105,471 (-88.3%)`、`max -86.2%`；`L3_set_d1_40k_nobinlog` `p999 61,951 → 48,127 (-22.3%)`、`p9999 749,567 → 105,983 (-85.9%)`；`L4_set_d1_40k_binlog64m` `p99 26,751 → 24,319 (-9.1%)`、`p999 -12.8%`、`max -17.6%`；`L12_hot_set_d1_20k` `p999 -15.1%`、`p9999 -10.5%`。
- **已知取舍与环境边界**：`L10_zadd_2k_d1_20k` 在 2,000 成员有序集合改分写入时需增量维护 `ScoreBTree`，`p50` 增加 `+1.28 µs`（`13,951 → 15,231, +9.2%`），同时 `p9999` 下降 `-89.6%`（`1,318,911 → 137,215`）；`L11_get_d1_sat_4w` 默认关闭批合并后 `p99..max` 全面下降 `-18.1% ~ -24.3%`，代价为饱和态完成量 `-8.5%`（`6.22M → 5.69M`）及 `p50 +14.1%`（需极限饱和 QPS 可启用 `--coalesce`）；个别受限于桌面 OS 调度的轻载极值分位存在小幅波动（如 `L1 p9999 +19.1%`、`L6 p999 +9.1%`、`L12 max +19.6%`）。Linux 专属路径（`SO_BUSY_POLL`、`TCP_QUICKACK`、`pthread_setaffinity_np`、`SYS_membarrier`）已加条件编译保护但尚未在 Linux 宿主机实测；`thirdparty/jemalloc` 尚未预构建。

**验证与回退条件**：全量 `ctest`（13/13）、`lint.sh`（38/38）、ASan/UBSan/TSan（单测 + `repl_expire_chaos_test`）、`make spec-fuzz`（171,207 runs，0 崩溃/0 内存错误）、`make spec-diff-redis`（3,136 条命令与官方 `redis:7.0-alpine` 100% 一致）及 `make spec-genmc`（RC11 601 / ARMv8 567 完备执行，验证未变更的读/发布内存序模型；新 SPSC 退休环由 TSan 混沌测试覆盖）全部通过。无任何线协议、命令错误语义或 `CACHE.SNAPSHOT.V1` 兼容变更，各阶段改造可独立按模块回退。[紧凑槽根](src/cache/slot_root.h) · [SPSC EBR](src/cache/ebr.h) · [平坦日志](src/cache/binlog.cpp) · [有序集合索引](src/cache/zset_value.h) · [命令直写分派](src/command/command_dispatcher.cpp)

**独立复核**：独立只读审查者（[Independent Low-Latency Reviewer](conversation://b33da184-3f43-470d-b918-fc821124170a)）逐项核查了 `EbrDomain` SPSC 环内存序与生命周期、`CompactSlotRoot` 对齐/过期/序号保留、平坦 `BinlogBuffer`、`IndexedZSet`/`ScoreBTree` 内存布局与 Redis 6.2 语义、`ReplicationWorker` fd 所有权、`SlaveReplicator` 读写锁、`ExecuteDirect` 线协议等价、文档同步及基准数据诚实性，结论 **Approve with minor notes**（0 P0 / 0 P1）。检出的全部 3 项 P2（`ThreadRegistry::~ThreadRegistry()` OOM 路径漏置 `has_orphans_`、文档直写命令数 `26` 与复制图文案、macOS `THREAD_AFFINITY_POLICY` 归因措辞）及 `ReplicationWorker::Enqueue` OOM fd 清理、`ScoreBTree::BuildFromSorted` 避免尾部单子分支均已修复并重跑全量门禁复验。

**2026-12-29 修订（双路径收敛与实现简化）**：在保留全部对外契约与 Stage 1–4 性能架构的前提下，清除了渐进改造遗留的双路径与死代码：(1) 全部 47 条命令与副本只读查询统一收敛为单一直写 RESP2 路径（`CommandDispatcher::Execute` / `ExecuteReadOnly`、`SlaveReplicator::ExecuteReadViews`），移除生产侧 `protocol::Response` AST、`PackResponse`、`*Direct` 双套处理器与 `NextCommandViewsFn` 过渡包装（单测专用解析工具收敛至 `tests/resp_test_utils.h`）；(2) `EbrDomain` 将 SPSC 退休环指针迁离 `ReaderLine` 至 `ProducerLine`，消费者仅经 `consumer.ring_storage` 读取，避免后台回收与无锁读缓存行伪共享，并补充 `ReclaimStep()` 专项单测；(3) `SCAN` 新增 `ForEachLiveKeyType` 在 `EbrGuard` 下直接遍历 `CompactSlotRoot`，避免每槽临时物化完整 `ObjectMap`；(4) 提取 `CompactSlotRoot` 公共查找、槽提交收尾、`ScoreBTree::AllocateLeaf` 与网络统一写循环，移除死接口与失效 `Makefile` `bench` 目标。

**2026-12-29 二次修订（日志扩容缺陷修复与进一步简化）**：(1) 修复 `BinlogBuffer::AppendViews` 对 `index_` 逐次调用精确 `reserve(size() + 1)` 引发的 $O(N^2)$ 重分配问题，与 `arena_` 统一改用 `ReserveGeometric`（保留异常安全与 1 条起步零闲置内存），并补充 `BinlogBufferAppendViewsCompactsAndPreservesRecords` 单测；(2) `HashSlot::SetPlainString` / `CacheEngine::SetPlainString` 改为返回 `void`，消除仅为零生产调用字段 `WriteResult::created` 做的额外前置查找；(3) `ExecZRange` 移除 `ScoreBTree` 引入前的 `CollectTopK` 过渡分支，小集合（≤128）统一使用栈数组排序，合并 `BYSCORE` 索引路径的重复 `VisitByScore` 回调，并删去 `ExecZAdd` 冗余 `single_next`；(4) 彻底移除默认关闭的 macOS `AdaptiveCoalescer` 及 `--coalesce`/`--no-coalesce`/`--low-latency` 冗余开关（保留 `--pin-cores` 与 `--busy-poll-us`），并将 `Worker::pending_fds_` 由 `std::list<int>` 改为 `std::deque<int>`；(5) `repl_frame.cpp` 与 `snapshot_codec.cpp` 统一改用 `protocol::Append*Fast` 与栈缓冲 `FormatDoubleToBuffer`，移除 `common::FormatDouble`、仅测试使用的 `CacheEngine::Get`（迁至 `tests/resp_test_utils.h`）及重复测试断言辅助。
