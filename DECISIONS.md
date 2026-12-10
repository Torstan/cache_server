# 架构决策

## D001 小集合使用单块字节存储，超限后晋升为 AVL

2026-12-10 已采纳。适用范围为每个 HASH、SET 和 ZSET 的内容。键空间仍由各槽的不可变 AVL 管理。

短集合原先为每个成员分配 AVL 节点，长字段和值还需分别分配字符串。小集合用一个引用计数块持有有序字节、偏移表和 ZSET 的分数。写入产生新版本。读取者持有版本期间，字段视图和分数指针保持有效。逐项保存 `PackedString` 的候选布局会保留长串的独立分配和析构成本。

条目数和含头部的块字节数各有一个编译期上限。写入超过任一上限时，从有序条目直接构造平衡 AVL，随后按路径复制。非空树经删除后保留树表示，以避免边界附近反复重建。删空后，下次写入重新选择表示。空集合和紧凑块上的批写只构建一个最终版本，树上的批写沿用逐项更新。该选择保持 `RedisObject` 为 40 字节，命令、binlog 和 `CACHE.SNAPSHOT.V1` 继续使用既有表示。

三类集合均已接入，默认上限为 **128 条、4096 字节**，恰好达到上限仍用紧凑块。macOS arm64 上对 12 种条数与字节组合各测六轮，以活跃堆和命令耗时等权选择。单次跨界插入需要重建整棵树，其延迟单列于[基准报告](bench/collections/RESULTS.md)。小集合以不超过 8 条为线性查找界限，再大使用二分。[存储实现](thirdparty/cpp_util/immutable_container/include/immutable_container/adaptive_immutable_tree.h) · [快照兼容用例](tests/snapshot_codec_test.cpp)

更改阈值需要重编译。回退存储实现只需替换进程二进制，各进程启动时重建内存状态。若实际写入分布、分配器或长时间持有的小集合快照显著改变，按相同负载重测复制开销、峰值和回收后的活跃堆，再考虑调整阈值或降级策略。

2026-12-10 复测。首次计时为恢复样本保留了旧槽根，将普通写入在命令返回前释放旧版本的成本移出了窗口。修正后的阈值扫描对每种策略使用独立预填的集合，将回收计入普通写耗时。持有快照的写入在三版本配对实验中单列。12 组策略各运行六轮，HASH、SET 和 ZSET 的最低综合分仍在 128 条、4096 字节。[复测负载与结果](bench/collections/RESULTS.md)

2026-12-10 部分替代说明：小集合单块紧凑存储（128 条 / 4096 字节上限）保持有效；超限后的晋升数据结构由平衡 AVL 替换为 8 路持久化 Hash-Trie + 紧凑叶，详见 [D003 大集合晋升改用 8 路持久化 Hash-Trie 与紧凑叶，叠加槽层透明查找与延迟日志](#d003-大集合晋升改用-8-路持久化-hash-trie-与紧凑叶叠加槽层透明查找与延迟日志)。

## D002 网络层改用持久 `FdWatcher`、去 hook 原始读写、`FdNotifier` 与零拷贝 RESP 视图路径

2026-12-10 已采纳（Phase 1 与 Phase 2 均已实施）。适用范围为 [src/net/server.cpp](src/net/server.cpp)、[src/net/adaptive_coalescer.h](src/net/adaptive_coalescer.h)、[src/protocol/resp_codec.cpp](src/protocol/resp_codec.cpp) 与网络入口命令分派路径。

`benchmark/REPORT.md` 显示在 `B1 GET d1`（2 线程、100 连接、流水线深度 1）下，`cache_1w` 吞吐仅为 56.7k QPS（`avg 1.756 ms`、CPU 49.6%、`8.75 µs/op`），`cache_4w` 达 `13.95 µs/op`。对运行中的 `cache_1w` 执行 macOS `sample` 剖析（1,781 个工作线程样本）表明：一次性 `co_poll` 内的 `::poll(0)` 占 52.0%（926 样本）、`EpollCtx::add` 的同步 `kevent(EV_ADD)` 与哈希表分配占 9.0%（160 样本）；短读后多余 `read -> EAGAIN` 占 ~10%；开启 `co_enable_hook_sys()` 使每次 `read`/`write` 争抢全局 `g_hook_fd_mutex`；`ReapFdsRoutine` 以 1 ms `poll(nullptr, 0, 1)` 轮询唤醒；次级热路径中 `UnpackBulkArray` 每条命令调用两次 `redis::UnpackOne`（2×3 KiB `memset`），每条命令拷贝 `vector<string>`，每轮新建超出 libc++ 22B SSO 的 `std::string out`。

参照同机 `redis_proxy`（D010 / D011）演进经验，决定保留 libco 协程模型并实施以下改造：

1. **网络 I/O**：移除 `server.cpp` 中全部 `co_enable_hook_sys()` 与 `co_accept()`，改用 `::accept()`、`SetNonBlocking`、`SetTcpNoDelay` 与经 `dlsym(RTLD_NEXT)` 解析的 `RawRead`/`RawWrite` 绕过 libco hook 与全局锁；监听、连接读写及工作线程通知全部切换为 `thirdparty/libco` 持久 `co::FdWatcher`（关闭 fd 前严格先 `detach()`，`co_poll` 仅保留用于 `EMFILE`/`ENFILE` 50 ms 退避）；`ReapFdsRoutine` 改用 `conn_util::FdNotifier` 事件唤醒，协程池打满时由结束连接的 `ConnectionRoutine` 通过 `TryPopPendingFd()` 直接接手排队 fd；短读（`ret < 16 KiB`）后下轮先走 `watcher.waitRead` 消除必返 `EAGAIN` 的探测读；每协程复用 `out`（64 KiB 保留上限）与 `args`（256 容量保留上限）。
2. **协议与分派**：`UnpackBulkArray` 改写为单遍零 `memset` 扁平 bulk-array 解析，小数组（`count <= 16`）跳过 `/ 6` 提前截断以立即拒绝短非法尾元素，大数组保留 `accept` 先验拒绝与防内存放大检查；`RespCodec` 引入 `read_offset_` 游标、`NextCommandViews()` 与批末 `Compact()`（64 KiB 保留上限），`CommandDispatcher::ExecuteReadOnly` 与 `SlaveReplicator::ExecuteReadViews` 均直接消费 `string_view`，仅 `CACHE.REPL` 分支按需构造 `vector<string>`。
3. **延期决定（Phase 2：macOS 多 Worker 自适应 `nanosleep` 批合并）**：`cache_server` 无后端 Redis 转发跳数，本次暂不引入 `redis_proxy` D011 中的 macOS `nanosleep(50–125 µs)` 批合并窗口，以避免给低延迟/高流水线路径引入定时启发式复杂度。

**实测对照**（Apple M5 Max, macOS arm64, Release, `CACHE_SERVER_USE_JEMALLOC=OFF`, `benchmark/run_compare.py --groups B`, 200K 16B/16B 键，全部场景 `failed = 0`）：`B1 GET d1` 中 `cache_1w` 从 56.7k → **260.3k QPS（4.59×）**、`avg 1.756 → 0.337 ms`、CPU `49.6% → 101.2%`（`8.75 → 3.89 µs/op`，对齐同机 `redis` 的 271.4k QPS / `3.66 µs/op`），`cache_2w` 从 100.1k → **341.0k QPS（`avg 0.225 ms`）** 反超单线程 `redis`；`B5 GET d1` 固定 40k QPS 下 `cache_1w` CPU 从 `46.0% → 28.4%`（`redis` 27.7%）；`B2 GET d64` 中 `cache_1w` 从 1.33M → **2.37M QPS（+78%）**，`cache_2w` 达 **4.99M QPS**。`sample` 复查确认 `::poll(0)`、`kevent(EV_ADD/DEL)` 与 `g_hook_fd_mutex` 采样全部归零。

**复核触发条件**：实测观察到 `cache_4w` 在 `B1 GET d1`（268.6k QPS / 305.3% CPU / `11.37 µs/op`）低于 `cache_2w`（341.0k / 195.4% / `5.73 µs/op`），呈现与 `redis_proxy` D011 类似的 macOS XNU 多 Worker 回环锁与 `kevent` IPI 现象。若生产或压测目标明确要求在 macOS 上以 `4+` Worker 跑非流水线 `d1` 且需压低多核 CPU，再按同机 `4w` `sample` 证据单独评估是否引入平台专属自适应批合并；回退只需还原网络与协议编解码层，无数据格式或线协议兼容性影响。[网络实现](src/net/server.cpp) · [协议解析](src/protocol/resp_codec.cpp) · [网络回归用例](tests/server_io_test.py)

**独立复核**：独立只读审查者（[Independent Code Reviewer](conversation://5f34d4b4-997a-4d8d-aa3d-123229321520)）核对了网络 I/O、fd/watcher 生命周期、`FdNotifier`/协程饱和交接、RESP 解析边界、测试与架构文档；首轮检出的 1 项 P1（池化协程复用 `args` 无容量上限）、1 项 P2（小数组短非法尾元素误判 `kNeedMore`）与全部 4 项 P3 建议均已修复并通过全量 `ctest`（12/12）复验，最终结论 **Approve**，待修复项为零。

2026-12-10 Phase 2 修订（macOS 多 Worker 自适应事件批合并）。对 Phase 1 后的 `cache_4w` 在 `B1 GET d1` 下执行 `sample` 剖析（4 Worker 合计约 6,800 样本），确认 ~95.6% 耗时仍在内核 `write`（2,182）、`read`（2,027）与 `kevent`（~1,938，28.5%，对比 `1w` 仅 4.7%），全部用户态仅 ~4.4%。据此在 `#if defined(__APPLE__)` 且 `worker_count > 1` 路径下通过 `co::co_eventloop(&Worker::OnLoopTick, this)` 接入 [AdaptiveCoalescer](src/net/adaptive_coalescer.h) 滞回批合并（非 Apple 平台不编译该状态；单 Worker 不注册事件循环回调与睡眠）。相较 `redis_proxy` D011，新增两项保护护栏：以完整 tick 周期（含自身睡眠，避免自锁）计算每事件到达间隔（阈值 `22 µs/event`）防止 `B5/B7 40k` 等开环低速延迟劣化，并在 `commands > io_events * 2` 时立即退零保护 `d64` 流水线。

同机两轮调优实测（`benchmark/run_compare.py --groups B`, 200K 键, 全场景 `failed = 0`）：第 1 轮（`24 / 50–125 µs / 30 µs/event`，不含睡眠计时）使 `cache_4w` `B1 GET d1` 升至 295.5k QPS、CPU 305.3% → 176.3%，但 `cache_2w` 在 `B5 40k` 出现速率护栏自锁（`0.016 → 0.105 ms`）；第 2 轮修正为完整 tick 周期计时并收敛为 **`16 / 25–75 µs / 22 µs/event`** 后，`cache_4w` `B1 GET d1` 达 **312.3k QPS（+16.2%，反超同机 `redis` +16.0%）/ `avg 0.248 ms` / CPU `232.3%`（`7.44 µs/op`）**、`B3 SET d1` 达 **301.4k QPS / `avg 0.257 ms` / CPU `254.5%`**，`cache_2w` 保持 **335.4k QPS / `0.233 ms` / CPU `184.9%`** 且 `B5/B7 40k` 恢复至 **`0.016–0.017 ms`（p99 `0.029–0.033 ms`）**，`cache_1w`（266.8k）与 `B2/B4 d64`（`4w` 5.00M GET / 3.94M SET）零劣化；补充低并发验证 `4w + 1c @ 100 QPS`（`avg 0.087–0.095 ms`）与 `4w + 100c @ 20 QPS`（`avg 0.154–0.166 ms`）均 0 失败 0 丢弃。若未来迁移至 `io_uring` 或高并发 XNU 调度变化导致合并窗口收益消失，移除 `#if defined(__APPLE__)` 回调即可零风险回退。[状态机实现](src/net/adaptive_coalescer.h) · [状态机单测](tests/server_coalescer_test.cpp)

**Phase 2 独立复核**：独立只读审查者（[Phase 2 Independent Reviewer](conversation://910d56d6-f709-489d-8825-4252fa05c0ee)）核对了 `AdaptiveCoalescer` 边界与溢出安全、完整 tick 周期防自锁、`ActiveConnectionGuard` 生命周期、非 Apple 编译隔离、`libco` `co_eventloop` 协作及文档同步，结论 **Approve**（0 Critical / 0 P1 / 0 P2，已顺手采纳参数命名与注释打磨建议）。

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
