# C++17 WAL 引擎设计方案（对齐当前实现）

> **本文档与代码的关系**：已实现部分标注 `[已实现]` 并给出对应文件；
> 规划中但尚未实现的部分标注 `[未实现]`，集中放在第七章与第十三章。
> 第十三章记录文档与实现的历史差异，供追溯。

## 〇、变更记录

### 2026-12-10 清单边界：open 与读路径共用一个边界（roadmap 4.2）

- **修一个真实缺陷**：`read_range` 拿文件大小当历史段扫描上界，`open()` 的
  清单路径又不核对文件长度，于是外部截短 / 追加一个已关闭段会得到「`open`
  成功 + `scan` 报 record truncated / magic mismatch」。定向探针两种形态都
  复现（偏移 3752 / 4000），修法与证据见 §7.6.4。
- **关掉 roadmap 4.2 的开放项**：另一半是判据错配——`destroy:poke` 只翻记录区
  一个字节，属**内容**破坏，O(段数) 的 `open` 原理上看不见。fuzz 判据改为按
  破坏类型分流，`wal_fuzz_test 0 94 24` 由 FAIL 转 OK，并打印
  「内容破坏（poke）被显式拒绝: record truncated at offset 1127」。
- **补上被跳过两周的注入回归**：powercut 290 点 / torn 469 点 / meta 366 点
  全量重跑，静默损坏 0、页不可读 0；与 §12 的历史记录对齐，点数浮动见 §12.4。
  修复落地后又用**修复后的二进制**把三套件全量复跑一遍（powercut 287 点 /
  torn 470 点 / meta 366 点，静默损坏 0、页不可读 0、修复计数均 > 0），
  把「读路径与 open 校验的改动没破坏三条注入维度」从采样级提到全量级。
- **门禁缺陷**：这三个套件的全量是 44–74 分钟/套，落在 ctest 默认 1500 s 之外
  → 一直被跳过（不是忘了）。现显式给 10800 s，实测点数记在 §10.3。
- **新增 `tests/manifest_boundary_test.cpp`**（26 个 ctest 目标）。

### 2026-11-21 长稳压测：检查点饥饿与两个并发缺陷（roadmap 4.3）

- **新增 `tests/soak_test.cpp`**（19 个 ctest 目标，CI 跑 20 秒）：4 写线程 +
  串行维护（检查点 → 回收）+ shipper 复制到第二目录 + 1s 资源采样。判据、两套
  吞吐口径与 24h 命令见 §10.7。资源曲线**逐窗口落盘**——长跑失败的那一刻正是
  曲线最有用的时候。
- **抓到两个缺陷（都已修）**：
  1. `flush_dirty` 的「越过 WAL 末尾」判据把 `next_lsn` 读在**取池锁之前**，
     拿到的是过期上界：另一线程随后追加并把新 LSN 写到页上，于是
     「page_lsn 85 越过 82」被误报，abort 的收尾当场失败（满载 1 秒内命中）。
  2. 事务的共享闸门**跨 fsync**：单次检查点 `total=13553ms`、`gate=13550ms`，
     其余三阶段合计 3ms；同期段数在 30 秒内涨到 41（20 MB），而吞吐/句柄/
     内存判据全部正常——只有「磁盘有界」能看出来（§7.10.9）。
- **临界区重划**：`update` 覆盖到 `apply_bytes`；`commit` 覆盖 append +
  `finish`；`abort` 覆盖 CLR/ABORT + `finish`，fsync 一律移到闸门外。
  `finish(aborted)` 与 ABORT 的 append 必须同临界区，否则回滚期间拍的检查点
  会让恢复重复回滚已回滚的记录（实测报 `当前值 != after-image`，整份恢复失败）。
- **`undo_transaction` 逐条吐 `last_written`**：回滚**中途失败**时，已写下的
  CLR 也要反映到 ATT 的 `last_lsn`，否则同样过时。
- **新增诊断 `WAL_DIAG_CKPT=1`**：输出检查点四段耗时（gate / append_end /
  flush_end / flush_dirty），上面那条饥饿就是靠它定位的。
- **构建**：修好 clang-cl 从零配置的两处失败——`-msse4.2` 未开（
  `_mm_crc32_u64` 要求显式开启）、`__builtin_cpu_supports` 在 clang-cl 下
  引用 `__cpu_model` 链接不到（改走 CPUID）。

### 2026-11-21 append 热路径的锁开销评估（roadmap 2.2，结论：不立项）

- **新增 §11.4**：`wal_bench append` 三段实验（E1 裸 append / E2 完整事务 /
  E3 锁本身伸缩性），配对测量 + 顺序交替 + `QueryThreadCycleTime`。
- **结论**：单次 append 的 `maintenance_gate_` 成本 **17 ns**（墙钟与线程 CPU
  两种独立口径一致），真实事务里占线程 CPU 的 **0.25%**，距 5% 的判据线
  差 20 倍 → 关闭 2.2。
- **方法论**：E2 的直接 A/B 给出 +1 μs/txn（看着像 4–5%），但 k=1/4/16 的
  判别实验证明它不随 append 次数增长——是固定偏置不是锁。**A/B 的差值必须
  先证明它随被测变量变化**，否则样本再大也只是把偏置测得更准。
- **新增诊断开关 `WAL_DIAG_NO_MAINT_GATE`**（构造时读取、设置即 stderr 报警、
  会破坏维护窗口语义），只为复现本节；不是优化选项。
- §11.3 结论 7 改写：在线场景的口径看不见纳秒级的锁，指向 §11.4。

### 2026-11-21 恢复链遍历的 I/O 合并（roadmap 2.3）

- **顺序读缓冲（`RecordReader`，32 KiB）**：`read_range_stream` 把「头 + 体各
  一次 pread」换成块读，判据不变；`pread / 记录` 从 2.0 降到 0.003 量级。
- **链窗口预读（`ChainReader`，256 LSN）**：Undo 不再逐条 `scan(cur,cur+1)`，
  一次 `read_range_stream` 覆盖一个窗口；内存上界与链长无关（§7.9.9）。
  Undo 阶段 pread 2064 → 5（1024 条 UPDATE 的单事务）。
- **刷脏触发改为「脏页数 ≥ 容量」**（旧：处理条数）。同页 1024 次修改的
  刷盘次数 64 → 1；doublewrite 之后每次刷盘 = 3 个 fsync，这是 2.3 的账。
  触发条件必须带 `applied_since_flush != 0`，否则会去刷「别人的、`page_lsn`
  高于 WAL 末尾的」脏页而永久等待。
- **顺带修复**：`flush_dirty` 对 `page_lsn >= wal.next_lsn()` 的脏页
  **显式报错**，不再挂起（原先会静默等一个永不出现的位置）。
- `read_stats()` 增加 `preads / bytes_read / records / range_calls`，并把
  `WAL_READ_UNBUFFERED=1` 作为 A/B 通道（§7.4.4）。

### 2026-11-21 Undo 前置校验：无锁误用的结构化防御（roadmap 1.4a）

- **新增 `undo_change`（校验 → 写 CLR → 应用 before-image）**：应用前核对
  「页当前值 == 待回滚记录的 after-image」，不符即显式失败（§7.9.8）。
  运行时 `abort` 与恢复期 Undo 共用这一个入口，顺序不变量写死在里面——
  校验若晚于写 CLR，被拒绝的那条 CLR 会在下次 redo 里被无条件重放。
- **判据是 after-image，不是 before-image**：同一事务两次改同一段
  （`X→Y→Z`）时拿 before-image 做判据会把正确的回滚判成损坏。
- **`WAL_UNDO_VERIFY=strict|warn|off`**（默认 strict）。`off` 精确复现旧行为，
  用于 A/B 取证——两个新用例在 off 下断言「旧行为确实静默覆盖了已提交值」。
- **`BufferPool::peek_bytes`**：只读快照，不标脏、不改 `page_lsn`。
- roadmap 1.4b（区间重叠告警）**不做**，理由留档（§7.9.8 末段）。

### 2026-11-21 页文件格式 v3：doublewrite（roadmap 1.3）

- **页文件布局升为 v3（不兼容变更）**：新增 4 KB 头部（声明几何 + CRC）、
  64 个 doublewrite staging 槽、页槽基址改为 `kPageDataBase`。v2 页文件
  **显式拒绝**（无头部，无法与全零新文件区分），无迁移工具（§7.8.1、§12.6）。
- **页级撕裂从「检测后拒绝」变为「自动修复」**：脏页先写 staging 并 fsync，
  再写原位；打开页文件时扫描 staging，把完整镜像盖回原位（§12.6）。torn 注入
  的判据随之收紧——页撕裂不再豁免（473 点、显式损坏 0、修复 633 页）。
- **`FilePageStore::write` 变为登记**，实际写盘在 `sync()` 里按批完成
  （每批 3 次 fsync，写入放大实测 2.0049×）。
- **`VerifyPolicy::allow_page_corruption`**：把「页撕裂」与「段/清单/记录
  撕裂」的豁免分开，前者在 1.3 之后必须为 false。

### 2026-11-12 第二轮正确性修复（对照 review-round2.md）

- **磁盘格式版本升为 2（不兼容变更）**：记录/段 CRC 统一为标准 CRC-32C
  （单次取反），检查点 ATT v2（33 字节，含 `commit_lsn`），页文件槽位扩展
  16 字节尾块（`PageTrailer`：magic + 页 CRC）。**旧版本数据一律不可读**，
  需要专门的迁移工具；读路径拒绝更高版本，不兼容旧口径。
- **事务状态机**：新增 `kCommitPending` / `kAbortPending`（§5.2）。终态
  记录只追加一次，flush 失败后重试只重 flush。
- **恢复期 Undo 改为全局 LSN 降序交错**（§7.9），不再逐事务完整回滚。
- **恢复扫描全部改流式**：`read_range_stream` / `scan_stream` 逐条交付，
  analysis / redo / find_last_checkpoint 不再物化整份日志。
- **页级撕裂可检测**：页 CRC 尾块，损坏页显式报错（§7.8.1）。page_lsn
  **不持久化**——LSN 空间回绕（truncate）后盘上的旧值会让 redo 幂等判据
  撒谎（静默丢页更新）；重启后 redo 盲重放本就幂等正确。新增
  `truncate_wal(wal, pool, lsn)`：先刷脏页、截断、再清理页缓存的旧纪元
  `page_lsn/rec_lsn`（`handle_lsn_rewind`）。
- **恢复入口结构性互斥**：上层 `recover(wal, pool)` 持 `append_gate` 独占，
  扫描前先排空 ring；`begin_recovery` 拒绝一切新 append。
- **清库防线**：`WalEngine::truncate` 与 `SegmentManager::truncate` 双层
  拒绝 `kNullLsn`；`compute_truncate_lsn` 空 DPT 退到检查点 begin_lsn。
- **维护窗口**：新增 `maintenance_gate_` + `accepting_`，append 在分配
  LSN 之前被拒（§5.1）。
- **manifest 重写失败即中止删段**；目录 fsync（新段 / manifest rename /
  删段后）。
- **测试基建**：`FaultInjector::fail_syncs()`——非致命 sync 失败（写线程
  存活），用于闭环验证 pending 状态机重试。
- **断电级持久性验证（power-cut）**：wal_io 层内置影子页缓存模拟
  （pwrite 进影子、fsync 才落盘、"断电"=_exit 丢弃影子），两进程逐事件
  断电 + 意图日志核验。125/126 个断电点全部通过（详见 §12）。


## 一、C++17 兼容性约束

C++17 相比 C++20 缺少以下特性，方案中需替代：

| C++20 特性 | C++17 替代方案 | 本项目实际使用 |
|-----------|---------------|---------------|
| `std::span` | 自定义 `ByteView` | `include/wal/byte_view.h` 已定义，但 `append` 仍收 `std::vector<std::byte>`（见 13.1） |
| designated initializers `{.a=1}` | 普通构造函数 / 聚合初始化 | 用 `WalRecord::Make()` 工厂 |
| `std::atomic::wait/notify` | `std::condition_variable` | `FlushCoordinator` 全部等待路径 |
| `std::latch` / `std::barrier` | `condition_variable` + 计数器 | 未使用 |
| `std::bit_cast` | `std::memcpy` | `bit_cast_cxx17<T>()` |
| Concepts | SFINAE / `static_assert` | 用 `static_assert` 锁定格式布局 |
| `std::source_location` | `__FILE__` / `__LINE__` | `FAULT_POINT` 宏 |
| 三路比较 `<=>` | 手写 `operator<` | 未使用 |

其余 C++17 可用：`std::byte`、`std::optional`、`std::string_view`、
`std::filesystem`、结构化绑定、`if constexpr`、`inline` 变量。

**编译要求**：`CMAKE_CXX_STANDARD 17` + `STANDARD_REQUIRED ON` + `EXTENSIONS OFF`。
实测环境：MSVC 2022 (v143) / Release。

---

## 二、总体架构

### 2.1 已实现的数据通路 `[已实现]`

```text
┌──────────────────────────────────────────────────────────────┐
│  调用方（当前为测试；生产需接入事务层）                        │
│  WalEngine::append / flush / scan / truncate / recover       │
└──────────────────────────┬───────────────────────────────────┘
                           │
                           ▼
┌──────────────────────────────────────────────────────────────┐
│  WalEngine  (src/wal_engine.cpp)                              │
│  · LSN 分配（LsnAllocator::fetch_add）                        │
│  · 记录序列化（header + body 拼接成 wire 字节）                │
│  · 按 thread_id 哈希选 stripe                                 │
│  · 背压自旋重试（写线程停止时须退出）                          │
└──────────────────────────┬───────────────────────────────────┘
                           │ try_push(lsn, wire)
                           ▼
┌──────────────────────────────────────────────────────────────┐
│  FlushCoordinator  (src/flush_coordinator.cpp)                │
│  4 × WalRingBuffer<1024>  (MPSC 无锁，按 stripe 分)           │
│  · 写线程：drain → sort → 写连续前缀 → fsync → 推进水位线     │
│  · 组提交：一次 fsync 唤醒所有 flush() 等待者                  │
└──────────────────────────┬───────────────────────────────────┘
                           │ append(rec) / sync()
                           ▼
┌──────────────────────────────────────────────────────────────┐
│  SegmentManager  (src/segment_manager.cpp)                    │
│  · 段目录：seg_no → (first_lsn, last_lsn, valid_bytes)         │
│  · 按字节容量滚动到新段（默认 64MB）                            │
│  · 追加写 + 当前段稀疏 LSN→偏移索引                             │
│  · scan_segment：区分 torn write 与真实损坏                   │
│  · truncate()：跨段删除 + 回退 file_end_lsn_ + 重建索引        │
│  · 目录独占锁（防同目录多实例静默踩踏）                        │
└──────────────────────────────────────────────────────────────┘
                           │ 段目录清单（append-only）
                           ▼
              ┌────────────────────────────┐
              │  wal_manifest.bin           │
              │  使 open() 降到 O(段数)     │
              └────────────────────────────┘
                           │
                           ▼
┌──────────────────────────────────────────────────────────────┐
│  Analysis  (src/analysis.cpp)                    `[部分实现]`  │
│  · ATT：崩溃瞬间仍在进行的事务                                │
│  · prev_lsn 链校验（Redo 之前发现日志不完整）                  │
│  · max-recLSN：为 Undo 界定了起点                              │
└──────────────────────────────────────────────────────────────┘
                           │
                           ▼
┌──────────────────────────────────────────────────────────────┐
│  BufferPool  (src/buffer_pool.cpp)                `[已实现]`  │
│  · 固定尺寸页帧 + pin/unpin + 脏页追踪                        │
│  · WAL-before-page 在 flush_dirty 中被结构性强制              │
│  · recLSN（首次变脏时的 LSN）= DPT 的来源                    │
└──────────────────────────────────────────────────────────────┘
                           │
                           ▼
┌──────────────────────────────────────────────────────────────┐
│  Transaction  (src/transaction.cpp)                `[已实现]`  │
│  · update() 保证「append 日志 → 应用到页」的顺序             │
│  · commit() 返回前 COMMIT 已 fsync                            │
│  · abort() 复用 undo_transaction()，与恢复期 Undo 同一份实现  │
└──────────────────────────────────────────────────────────────┘
                           │
                           ▼
┌──────────────────────────────────────────────────────────────┐
│  TxnRegistry  (src/txn_registry.cpp)                `[已实现]` │
│  · 每引擎一份的活跃事务表（检查点 ATT 的运行期来源）          │
│  · Transaction 自动维护：begin/append/commit/abort/析构        │
│  · Analysis 从它的种子开始 —— 漏记 = 未提交数据静默上盘      │
└──────────────────────────────────────────────────────────────┘
                           │
                           ▼
┌──────────────────────────────────────────────────────────────┐
│  Checkpoint  (src/checkpoint.cpp)                  `[已实现]`  │
│  · ATT + DPT 序列化进 CHECKPOINT_END，跨重启可重建 redo 起点 │
│  · recover()：Analysis → Redo → Undo 的完整流程             │
│  · 链断裂时拒绝恢复，不猜测状态                              │
└──────────────────────────────────────────────────────────────┘
                           │
                           ▼
┌──────────────────────────────────────────────────────────────┐
│  LockManager  (src/lock_manager.cpp)              `[已实现]`  │
│  · 字节区间锁，冲突与死锁避免（严格全局定序）                │
│  · 锁持有到事务结束（严格 2PL）                              │
│  · 防止「事务 A 的 abort 覆盖事务 B 已提交的改动」           │
└──────────────────────────────────────────────────────────────┘
```

### 2.2 未实现的模块 `[未实现]`

以下模块在设计中定义，但代码中不存在，**不要假定它们可用**：

- 行锁与死锁避免已实现（见 7.11），但：锁只在进程内（模型本身是单进程，
  目录独占锁阻止第二进程）、**共享→独占升级不支持**、同一事务内多次 update
  必须按 `(page, offset)` 升序。
- 检查点已实现（§8.1）：底层的 `create_checkpoint` 仍是同步的（会阻塞调用方
  直到 `flush_dirty` 完成），但**异步 / 周期性检查点已通过 `CheckpointManager`
  落地**（`checkpoint.h`：`request_checkpoint` 非阻塞触发、`start_periodic`
  周期执行、`wait_for_idle` 等待、`checkpoints_completed/failed` 计数、
  worker 内吞异常避免 `std::terminate`）。功能测试
  `tests/checkpoint_test.cpp::test_async_checkpoint_non_blocking` 覆盖「请求不
  同步刷页 + 周期多次完成 + stop 后不再新增」，本机全量 `ckpt` 22/22 通过。
  早期「异步化在 `FlushCoordinator::stop_and_join()` 稳定崩溃」的记录已随
  `CheckpointManager` 的按需起线程 / 无条件 join 修正而关闭（见 8.1.5）。
- 四维截断现已全部实现（§8.2 / §8.3 / §8.4）。复制侧有真实的 shipper 消费者；
  **备份侧仍只有水位登记接口，没有真实归档工具**，所以「备份已保有到哪」依然
  需要部署方自己维护。
- WAL 复制槽（streaming replication protocol）、归档（压缩 / 加密）
- 时间窗口式的段回收（当前只有段数 / 字节数窗口）
- 监控指标与性能基准

### 2.3 当前实现真正保证的不变量

1. **提交持久化**：`flush(lsn)` 返回 OK 时，`lsn` 及其之前的所有记录已 `fsync`。
2. **段文件内 LSN 严格递增**（第六章 / 6.3）。这是恢复扫描与 `truncate()`
   正确性的基础。
3. **LSN 全局单调且不复用**：`open()` 与 `recover()` 都从 `file_end_lsn_ + 1`
   继续；`truncate()` 同步回退 `file_end_lsn_`。
4. **恢复可重复执行**：`open()` 多次调用结果一致。
5. **段目录一致性**：段号连续、段间 LSN 范围不交叠、段头 `segment_no` 与文件名
   一致——任一不满足即拒绝启动（7.1）。
6. **静默失败禁令**：段损坏、段缺失、写入失败都必须显式报错，
   不得返回残缺结果（见 7.2 / 7.3）。
7. **WAL-before-page**：`flush_dirty` 在写任何页之前先把 WAL 刷到覆盖该页的
   LSN，调用方无法绕过（7.8）。
8. **恢复不得臆造状态**：事务的第一条可见记录不是 BEGIN 时，必须计入
   `broken_chains` 并跳过，**绝不能**凭空创建 `first_lsn = kNullLsn` 的条目
   （Undo 会从 0 起步，等于什么都不回滚）。见 7.7。

9. **日志必须先于页可见**：`scan()` 只读段文件，故 `append()` 的记录在
   flush 之前对遍历不可见。沿 `prev_lsn` 链操作前必须先 flush 到链尾
   （见 7.10.4）。
10. **恢复状态不得凭空补全**：DPT 随检查点落盘（§8.1），但链断裂时
   `recover()` 直接拒绝而非猜测（见 8.1.3）。宁可显式失败，也不要用
   「全部日志」冒充正确的起点。
11. **检查点顺序不可调换**：先采集 DPT、后持久化 END、最后刷页。
   `flush_dirty` 会清 `rec_lsn`，END 未持久化就刷页会让 redo 起点算错
   （见 8.1.1）。
12. **编码必须确定性**：检查点 ATT 按 `txn_id`、DPT 按 `page_id` 排序。
   否则同一状态会因哈希遍历顺序编码出不同字节，「同一个检查点」失去唯一定义
   （见 8.1）。
13. **锁是正确性前提**：无锁时事务 A 的 abort 会覆盖事务 B 已提交的改动
   —— 静默数据损坏，无任何错误信号。冲突的 update 必须**当场**被拒，
   不能等 abort 时再补救（见 7.11.1）。
14. **取锁必须在写日志之前**：日志已写而取锁失败，会留下「以为自己改过
   某页」的日志，Undo 据此覆盖别人的数据（见 7.11.5）。
15. **锁持有到事务结束**：abort 之前释放会让别的事务看到正在被回滚的
   中间状态；commit 之前释放更糟——commit 的 fsync 可能失败，事务状态
   不确定（见 7.11.6）。
16. **缓存类结构坏了只能回退，绝不能报错**：段清单与稀疏索引都能从段文件
    重建，因此它们的任何问题（缺失 / 损坏 / 版本不符 / 越界）都只许退化为
    全扫描，不许变成读错误——否则一个可重建的缓存损坏会让恢复直接不可用
    （见 7.1 / 7.4.1）。
17. **检查点的 ATT 必须完整记录活跃事务**：漏记一个事务意味着恢复不会 Undo
    它，其未提交改动会留在页上**变成可见数据**——没有报错、没有告警。
    所以 ATT 由 `Transaction` 自动维护，且 Analysis 必须从该 ATT 种子开始
    （见 7.10.8）。
18. **事务表的 `last_lsn` 单调**：`touch()` 忽略更小的值。回退会让 Undo 从更早
19. **恢复必须清理活跃事务表**：恢复期用裸 `wal.append()` 写 ABORT，不经过
    `Transaction::abort()`，注册表不会自动更新。残留的幽灵事务会让后续检查点
    记错 ATT，并被保留策略的 `first_lsn` 下界**永久钉住 WAL 回收**（见 7.10.8.3）。
20. **LSN 不得复用**：新记录的 LSN 必须大于日志中已有的一切。段的滚动与崩溃
    恢复都可能让「当前段为空」，此时末尾 LSN 必须取**上一段**的 `last_lsn`，
    否则分配器从 1 重来，`prev_lsn` 链与 Redo 幂等判定同时失效，且无任何报错
    （见 7.6.2）。
21. **滚动流程的正常中间态不能当损坏**：比段头还短的段文件是「创建文件」与
    「写段头」之间崩溃留下的，必然不含记录（记录只能在段头写完后追加）。当成
    损坏会让一次滚动中的崩溃永久锁死 WAL（见 7.6.1）。
22. **`truncate` 必须同时停写线程并回退分配器**：只转调 `SegmentManager::truncate`
    会留下 LSN 空洞（`durable_lsn` 是连续前缀 ⇒ 之后每次 `flush()` 永久挂起），
    而写线程仍持旧 `next_expected_lsn_` 时它连 `stop_and_join()` 都收不回来
    （见 7.6.3）。
23. **挂起不能当失败信号**：测试里的挂起表现为整个进程卡死，CI 只看到超时。
    要先用不依赖等待的断言把根因钉住，挂起检测放在有界等待里，且检测到挂起后
    必须**泄漏**那个引擎再返回——否则析构本身就会卡死，失败信息永远打不出来
    （见 7.6.3）。
24. **Windows 上先关引擎再删目录**：`std::filesystem::remove_all` 对仍有打开句柄的
    文件会抛 `filesystem_error`；测试里没人接 → `terminate` → `0xC0000409`。
    表现为「用例跑完却崩在最后一行」，与真实缺陷极难区分。
25. **注入点的异常未必传播到调用方**：写在写线程里的 `FAULT_POINT` 会被
    `FlushCoordinator` 就地捕获并转成 flush 错误。判定「是否触发」要用
    `FaultInjector::is_armed()`，靠 `try/catch` 会误判成「注入点不存在」。
26. **有界等待必须 join 正常路径，只 detach 超时路径**：标志位是在线程**返回
    之前**置位的，所以 detach 之后线程可能仍在运行、而它持有 `WalEngine&`。
    调用方随后销毁引擎，线程收尾时就会访问已释放的引擎 —— 症状是「崩在毫不
    相干的地方、时机飘忽」，本轮实测崩在下一阶段、所有打印都已输出之后。
27. **引擎一旦卡死或写线程报错，就不可安全析构**：`stop_and_join()` 会等一个
    再也不会前进的 `durable_lsn`。此时唯一能产出失败信息的做法是先把信息写
    stderr 并 flush，再 `_Exit(1)`；泄漏引擎会在进程退出时与那个仍运行的线程
    并发使用 CRT 内部状态，表现为 `0xC0000409` 且输出全丢。
28. **索引偏移只属于它所在的那一段**：跨段范围读时只有第一个相交的历史段能
   用索引前移起点。把一段的偏移套用到别的段文件上，会 seek 到记录中间，
   报出 `record magic mismatch` 这种看似数据损坏实为用错索引的错误
   （见 7.4.2）。
29. **性能优化必须可观测**：索引是性能改进，禁用它不改变任何返回值，
   正确性测试全都发现不了。必须有读放大之类的统计；而统计必须打在
   「真正使用」的位置，不是「找到」的位置（见 7.4.4）。
30. **未知 ≠ 无需求**：外部消费者（复制/备份）未注册或未报水位时，其需求是
   **未知**而非 0。当成 0 会在「复制刚接上」的窗口删掉日志，从库永久缺日志
   且无任何报错。默认必须拒绝回收（见 8.2.2）。
31. **保留策略必须同时保护检查点自己**：检查点记录就在 WAL 里，删掉它
   `recover()` 直接失败。「redo 起点之前的都能删」是错的（见 8.2.4）。
32. **保留窗口必须在删除之前收紧**：先算「最多能删几段」再定水位，然后才删。
   事后再检查窗口毫无意义——段已经删了（见 8.2.5）。
33. **`truncate` 删尾部，`discard_before` 删头部**：方向相反，是两个操作。
   只有 `truncate` 时 WAL 目录只能单调增长（见 8.3）。

尚未保证的：备份侧的真实归档工具（水位登记接口已有，见 §8.2；复制侧水位
已由 shipper 接入，见 §8.4）、变长更新与行级 DELETE（见 7.9.7）。
异步 / 周期性检查点已由 `CheckpointManager` 实现并测试覆盖（见 §2.2）。

---

## 三、基础类型

### 3.1 Result / Status `[已实现]`

`include/wal/result.h`。**无返回值场景用 `Status`，不能用 `Result<void>`** ——
`Result<T>` 的成员 `T value_{}` 对 `void` 是非良构，模板无法实例化。

```cpp
template <typename T>
class Result {
public:
    static Result Ok(T value) { return Result(std::move(value), {}); }
    static Result Err(std::string msg) { return Result({}, std::move(msg)); }

    bool ok() const noexcept { return error_.empty(); }
    const std::string& error() const noexcept { return error_; }
    T& value() { return value_; }
    const T& value() const { return value_; }
private:
    Result(T value, std::string err)
        : value_(std::move(value)), error_(std::move(err)) {}
    T value_{};
    std::string error_;
};

class Status {   // 独立类，非 Result<void>
public:
    static Status Ok() { return Status({}); }
    static Status Err(std::string msg) { return Status(std::move(msg)); }
    bool ok() const noexcept { return error_.empty(); }
    const std::string& error() const noexcept { return error_; }
private:
    explicit Status(std::string err) : error_(std::move(err)) {}
    std::string error_;
};
```

`ok()` 以 `error_` 是否为空判定，因此 `Status::Err("")` 会被误判为成功——
所有错误消息必须非空。

### 3.2 ByteView `[已实现但未接入]`

`include/wal/byte_view.h`，C++17 替代 `std::span` 的只读字节视图。
当前**没有任何代码引用它**（`WalEngine::append` 直接收
`std::vector<std::byte>`，见 13.1）。

```cpp
class ByteView {
public:
    ByteView() = default;
    ByteView(const std::byte* data, size_t size) : data_(data), size_(size) {}
    template <size_t N>
    ByteView(const std::array<std::byte, N>& arr)
        : data_(arr.data()), size_(N) {}
    const std::byte* data() const noexcept { return data_; }
    size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }
    const std::byte* begin() const noexcept { return data_; }
    const std::byte* end() const noexcept { return data_ + size_; }
    const std::byte& operator[](size_t i) const { return data_[i]; }
private:
    const std::byte* data_{nullptr};
    size_t size_{0};
};
```

注：`ByteView` 与 `bit_cast_cxx17` 定义在**全局命名空间**，
而其余全部类型在 `wal::` 命名空间内。接入时需一并迁移。

### 3.3 LSN `[已实现]`

`include/wal/lsn.h`。LSN 是**每条记录 +1 的逻辑序号**，不是字节偏移。

```cpp
using Lsn = uint64_t;

constexpr Lsn kNullLsn = 0;
constexpr Lsn kMaxLsn  = std::numeric_limits<Lsn>::max();

// 单段文件的**字节**容量上限
constexpr uint64_t kDefaultSegmentCapacity = 64ULL * 1024 * 1024;  // 64MB
```

**LSN 不能反推文件位置**，因此段边界完全由 `SegmentManager` 维护的
**段目录**决定——`std::vector<SegmentInfo>`，每段记录
`seg_no` / `first_lsn` / `last_lsn` / `valid_bytes`（见 7.1）。

段文件命名：`%016llu.wal`，如 `0000000000000000.wal`。**段号必须连续**——
`open()` 检测到缺口即报错，因为缺口意味着数据缺失，不能当作「中间没有数据」。

### 3.4 LSN 分配器 `[已实现]`

`include/wal/lsn_allocator.h`。`relaxed` 足够——递增性由计数器本身保证。

```cpp
class LsnAllocator {
public:
    Lsn allocate() noexcept {
        return next_lsn_.fetch_add(1, std::memory_order_relaxed);
    }
    Lsn peek() const noexcept {
        return next_lsn_.load(std::memory_order_relaxed);
    }
    void reset(Lsn start) noexcept {   // open() 与 recover() 都调用
        next_lsn_.store(start, std::memory_order_relaxed);
    }
private:
    std::atomic<Lsn> next_lsn_{1};
};
```

**`open()` 必须重置分配器**（详见 7.6）——否则分配器从 1 开始，
而写线程的 `next_expected_lsn_` 取自 `file_end_lsn_`，两者永不相遇，
`append()` 会永久挂起。

---

## 四、WAL 格式

### 4.1 记录头 `[已实现]`

`include/wal/format.h`。布局 48 字节，`#pragma pack(1)`。

```cpp
#pragma pack(push, 1)
struct WalRecordHeader {
    uint32_t magic;       // kRecordMagic = 0x57414C21 ("WAL!")
    uint16_t version;     // kFormatVersion = 2（v1 为旧折叠 CRC，不兼容）
    uint16_t flags;       // 恒为 0
    uint64_t lsn;
    uint64_t prev_lsn;    // 同事务上一条记录；CLR 中复用为 undo_next_lsn
    uint64_t txn_id;
    uint32_t type;        // RecordType
    uint32_t length;      // body 字节数
    uint32_t crc32c;
    uint32_t padding;     // 恒为 0
};
#pragma pack(pop)

static_assert(sizeof(WalRecordHeader) == 48, "header size must be 48");
static_assert(offsetof(WalRecordHeader, crc32c) == 40,
              "crc32c must be preceded by exactly 40 bytes");
```

**CRC 覆盖范围 = `crc32c` 字段之前的 40 字节 + body**，排除 `crc32c` 自身与
`padding`。若写成「覆盖整个 header」会自指。第二个 `static_assert` 就是为了
在字段增删时强制同步此约定。

记录类型（`RecordType`，已定义但仅 BEGIN/UPDATE/COMMIT/NOP 有测试覆盖）：

```cpp
enum class RecordType : uint32_t {
    BEGIN = 1, UPDATE = 2, INSERT = 3, DELETE = 4,
    COMMIT = 10, ABORT = 11, CLR = 12,
    CHECKPOINT_BEGIN = 20, CHECKPOINT_END = 21,
    SEGMENT_SWITCH = 30, NOP = 31,
};
```

`WalRecord::Make()` 是唯一构造入口（`src/format.cpp`），负责填字段并算 CRC。

### 4.2 段头 `[已实现]`

```cpp
#pragma pack(push, 1)
struct SegmentHeader {
    uint32_t magic;        // kSegmentMagic = 0x5345474D ("SEGM")
    uint16_t version;
    uint16_t reserved;
    uint64_t segment_no;
    uint64_t start_lsn;
    uint32_t crc32c;       // 覆盖前 24 字节
    uint32_t padding;
};
#pragma pack(pop)
static_assert(sizeof(SegmentHeader) == 32, "segment header size must be 32");
```

段头有两项一致性校验（`scan_segment`，7.2）：CRC 必须匹配，
且 `hdr.segment_no` 必须与文件名一致。任一不符即拒绝启动——
段头位翻转或文件被改名/错位都不应被静默接受。

`start_lsn` 在新段创建时写 `kNullLsn`，首条记录写入后用 `pwrite` 回填。

### 4.3 块头 `[未实现]`

`BlockHeader` / `kBlockMagic` 在 `format.h` 中有定义和 `static_assert`，
但**写入路径完全不写块头**。段文件是裸记录流：

```text
[SegmentHeader 32B][WalRecordHeader 48B][body]... [WalRecordHeader 48B][body]...
```

Torn write 检测因此只能依赖记录级 CRC，无法按块界定损坏范围。

### 4.4 CRC32C `[已实现]`

`include/wal/crc32c.h`。**SSE4.2 硬件加速 + slicing-by-8 软件回退**。

无条件使用 `_mm_crc32_u*` 会在不支持 SSE4.2 的 CPU（老旧服务器、部分虚拟机
屏蔽该特性）上触发 SIGILL。因此做一次运行时特性检测：

```cpp
inline bool has_sse42() {
#if defined(__GNUC__) || defined(__clang__)
    static const bool ok = __builtin_cpu_supports("sse4.2");
    return ok;
#elif defined(_MSC_VER)
    return true;   // MSVC x64 起始终提供 CRC32 指令
#else
    return false;
#endif
}
```

两个函数：`crc32c()`（一次性，标准口径）与 `crc32c_extend()`（增量，
入参为**未取反的内部状态**，初值 `0xFFFFFFFF`，调用方最后统一取反一次）。
记录 / 段头 / 页尾块统一用 `crc32c_extend` 组合多个缓冲区后取反一次的
**标准 CRC-32C**（见 `format.cpp` 的 `record_crc` / `segment_header_crc`、
`buffer_pool.cpp` 的 `page_trailer_crc`）。

> **版本 2 前的旧实现是「双重折叠」**：把已折叠值当未折叠状态续算再取反，
> Make/verify 对称所以自洽，但不是标准 CRC-32C，且与 v2 的磁盘数据完全不
> 兼容——这正是 `kFormatVersion` 升 2 的原因。读路径拒绝更高版本，不提供
> 两种口径的兼容。

标准测试向量（RFC 3720 Appendix B.4）：`"123456789" -> 0xE3069283`。
MSVC 分支用 `__cpuid` 检测 SSE4.2（ECX bit 20），不支持则走软件表——
「MSVC 始终提供 CRC32 指令」的说法是错的，编译器允许生成不等于 CPU 支持。

> 注意软件回退的 slicing-by-8 实现：每个 8 字节拆成两个 32 位字，
> 查表索引**必须掩码到 0xFF**。写成 `tbl[0][v >> 24]`（`v` 为 `uint64_t`）
> 会越界访问——这个缺陷曾导致测试直接段错误。

---

## 五、写入路径

### 5.1 append `[已实现]`

`WalEngine::append`（`src/wal_engine.cpp`）：

1. `allocator_.allocate()` 取 LSN
2. `WalRecord::Make()` 填头并算 CRC
3. 序列化为 `header + body` 连续字节（一次堆分配 + 两次 `memcpy`）
4. 按 `hash(thread_id) % kStripeCount` 选 stripe，`try_push`
5. `notify_pending()` 唤醒写线程

背压：ring 满时自旋重试。**必须检查写线程是否仍在运行**：

```cpp
size_t idx = stripe_for_this_thread();
while (!coordinator_->try_push(idx, lsn, wire)) {
    if (!coordinator_->running()) {
        return Result<Lsn>::Err("wal writer stopped; record not accepted");
    }
    coordinator_->notify_pending();
    std::this_thread::yield();
}
```

漏掉这个检查，写线程一旦停止（如故障注入触发）就永久挂死调用方——
ring 再也不会被排空。

### 5.2 事务层 `[已实现]`

`include/wal/transaction.h`、`src/transaction.cpp`，测试
`tests/transaction_test.cpp`。WAL-before-page 由 update() 的
「append → touch → apply」顺序结构化保证（全程持 `append_gate` 共享锁，
与检查点采集互斥，见 §7.10.8）。

提交/回滚是**幂等状态机**，不是「append + flush」两行：

```
TxnRunState:
  kNew → kRunning → kCommitPending → kCommitted
                  → kAbortPending  → kAborted
```

- `kCommitPending`：COMMIT 已追加但未持久化。此时**不能** abort（再写 CLR
  会让 Analysis 看到「已注销事务的后续记录」，整份 WAL 拒绝恢复），唯一
  安全动作是重试 `commit()`（只重 flush）或 fail-stop reopen。
- `kAbortPending`：CLR 已全部写完、ABORT 已追加但未持久化。此时**不能**
  重走回滚——再写一遍 CLR + ABORT 会在 ABORT 之后出现 CLR，同样判链断裂。
  唯一安全动作是重试 `abort()`（只重 flush + flush_dirty + 注销）。
- 终态记录各只追加一次（`commit_appended_` / `abort_appended_` 幂等闸门）。
- commit 在 `append_gate` 共享锁内完成「append COMMIT → 注册表置
  kCommitted → flush → remove」全过程；检查点快照（独占）因此不可能看到
  「kActive 但 COMMIT 已落日志」的中间态（S1 的根因）。
- flush 失败时注册表条目与行锁**有意保留**（fail-stop 语义），析构函数
  打 stderr 后原样留给恢复期裁决。

### 5.3 组提交 `[已实现]`

`FlushCoordinator::wait_durable`：

```cpp
Status FlushCoordinator::wait_durable(Lsn target) {
    std::unique_lock<std::mutex> lock(mutex_);
    // 三者之一才返回。缺任一条件都会导致 flush() 永久阻塞。
    waiter_cv_.wait(lock, [&] {
        return durable_lsn_.load(std::memory_order_acquire) >= target ||
               error_lsn_.load(std::memory_order_acquire) != kMaxLsn ||
               !running_;
    });
    if (error_lsn_.load(std::memory_order_acquire) != kMaxLsn) {
        return Status::Err(error_msg_);
    }
    return Status::Ok();
}
```

谓词必须覆盖三种退出路径：**持久化到位 / 发生错误 / 写线程停机**。
缺少「写线程停机」会让停机时所有等待者挂死；缺少「发生错误」会让
写失败后等待者永久阻塞。

多个事务的 COMMIT 合并为一次 `fsync`，显著提升 TPS。

---

## 六、并发架构

### 6.1 无锁环形缓冲区 `[已实现]`

`include/wal/wal_ring_buffer.h`，Vyukov MPSC 有界队列。
每个 stripe 一个，容量 `kRingCapacity = 1024`，stripe 数 `kStripeCount = 4`。

**槽位 `seq` 必须初始化为自身逻辑索引**：

```cpp
WalRingBuffer() {
    for (size_t i = 0; i < Capacity; ++i) {
        slots_[i].seq.store(i, std::memory_order_relaxed);
    }
}
```

若初始化为 0：`pos=0` 时 `diff = 0 - 0 = 0` 可写，但 `pos=1` 时读到相邻
槽位的 `seq=0`，`diff = 0 - 1 = -1 < 0` 被误判为「缓冲区满」，
**第一条之后就再也写不进去**。

配套地，判满用 `pos` 而非 `pos + 1`：

```cpp
bool try_push(Lsn lsn, const std::vector<std::byte>& data) {
    uint64_t pos = write_pos_.load(std::memory_order_relaxed);
    for (;;) {
        Slot& slot = slots_[pos & mask_];
        uint64_t seq = slot.seq.load(std::memory_order_acquire);
        intptr_t diff = static_cast<intptr_t>(seq) -
                        static_cast<intptr_t>(pos);
        if (diff == 0) {
            if (write_pos_.compare_exchange_weak(
                    pos, pos + 1, std::memory_order_relaxed)) {
                slot.data = data;
                slot.lsn = lsn;
                slot.seq.store(pos + 1, std::memory_order_release);
                return true;
            }
        } else if (diff < 0) {
            return false;  // 满
        } else {
            pos = write_pos_.load(std::memory_order_relaxed);
        }
    }
}
```

`drain()` 单消费者（写线程独占），遇未发布槽位即 `break`：

```cpp
size_t drain(std::vector<PendingEntry>& out) {
    uint64_t rpos = read_pos_.load(std::memory_order_relaxed);
    uint64_t wpos = write_pos_.load(std::memory_order_acquire);
    while (rpos < wpos) {
        Slot& slot = slots_[rpos & mask_];
        if (slot.seq.load(std::memory_order_acquire) != rpos + 1) break;
        out.push_back(PendingEntry{slot.lsn, std::move(slot.data)});
        slot.seq.store(rpos + Capacity, std::memory_order_release);
        ++rpos;
    }
    read_pos_.store(rpos, std::memory_order_release);
    return ...;
}
```

**`drain` 释放槽位**——取出的条目必须由调用方持有，丢弃即永久丢失。
且 `break` 会在 stripe 内留下空洞，这是 6.3 存在的原因。

### 6.2 stripe 选择 `[已实现]`

```cpp
static size_t stripe_for_this_thread() {
    return static_cast<size_t>(
        std::hash<std::thread::id>{}(std::this_thread::get_id()) % kStripeCount);
}
```

哈希分布未做统计验证；`kStripeCount = 4` 与 1024 容量均为固定常量，
不可配置。

### 6.3 写线程：只写连续前缀 `[已实现]`

这是本实现最关键也最容易写错的部分。

**问题**：`drain()` 遇空洞即 `break`，所以 LSN 6 可能已发布而 LSN 5 尚未。
若直接写入，段文件内会出现 `...4, 6, ...`，之后补写 5 就变成 `...4, 6, 5...`，
**破坏「段文件内 LSN 严格递增」这一恢复所依赖的不变量**。
实测（修复前）4 线程 × 3000 次并发 append 可稳定产生 53 处相邻逆序。

`std::sort` **只保证批次内有序**，批次之间仍会逆序。真正的修法是
只写从 `next_expected_lsn_` 开始的连续前缀：

```cpp
drain_all(pending_);                       // pending_ 是成员，非局部变量
std::sort(pending_.begin(), pending_.end(), by_lsn);

size_t run = 0;
while (run < pending_.size() &&
       pending_[run].lsn == next_expected_lsn_ + run) {
    ++run;
}

if (run == 0) {
    // 空洞未填平。等待期间不能持有 mutex_（否则生产者无法推进 try_push）
    // 用「生产者置位 gap_wakeup_ + 写线程短睡复查」握手
    for (int i = 0; i < 10 && !gap_wakeup_.load(acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    continue;
}

size_t appended = 0;
for (; appended < run; ++appended) {
    if (!segments_.append(pending_[appended]).ok()) break;  // 失败即中止
}
if (appended > 0) next_expected_lsn_ = pending_[appended - 1].lsn + 1;
pending_.erase(pending_.begin(), pending_.begin() + appended);

segments_.sync();
durable_lsn_.store(pending_[appended-1].lsn, std::memory_order_release);
```

正确性依据：LSN 由 `fetch_add(1)` 连续分配，且 `append()` 必会 push 成功
（自旋重试直到成功），故每个已分配 LSN 最终都会出现，
`next_expected_lsn_` 起的连续前缀总能被完整取出。

**五条必须遵守的约束**：

1. **`pending_` 必须是成员变量**。`drain()` 释放槽位，局部变量析构即丢数据。
2. **等待空洞时不能持 `mutex_`**。生产者 `try_push` 路径需要它，
   持锁等待会死锁。
3. **`writer_cv_` 谓词必须含 `!retry_batch_.empty()`**。否则写失败后
   无人再触发 `notify`，重试永不开始，所有 `flush()` 永久阻塞。
4. **错误发布顺序**：先在锁内写 `error_msg_`，再 `release`-store
   `error_lsn_`（`report_error()` 封装）。反序会让等待者读到空消息。
5. **已 append 成功的 LSN 绝不重写**。即使随后 `fsync` 失败，
   `next_expected_lsn_` 也必须推进——重写会产生重复记录。
   此时该批处于「是否持久化未知」状态，诚实做法是 `report_error` 让上层决定。
   重启后 `scan_segment` 要么看到它们（正常），要么当作 torn 尾部截断，
   两种情况都不产生空洞或重复。

**`durable_lsn_` 不会越过未落盘的 LSN**。这看似是隐患：`append()`
先 `allocate()` 再 `try_push`，中间若被抢占，更大的 LSN 可能先发布。
但**只写连续前缀**这一条把它彻底关掉了：

- 写线程只写从 `next_expected_lsn_` 开始的连续前缀，
  `next_expected_lsn_` 只在对应 LSN 真正写入后才前移
- 因此 LSN 6 落盘的前提是 LSN 5 已经落盘——否则 5 是个空洞，
  前缀在 4 处就断了，6 根本不会被写
- `durable_lsn_` 始终是某条**连续已落盘前缀**的末尾

推论：凡是 `<= durable_lsn_` 的 LSN 都真的在文件里，`flush(小LSN)` 不可能
误报成功。该性质由 `test_durable_lsn_has_no_gaps` 直接断言，
并经变异测试确认（把前缀限制改回「整批写入」后该用例会失败）。

### 6.4 k 路归并 `[未实现]`

每个 stripe 内部 LSN 天然单调（`write_pos_` 单调递增），
故 4 个 stripe 可做 4 路归并（O(n log 4)）替代全量 `std::sort`。
当前用 `std::sort`，stripe 数少时差距可忽略。

---

## 七、段管理与恢复

### 7.1 段目录 `[已实现]`

段边界由**累计字节数**决定（`WalOptions::segment_capacity`，默认 64MB），
与 LSN 无关。因为 LSN 是记录序号、无法反推文件偏移，`SegmentManager`
必须显式维护段目录：

```cpp
struct SegmentInfo {
    uint64_t seg_no{0};
    Lsn first_lsn{kNullLsn};   // 空段为 kNullLsn
    Lsn last_lsn{kNullLsn};
    uint64_t valid_bytes{0};   // 含段头的有效字节数
};

std::vector<SegmentInfo> segments_;   // 按 seg_no 升序，LSN 范围单调不交叠
```

容量滚动发生在 `append()` 内：

```cpp
const uint64_t rec_size = sizeof(WalRecordHeader) + rec.body.size();
// write_off_ > kSegHdrSize 的条件保证单条超大记录仍能写入（独占新段），
// 否则它永远写不进去
if (write_off_ > kSegHdrSize && write_off_ + rec_size > segment_capacity_) {
    const Status st = roll_to_locked(current_seg_ + 1);
    if (!st.ok()) return st;
}
```

新段的 `SegmentHeader::start_lsn` 写 `kNullLsn`，在首条记录写入后
用 `pwrite` 回填（`patch_segment_start_lsn`）——此时才知道真实的首 LSN。

**目录条目必须按 `seg_no` 定位**（`index_of_segment_locked`），不能用
`current_index_locked()`：后者按 `current_seg_` 查找，而 `current_seg_`
在切换完成前仍是「上一段」，`open()` 首次进入时更是默认值 0。
用错会把扫描结果写进别的段目录项——这个 bug 曾导致重开后段目录整体错位、
跨段扫描漏掉 59 条记录。

`open()` 做两项一致性校验，任一不通过即**拒绝启动**：

| 校验 | 错误信息 | 为什么必须失败 |
|------|---------|--------------|
| 段号连续 | `segment sequence gap` | 缺口意味着数据缺失，不能当作「中间没有数据」 |
| 段间 LSN 不交叠 | `segment LSN overlap` | 段内 LSN 递增是恢复扫描的前提 |

第三项（段头 `segment_no` 与文件名一致）在 `scan_segment` 内校验，见 7.2。

### 7.1.1 段目录清单 `[已实现]`

段目录若每次 `open()` 都靠扫描全部段文件重建，启动成本是 O(整个 WAL)。
清单把**已关闭段**的 `(seg_no, first_lsn, last_lsn, valid_bytes)` 落盘，
使 `open()` 只需读清单 + 扫最后一个段。

`include/wal/manifest.h`，append-only 格式：

```text
[ManifestHeader 24B][ManifestEntry 40B][ManifestEntry 40B]...
```

逐条 CRC（而非整份 CRC）使追加为 O(1)，且损坏只影响单条。
清单**只覆盖已关闭段**——当前段永远重扫，因为它可能留有 torn 尾部。

**关键性质：清单是缓存，不是真相。段文件才是真相。**

| 情形 | 处理 |
|------|------|
| 清单不存在 / magic 不符 / 尾部损坏 | 静默回退全量扫描 |
| 清单条目数或 `seg_no` 与目录不符 | 静默回退全量扫描 |
| **清单列出某段、文件却不在** | **拒绝启动**——这是数据缺失，不能回退 |
| 清单写失败 | 置 `manifest_broken_`，本次会话不再信任磁盘清单 |

崩溃安全性由写入顺序保证：

```
fsync(旧段) → 追加清单条目 → fsync(清单) → 创建新段
```

崩溃在任一步之间，清单只会**落后于**目录（→ open 回退全量扫描，安全），
绝不会出现「清单说有、文件却没有」的情况——因为条目只在段数据已 fsync
之后才追加。

`open()` 结束时调用 `rewrite_manifest_locked()` 自愈：把已关闭段的条目
一次性写齐，使下次 open 只需 O(段数)。`truncate()` 删段后也必须重写，
否则清单里多出的已删段会让下次 open 误判为数据缺失。

`manifest_rewrite()` 走「写临时文件 + rename」，避免写到一半留下不可用清单。

### 7.2 段扫描：区分 torn write 与真实损坏 `[已实现]`

`src/segment_manager.cpp::scan_segment`。**这是静默数据丢失的主要防线。**

| 情形 | 判据 | 处理 |
|------|------|------|
| torn write（合法） | 记录声明长度超出文件末尾，或**末条**记录 CRC 失败 | 静默截断到最后合法记录 |
| 真实损坏 | 文件**中部** magic 不符或 CRC 失败 | **拒绝启动**，返回错误 |

```cpp
if (rh.magic != kRecordMagic) {
    res.error = "record magic mismatch at offset " + ...;   // 报错
    break;
}
if (off + total > fsize) break;              // 尾部不完整 → 合法

if (!verify_record(rh, body)) {
    if (off + total >= fsize) break;         // 末条失败 → 合法 torn write
    res.error = "CRC mismatch at offset " + ...;  // 中部失败 → 真实损坏
    break;
}
```

**若不区分这两类**，文件中段的位翻转会被当作 torn write 静默截断，
直接丢弃已提交事务的数据。

扫描同时收集首/末 LSN 与稀疏索引，一次扫描完成定位。
**历史段也会被扫描**（全量回退路径需要），故历史段损坏同样会拒绝启动。

### 7.3 read_range：段缺失与损坏都必须报错 `[已实现]`

段丢失（磁盘故障 / 误删）是真实的数据缺失，**绝不能 `continue` 跳过**：

```cpp
const int rfd = io::open_rd(path.c_str());
if (rfd < 0) {
    return Result<std::vector<WalRecord>>::Err("segment missing: " + path);
}
```

**读到的记录校验失败时必须报错，而不是 `break` 后返回残缺结果。**
这条在清单路径下尤其关键：`open()` 不再扫描历史段（清单是缓存），
历史段的损坏只有在这里才可能被发现。若读路径只是静默停止并返回
`Status::Ok()`，恢复逻辑会拿到残缺日志而毫无察觉。

判据与 `scan_segment` 相同，但**只有当前段允许 torn write**：

| 情形 | 当前段 | 历史段 |
|------|--------|--------|
| 记录头不完整 | 合法，停止 | **报错** |
| magic 不符且位于尾部 | 合法，停止 | **报错** |
| 记录截断 | 合法，停止 | **报错** |
| CRC 失败且是最后一条 | 合法，停止 | **报错** |
| 其余 | **报错** | **报错** |

历史段已关闭并 fsync，其任何一条记录读不出来都是真实损坏——
把它当作 torn write 丢掉就是静默丢已提交数据。回归测试
`test_read_path_reports_corruption`。

遍历时利用段目录的有序性剪枝：`last_lsn < start` 的段跳过，
`first_lsn >= end` 的段直接退出。

### 7.4 稀疏 LSN 索引 `[已实现]`

两套索引，作用对象不同：

| | 当前段 | 历史段 |
|---|---|---|
| 载体 | 内存 `SegmentManager::index_`（`std::map<Lsn, uint64_t>`） | 边车文件 `<seg>.idx` |
| 何时建立 | 追加时增量维护 | 段滚动时落盘 / `open()` 全量扫描后补写 |
| 生命周期 | 进程内存 | 与段文件同生共死 |

采样间隔都是 `kIndexStride = 256` 条记录一个 `(LSN → 记录起始偏移)` 检查点。
`read_range` 用 `seg_index_seek` 二分找到 ≤ 目标 LSN 的最后一个检查点，
seek 到那里再向前线性扫最多 256 条。

**为什么需要历史段索引**：Undo 沿 `prev_lsn` 链做**随机点查**
（`scan(cur, cur+1)` 一次一条）。Analysis 的 `verify_txn_chains`、
`find_last_checkpoint` 也是点查。没有历史段索引时，重启后在 64MB 段里找
一条记录要读几万个 header，恢复时间随段大小线性增长。当前段的内存索引在
重启后就丢了，所以问题只在「重启后」暴露。

#### 7.4.1 索引是缓存，不是真相

段文件才是真相。因此索引**任何**问题都不得变成读错误：

| 情况 | 处理 |
|---|---|
| 边车缺失 / 损坏 / 版本不符 / 段号不匹配 | 回退从段首扫 |
| 条目区 CRC 失配 | 回退从段首扫 |
| 文件长度与 `entry_count` 不符（截断） | 回退从段首扫 |
| seek 得到的偏移越界 | 夹到 `[段首, valid_bytes)` |

索引错误最多让恢复变慢，绝不能让它让恢复失败或读到错误位置。这与 manifest
的定位一致（7.1）：**能重建的东西都可以是缓存**。

`hist_index_locked()` 对「查不到索引」的段记一个空条目，避免同一段每次读都
重试读文件。

#### 7.4.2 索引偏移只属于它所在的那一段

跨段范围读时，**只有第一个相交的历史段**能用索引前移起点，后续段必须各自从
段首开始。

这是实测踩到的坑：最初把某一段算出的偏移套用到循环里**每一个**非当前段，
结果段 2、段 3 拿到了段 1 的偏移，seek 到记录中间，报出
`record magic mismatch at offset 35506`——一个看似数据损坏、实为用错索引的
错误。修正方式是让偏移带上它所属的 `seg_no`，读循环里比对后才使用。

#### 7.4.3 truncate 必须让索引失效

截断会改变边界段内后续记录的偏移，边车索引随即指向已删除的区域。必须删除
边界段与被删各段的边车，并清掉内存缓存。代价是该段下次读退化为从段首扫。

#### 7.4.4 读放大与 I/O 碎片统计

`WalEngine::read_stats()` 给出两组计数，回答两个不同的问题：

| 组 | 字段 | 回答 |
|---|---|---|
| 读放大 | `hist_index_hits` / `hist_index_misses` | 稀疏索引有没有被真正用上（跳过段首） |
| I/O 碎片 | `preads` / `bytes_read` / `records` / `range_calls` | 每交付一条记录要几次系统调用 |

两组都必须打在「**真正使用**」的位置，不能打在「找到了」的位置——后者会把
「算出偏移但没用它」也算作命中，指标就成了自欺。这个错误实际发生过两次
（先在找到索引处自增，后在分支内自增而 `off` 未被使用）。

`preads / records` 这个比值是 §7.9.9 的验收判据：逐条 `pread` 时它是 2.0
（头 + 体各一次），顺序缓冲后降到 0.003 量级。`range_calls` 单独计，是因为
「窗口预读有没有生效」只能从它的次数看出来——缓冲只降低单次调用内的 pread，
不改变调用次数。

这两组指标也是唯一能验证「优化真的被用上了」的观测点：索引与缓冲都是**性能**
设施，禁用它不改变任何返回值，正确性测试全都发现不了。`WAL_READ_UNBUFFERED=1`
提供一个精确的 A/B 通道（见 §7.9.9）。

#### 7.4.5 已知限制

- 边车与段文件不在同一事务里更新。段已 fsync 但边车未写时崩溃 → 该段退化为
  全扫，正确但慢。绝不反过来（边车先于段数据落盘）——那会让索引指向尚未
  持久的偏移。故滚动时的顺序是 `fsync(段) → 写边车`。
- 索引只覆盖 `LSN → 偏移`，没有反向的「偏移 → LSN」。按偏移定位（如备份
  工具、页级校验）仍需扫描。
- `hist_index_` 无上限：段被大量创建又截断时缓存会累积。当前规模（单进程、
  单目录独占）下不构成问题，跨重启即清空。
### 7.5 truncate `[已实现]`

`truncate(lsn)` 移除所有 `lsn >=` 给定值的记录，跨段生效。

**核心规则：保留「边界段」，而不是「当前段」。**

1. 找出第一个 `last_lsn >= lsn` 的段 `boundary`——它自身保留（只截尾部），
   其后所有整段删除
2. 关闭当前 fd，删除 `[boundary+1, end]` 的文件（**含当前段**，
   因为截断点落在历史段时当前段整段都在删除范围内）
3. 目录裁到 `[0, boundary]`
4. 打开边界段作为新的当前段，定位 lsn 边界并截断
5. `reindex_current()` + `rewrite_manifest_locked()`

**为什么不能保留当前段**：截断点落在历史段时，边界段与当前段之间
会有若干段被删除。保留当前段就会在它们之间留下**无法填补的段号缺口**，
`open()` 的段号连续性校验随即失败——引擎永久拒绝启动。
正确做法是让边界段成为新的当前段。回归测试 `test_truncate_removes_segments_cleanly`。

截断后必须调用 `reindex_current()` 同步 `file_end_lsn_`：
否则 `recover()` 会用陈旧末尾重置 LSN 分配器，**已截断的 LSN 被重新分配**，
文件中出现重复 LSN。回归测试 `test_no_lsn_reuse_after_truncate`。

### 7.6 open / recover `[已实现]`

```cpp
Status WalEngine::open() {
    if (coordinator_) return Status::Err("engine already open");
    Status st = segments_.open();
    if (!st.ok()) return st;

    // LSN 分配器必须接在文件末尾之后
    const Lsn end = segments_.file_end_lsn();
    allocator_.reset(end == kNullLsn ? 1 : end + 1);

    coordinator_ = std::make_unique<FlushCoordinator>(segments_);
    st = coordinator_->start();
    if (!st.ok()) { coordinator_.reset(); return st; }
    return Status::Ok();
}
```

**`open()` 重置分配器不是可选优化，而是正确性要求。**
写线程的 `next_expected_lsn_` 取自 `segments_.file_end_lsn_`。
若分配器仍从 1 开始，两者永不相遇：写线程死等一个永远不会出现的 LSN，
ring 很快填满，`append()` 的背压自旋就**永久挂起**。
`recover()` 里也做同样的重置，两处必须一致。
回归测试 `test_reopen_then_append`——原有测试全部避开了这个路径
（要么用空目录，要么先调 `recover()`），由模糊测试发现。

`start()` 必须重置 `durable_lsn_` / `error_lsn_` / `error_msg_` /
`next_expected_lsn_`——`recover()` 复用同一 coordinator，旧的
`durable_lsn_` 属于上一段历史，不重置则 `flush()` 会对未验证的新状态
立即返回 OK。

`recover()` 先 `stop_and_join()` 再 `segments_.open()`，避免与写线程
竞争 fd；最后 `start()` 重新拉起服务。

`open()` 失败时必须 `coordinator_.reset()`，否则后续 `open()` 会被
防重入检查永久拒绝。

### 7.6.1 段滚动中途崩溃留下的空段 `[已实现]`

`roll_to_locked` 的顺序是：创建新段文件 → 给**旧段**补清单 → 写新段头 → fsync。
在「创建文件」与「写段头」之间崩溃，磁盘上就多出一个**比段头还短**的
`0000000000000001.wal`。

这**不是磁盘损坏**：

- 记录只能在段头写完之后才追加（`write_off_` 从 `kSegHdrSize` 起），所以短文件
  必然不含任何记录；
- 文件不会因为崩溃而变短，所以「短」只可能是「没写完」。

但 `scan_segment` 原本只认「段头 magic/CRC 正确」或「报错」，于是一个正常中间态
被判成 `segment header invalid` → `open()` 失败 → **一次滚动中的崩溃就让 WAL 永久
锁死**。崩溃恰恰最容易聚集在这种低频事件上，所以这不是理论风险。

处理方式：

| 层 | 做法 |
|---|---|
| `scan_segment` | 文件短于段头 ⇒ 返回「空段」+ `truncated_header` 标记，不报错 |
| `open()` 目录扫描 | `truncated_header` 的段**必须是最新的**；否则拒绝（段目录不可信） |
| `roll_to_locked` | 打开后发现文件短于段头 ⇒ 按「新建」处理，重写段头 |

最后一条尤其关键：少了它，下一条记录会写到 offset 0，**把段头覆盖掉**，这个段
在下次 `open()` 时就会被判为损坏。

#### 7.6.2 空的新段不得让 LSN 从头开始

上一条修好后暴露出一个**既有**缺陷。当前段为空（刚滚动过来、或上面那种崩溃残留
段）时 `file_end_lsn_` 是 `kNullLsn`，而它同时被当作「日志的末尾 LSN」：

- `WalEngine::recover()` 返回 0 → LSN 分配器从 1 重新开始；
- 下一条记录拿到 **LSN 1**，与崩溃前的记录撞号。

LSN 撞号会直接毁掉整份日志——`prev_lsn` 链、Redo 的幂等判定（`page_lsn < rec.lsn`）、
Undo 起点全部失效——**且没有任何错误信号**。

所以 `roll_to_locked` 收尾时：当前段为空（`file_end_lsn_ == kNullLsn`）就把末尾 LSN
取上一段的 `last_lsn`。这条对「滚动后尚未追加任何记录」的正常状态同样正确。

#### 测试

`tests/recovery_test.cpp` 的 `empty_rolled_segment_recovers`：手写一个 0 字节的
`0000000000000001.wal` 模拟滚动中途崩溃，验证

1. `open()` 成功；
2. 崩溃前的 5 条记录一条不少、末条 LSN 不变；
3. 能继续追加，且**新 LSN > 崩溃前末条 LSN**（防 LSN 复用）；
4. 再次 `open()` 仍成功、仍读到 6 条（证明段头被正确重建而非被覆盖）。

变异测试：去掉「空段时取上一段 last_lsn」这一行 → 第 3 条失败，实际 LSN 为 1。

#### 滚动路径上的崩溃注入点

`tests/fault_test.cpp` 的 `test_crash_at_all_roll_points` 覆盖三个此前完全没有
注入点的边界：

| 注入点 | 崩溃后的磁盘状态 |
|---|---|
| `wal_roll_after_new_file_created` | 新段文件已建、段头未写 ⇒ 比段头还短 |
| `wal_roll_after_manifest_append` | 旧段清单已追加、段头未写 ⇒ 清单与目录一致但最新段是空的 |
| `wal_roll_after_header_before_fsync` | 段头已写、未 fsync ⇒ 文件可能短于段头，也可能刚好完整 |

每个注入点的判据：`open()` 必须成功；崩溃前已 flush 的记录一条不少且**字节逐条
不变**；存活 LSN 必须是从 1 起的**连续一段**（尾部允许丢，中间空洞才危险）；
必须能继续追加且新 LSN 不撞号。

#### 两处修复守的是不同路径

| 修复 | 守的路径 | 去掉后被谁抓到 |
|---|---|---|
| `scan_segment` 容忍短文件 | 无清单时 `open()` 的全量扫描 | `empty_rolled_segment_recovers` |
| `roll_to_locked` 重建段头 | 有清单时 `open()` 直接进 `roll_to_locked` | `test_crash_at_all_roll_points`（确定性，见下） |

有清单时 `open()` 跳过全量扫描，短文件只经 `roll_to_locked`，所以第一处修复在
那条路径上完全看不见。反过来只留第一处而不重建段头，则 `write_off_` 停在 0，
`patch_segment_start_lsn` 对 0 字节文件 `pread` 段头失败 → 写线程报错 → 那条记录
被吞掉 → `durable_lsn` 再也不前进。

#### 「重建段头」这条 formerly 只被挂起兜住，现在是确定性的

去掉重建后，症状是**挂起**：写线程卡住，测试只能表现为 CI 超时。本轮补上了
确定性判据 —— 崩溃后追加一条记录并 flush 之后，**直接读最新段的文件头**，
断言它仍是合法段头：

```
最新段必须至少有段头那么长
最新段的段头 magic 已被覆盖 —— 崩溃后追加的记录写进了段头位置，
                              下次 open() 会把这个段判为损坏
最新段段头里的 segment_no 与文件名不符
```

#### 挂起场景的收尾：三条路都试过

| 做法 | 结果 |
|---|---|
| 泄漏引擎再返回 | 进程退出时那个仍卡在等待里的 detached 线程还在跑，CRT 退出路径与它并发 → `0xC0000409`，且 stdout 缓冲区全丢，失败信息一条都看不到 |
| 正常返回让引擎析构 | `~FlushCoordinator` 走 `stop_and_join()`，写线程永远等不到 `durable_lsn` 前进 ⇒ 进程卡死 |
| **报告后立即 `_Exit(1)`** | 采用。失败信息先写 stderr 并 flush，跳过静态析构 |

代价是本进程剩余用例不再跑 —— 引擎一旦卡死，本来也跑不动了。

还有一条相关但独立的约束：**被写入失败的引擎不可安全析构**。写线程报错后
`durable_lsn` 不再前进，析构同样会卡在 `stop_and_join()`。所以 `flush` 返回错误
时也必须走 `_Exit`，不能只是继续往下跑。

> 注入点位于**写线程**里（滚动发生在写线程上），而 `FlushCoordinator` 自己捕获
> `FaultTriggered` 并转成 flush 错误，异常**不会**传播到调用方的 `try`。因此判定
> 「是否触发」要用 `FaultInjector::is_armed()`（命中后自我解除武装），而不是靠捕获
> 异常——否则会误判成「注入点不存在」。

### 7.6.3 `truncate` 必须同时停写线程并回退分配器 `[已实现]`

`truncate` 改两件事：砍掉文件尾、让 LSN 从截断点重新开始。这两件事**都影响正在
运行的写线程**，而 `WalEngine::truncate` 原本只是转调 `SegmentManager::truncate`
—— 于是同进程内 `truncate` + 追加会产生两处缺陷。

**其一：LSN 分配器不回退 ⇒ 日志中间出现永远补不上的空洞。**

```
截断前末条 = 44，truncate(45) 删掉 45..60
追加        → 分配器仍给 61
磁盘上      → 1..44, 61        ← 45..60 永远不会有
```

`durable_lsn` 的语义是**连续已落盘前缀**的末尾。中间缺 15 条就到不了 61，于是
此后每次 `flush()` 都在等一个永远不会到来的 LSN —— **永久挂起，无任何报错**。
（实测中 `flush` 偶尔还能通过，是因为写线程把 61 写出去了；空洞本身仍是错的，
LSN 撞号风险依然存在。）

**其二：写线程仍拿着旧的 `next_expected_lsn_`。**

写线程按 LSN 连续前缀消费，记着自己的 `next_expected_lsn_`。截断后分配器重新
发号，两边对不上 → 写线程等一个永远不会来的 LSN → 它连 `stop_and_join()` 都
收不回来，于是后续的 `open()` / `recover()` **永久挂起**（本轮实测：整个恢复
测试进程卡死）。

修法与 `recover()` 同一套生命周期：

```
1. coordinator_->stop_and_join()   ← 先停写线程
2. segments_.truncate(lsn)
3. allocator_.reset(file_end_lsn() + 1)
4. coordinator_->start()
```

第 2 步失败时**不**重启写线程：段状态已不可信，让它继续跑比明确停用更危险，
调用方应把引擎视为已关闭。

配套还需 `reindex_current()` 具备与 7.6.2 相同的回退：截断点正好是当前段第一
条记录时当前段被清空，而 `reindex_current()` 只扫当前段，`file_end_lsn_` 会停在 0。

#### 测试为什么不能用「挂起」当失败信号

挂起的后果是整个测试进程卡死，CI 上只看到一个超时 job，看不到原因。因此
`test_truncate_then_append_must_not_gap` 分两层：

| 层 | 手段 | 作用 |
|---|---|---|
| 确定性根因断言 | `truncate(cut)` 后下一条记录必须拿到 `cut` | 不需要任何等待，直接指出「分配器没回退」 |
| 有界 flush | detached 线程 + 5 秒等待 | 兜住其它可能的空洞成因 |
| 静态检查 | 读全部段文件验证 LSN 连续 | 不依赖运行时行为 |

检测到挂起后必须**故意泄漏引擎**再返回：挂起时写线程正卡在等一个永远不会来的
LSN 上，析构会走 `stop_and_join()`，而那个线程永远等不到空洞被填平 —— 于是连
「报告失败」这一步都会变成卡死。泄漏是这里唯一能让失败信息真正打出来的办法。

#### 7.6.4 清单声明的边界必须同时约束 open 与读路径 `[已实现]`

`manifest.h` 的前提是「清单是缓存，段文件才是真相」：`open()` 走清单路径时
只读清单、不读段内容，启动成本因此是 O(段数) 而不是 O(WAL 字节数)。这条
优化有一个必须配套的不变量：

> **清单声明的 `valid_bytes` 就是该历史段的读取边界。**
> `open()` 用它判断「文件够不够长」，`read_range` 用它判断「读到哪为止」。

旧实现只有一半：`read_range_stream` 拿 `io::file_size(fd)` 当扫描上界，
`open()` 的清单路径则不核对文件长度。两个数一旦分离就产生两种分裂，都被
定向探针复现（4 KB 段容量的库，写满多段关闭后改一个已关闭段，再 `open` +
`scan`）：

| 外部改动 | 旧行为 | 为什么错 |
|---|---|---|
| 段被截短 100 字节 | `open` OK，`scan` 报 `record truncated at offset 3752` | 数据确实缺失，`open` 却接受了目录，缺失被推迟给调用方 |
| 段被追加 64 字节垃圾 | `open` OK，`scan` 报 `record magic mismatch at offset 4000` | 清单边界外的字节不属于这段日志，报成「记录损坏」是冤枉引擎 |

修法两条，落在同一个逻辑单元上：

1. `open()` 的清单路径逐段核对 `file_size >= valid_bytes`，短了直接拒绝
   （`segment shorter than manifest claims: 0000000000000000.wal (file=3900,
   manifest=4000)`）。这不是「清单过期」——条目只在段数据 fsync **之后**
   才追加，所以清单覆盖的长度必然真实存在过；变短只能来自外部破坏
   （拷贝不全、fsck、误 truncate）。代价是每段一次 stat，仍是 O(段数)。
2. `read_range_stream` 的历史段扫描上界改为 `min(fsize, valid_bytes)`。
   当前段仍用 `fsize`：它的尾部允许 torn write，且 `roll_to_locked` 已按
   扫描结果 truncate 过，两者本来就相等。`valid_bytes == 0` 时退回 `fsize`
   ——只有 `open()` 给当前段放的占位条目会是 0，把 0 当「空段」会读不到
   任何记录。

**`open` 的校验边界到这里为止：结构，不含记录内容。** 记录级破坏（翻一个
body 字节、把 `length` 改大）原理上无法在 O(段数) 的 `open` 里发现——那要求
全扫全部记录算 CRC，等于放弃清单。判据因此必须分开：

- **结构破坏**（段缺失 / 段短于清单 / 段头 CRC 坏）→ `open` 必须拒绝；
- **内容破坏**（记录区被改）→ `open` 可以接受，但读到那里必须报**显式**
  损坏（CRC / magic / truncated）。静默读出旧值或半新半旧仍是红线。

`tests/fuzz_test.cpp` 原先对两者用同一条判据（`open` 成功 ⇒ `scan` 必须
成功），于是 `destroy:poke`（跳过段头、只翻记录区一个字节）必然触发它——
那不是引擎缺陷，是判据与设计边界错配。现在判据按破坏类型分流，内容破坏
只接受上面三类错误形态（`is_explicit_record_corruption`），假成功照旧判
失败。`tests/manifest_boundary_test.cpp` 是不变量的定点回归：干净库建基线
指纹（条数 + 每条 body 的 CRC32C），截短一个已关闭段要求 `open` 拒绝、追加
垃圾要求 `open` + `scan` 都成功且与基线逐条一致。

### 7.7 ARIES Analysis `[部分实现]`

`include/wal/analysis.h`、`src/analysis.cpp`。Analysis 从日志重建 ATT。

```cpp
enum class TxnStatus : uint8_t { kActive, kCommitted, kAborted };

struct TxnState {
    Lsn first_lsn{kNullLsn};    // BEGIN 的 LSN
    Lsn last_lsn{kNullLsn};     // 最后一条日志的 LSN（Undo 起点）
    Lsn commit_lsn{kNullLsn};   // COMMIT/ABORT 的 LSN
    TxnStatus status{TxnStatus::kActive};
};

struct AnalysisResult {
    std::unordered_map<uint64_t, TxnState> active_txns;  // ATT
    std::vector<Lsn> commit_lsns;
    Lsn max_lsn{kNullLsn};        // Undo 起点 = max-recLSN
    uint64_t records_scanned{0};
    uint64_t n_begin, n_update, n_commit, n_abort, n_clr, n_other;
    uint64_t broken_chains{0};    // prev_lsn 链断裂计数
};

AnalysisResult analyze(WalEngine& wal, Lsn start_lsn, Lsn end_lsn);
Status verify_txn_chains(WalEngine& wal, Lsn start_lsn, Lsn end_lsn);
```

**ATT 只含崩溃瞬间仍在进行的事务**。COMMIT/ABORT 后立即从 ATT 移除，
其 COMMIT LSN 记入 `commit_lsns` 供 Redo 界定范围。CLR 视为事务的最后一条日志
（Undo 阶段据此跳过）。

`max_lsn` 是所有活跃事务 `last_lsn` 的**最大值**（ARIES 的 max-recLSN），
不是最小值——Undo 从这里起步才能覆盖所有需要回滚的记录。

#### 三条必须遵守的语义

**1. 绝不臆造事务状态。** 事务的第一条可见记录不是 BEGIN 时（Analysis 从
检查点 LSN 起扫，而事务的 BEGIN 早于该点），**不得**用 `operator[]` 凭空创建
`first_lsn = kNullLsn` 的条目：

```cpp
// 正确
auto it = result.active_txns.find(txn);
if (it == result.active_txns.end()) {
    ++result.broken_chains;      // 计入，让调用方知道日志不完整
    chain_broken[txn] = true;
    continue;                    // 跳过，不入 ATT
}
// 错误：Undo 会从 kNullLsn 起步，等于什么都不回滚 —— 静默丢未提交数据
result.active_txns[txn] = TxnState{};
```

变异测试确认：把这里改回 `operator[]`，`test_missing_begin_not_fabricated`
与模糊测试立即失败。

**2. DPT 尚未实现，且不可用近似替代。** DPT 的 `rec_lsn` 必须来自 buffer pool
刷页时写回的 needs-redo 标记（`begin_checkpoint` 与 `end_checkpoint` 之间）。
在 buffer pool 存在之前无法正确推导——用「页首次被修改的 LSN」之类的近似会让
`redo_start_lsn` 偏小（浪费 I/O）或偏大（漏 redo 直接丢数据）。宁可显式标记未实现。

**3. `prev_lsn` 链校验成本近零，应顺带做。** 每条记录的 `prev_lsn` 必须等于
同事务上一条的 LSN。这能在 Redo 之前发现日志不完整。CLR 的 `prev_lsn` 被重载为
`undo_next_lsn`，其校验需在 Undo 阶段单独处理。

### 7.8 最小页缓存 `[已实现]`

`include/wal/buffer_pool.h`、`src/buffer_pool.cpp`。Redo / Undo / DPT /
WAL-before-page 四项都依赖它，因此先落地一个最小可用版本：固定尺寸页帧 +
pin/unpin + 脏页追踪 + 刷盘。**刻意不做完整 buffer pool**——没有 clock
sweep、没有 victim list 择优、没有多缓冲池。

```cpp
constexpr uint32_t kPageSize = 4096;

struct Page {
    PageId id;
    std::vector<std::byte> data;   // 恰好 kPageSize 字节
    Lsn page_lsn{kNullLsn};        // 已应用到本页的最大 LSN
    bool dirty{false};
    Lsn rec_lsn{kNullLsn};         // 首次变脏时的 LSN = DPT 的 recLSN
    uint32_t pin_count{0};
};
```

持久化后端是 `PageStore` 抽象（`read(id, PageImage&)` /
`write(id, PageImage&)`，PageImage = 页数据 + page_lsn），提供
`FilePageStore` 与测试用的内存实现。

#### 7.8.1 页文件布局（v3）、页级撕裂检测与 doublewrite `[已实现]`

页文件自带头部（`PageFileHeader`，占满 4 KB 块，自带 CRC-32C）声明几何：
`page_size` / `slot_size` / `dwb_slots` / `dwb_slot_size` / `dwb_base` /
`data_base`。打开时逐项与本构建的常量比对，不一致即显式拒绝——按错误的
几何去读页比读不出来更糟。

```
[0, 4096)                PageFileHeader（magic "PGFL"、version=3、crc32c）
[4096, 268288)           64 个 doublewrite staging 槽（每个 4096 + 32）
kPageDataBase + id*4112  第 id 页的槽位（id 从 1 起；0 号不用）
```

页槽 = 4096 字节页数据 + 16 字节 `PageTrailer`（magic "PGTR" + 标准
CRC-32C，覆盖页数据）。槽位数 64 就是单批写页的上限（§12.6）。

- **撕裂页 / 位翻转显式报错**：槽位完整但校验不过 → `read` 返回错误并指明
  页号。绝不静默补零——补零等于把半新半旧的页当空白页，已提交数据从此
  不可见。
- **撕裂可修复**（§12.6）：原位页损坏时，`read` 会先在 doublewrite staging
  里找该页的完整镜像（`magic="DWBS"` + 页 CRC 双重校验）并原地修复。真正
  兜底修复发生在**打开页文件时**——撕裂只由断电产生，而断电必然终结进程。
- **v2（无头部）页文件一律拒绝**：v2 文件没有头部，无法与「全零的新文件」
  区分；静默按 v3 布局解读会把每一页都读错位置。迁移工具见 roadmap 3.3，
  当前没有任何兼容读路径。
- **文件尾部短读**（槽位从未完整写过）仍是新页语义：零页。
- **page_lsn 刻意不持久化**：truncate 会把 LSN 空间回绕（分配器重置到
  `file_end+1`），盘上的旧 page_lsn 与新纪元的 LSN 无法区分——redo 的
  幂等判据会把新纪元 LSN 较小的已提交改动错误跳过（静默丢页更新）。
  重启后 redo 从 redo_start 升序盲重放，等长更新幂等，正确性不依赖它。
- **LSN 回绕后的页缓存清理**：truncate 后页缓存里遗留的 page_lsn/rec_lsn
  属于旧纪元——留着会让 flush_dirty 去等「新纪元几乎到不了」的水位。
  持有 BufferPool 的调用方必须用 `truncate_wal(wal, pool, lsn)`
  （checkpoint.h）：先刷脏页 → 截断 → `handle_lsn_rewind()` 清理干净页的
  旧纪元元数据（有脏页时显式报错，绝不无日志写页）。

#### WAL-before-page 是结构性强制，不是文档约定

```cpp
Result<FlushResult> BufferPool::flush_dirty(WalEngine& wal) {
    // 1. 收集脏页，算出需要的 WAL 位置
    Lsn needed_wal = 所有脏页的 page_lsn 的最大值;
    if (needed_wal != kNullLsn) {
        const Status st = wal.flush(needed_wal);   // ← 强制
        if (!st.ok()) return Err(...);             // 失败则一张页都不写
    }
    // 2. 写页
}
```

**调用方无法通过本接口写出「页已落盘但对应 WAL 未落盘」的状态。**
其代价是：若 `page_lsn` 指向一条根本不存在的日志记录（调用方先标脏、
后写日志），`flush` 会永久等待。这是规则的正确推论，不是缺陷——
所以调用方**必须先写日志再标脏**。

变异测试确认：禁用这段 flush 后，
`test_wal_before_page` 与 `test_no_page_write_when_wal_cannot_sync`
共 5 处断言失败。

#### recLSN 必须在首次变脏时捕获

```cpp
if (!p.dirty) {
    // 此刻捕获。若等到刷盘前才捕获，DPT 会漏掉本页，恢复将跳过它。
    if (p.rec_lsn == kNullLsn) p.rec_lsn = lsn;
    p.dirty = true;
}
if (lsn > p.page_lsn) p.page_lsn = lsn;   // page_lsn 取单调最大值
```

这解决了 §7.7 指出的 DPT 缺口：Analysis 需要的
`recLSN = 首次变脏时的 LSN` 现在有确切来源，`FlushResult::rec_lsns`
即 DPT 内容（`FlushResult::rec_lsns` 已实现返回）。

#### 锁纪律：页内容变更只能在池锁内

`fetch_page` 返回裸 `Page*`，调用方在**池锁外** memcpy 改页内容时，与
`flush_dirty` 在池锁内的整页读并发。这不只是形式上的 data race（UB）：被撕裂
的页会正常落盘，而下面这条路径（`docs/plan-bufferpool-page-race.md` §1.2）
恢复期修不回来——

1. T1 `append(UPDATE, lsn=L)` 之后、memcpy 中途被 T2 撞上；
2. 此时 `mark_dirty(L)` 还没执行，页上 `page_lsn` 仍是旧值 L0 < L；
3. T2 的两阶段复核通过（durable ≥ L0），把**半成品页**写盘；
4. 崩溃。L 的记录可能尚未落盘（flush 只保证到 L0）；
5. 恢复期 Redo 重放不含 L，事务未提交也就没有 Undo 记录——
   **memcpy 半途的垃圾字节永久留在页上，全程无报错**。

因此本页缓存有一条**纪律不变量**（写在 `buffer_pool.h` 文件头，可由评审与
TSAN 共同验证）：

> `Page::data` 与 `Page::page_lsn` 的所有访问都必须在 `mutex_` 内。
> `fetch_page` 返回的 `Page*` 只读（且仅限单线程场景/测试）；
> 一切内容变更走 `apply_bytes`，一切 `page_lsn` 读取走 `page_lsn()`。

```cpp
// 在池锁内一次临界区完成：取页（不在缓存则载入）→ memcpy → 标脏语义。
// 全程持锁 ⇒ 页不可能在此期间被驱逐，调用方无需 pin/unpin。
// lsn 语义与 mark_dirty 一致：首次变脏捕获 rec_lsn，page_lsn 取单调最大。
Status apply_bytes(PageId id, uint32_t offset,
                   const std::byte* img, size_t len, Lsn lsn);

// 只读访问器：不在缓存即返回 kNullLsn（page_lsn 本就不持久化），
// 替代「fetch 后锁外裸读 page_lsn」。
Result<Lsn> page_lsn(PageId id) const;
```

选择这个方案（而不是每页一把 shared_mutex 的页级 latch）的理由：

- **不新增锁、不重排锁序**。页级 latch 要求把 flush 阶段 2 改成
  「池锁内复核 → 解池锁 → 页锁内重新复核 → 写盘」，两阶段复核的证明要整体
  重写；本实现是单进程、页更新是微秒级 memcpy，细粒度并发的收益兑现不了。
- **临界区增量可忽略**：一次 ≤4KB 的 memcpy，而 `flush_dirty` 本来就在池锁内
  做整批 `store_->write`（最多 256 页 × 4KB）。
- 副产品：同一页上的并发更新被干净串行化，消除「不同字节区间各自合法、
  但都与整页读竞争」的灰色地带。

`mark_dirty` 仍对外保留——DELETE 的 after-image 为空（只标脏、不改内容）需要它。
生产代码里锁外改页内容的路径原本只有 `apply_change`（`src/redo.cpp`），现已被
`apply_bytes` 收口；恢复期 Redo、运行时 abort、恢复期 Undo 共用同一函数，
因此一处改动覆盖全部路径。

#### 驱逐策略：只驱逐干净的未 pin 页

容量不足时反复驱逐 `pin_count == 0 && !dirty` 的页。两者都不满足就
**返回错误而非等待**：

- 驱逐脏页 = 丢数据
- 驱逐被 pin 的页 = 破坏调用方持有的指针

等待会把容量问题变成难以诊断的挂起。

### 7.9 ARIES Redo / Undo `[部分实现]`

`include/wal/redo.h`、`src/redo.cpp`，测试 `tests/redo_test.cpp`（15 个用例）。
数据类记录的 body 格式见 `include/wal/data_record.h`：**同时记录
before-image 与 after-image**——只有新值的日志无法 Undo。

Redo 的幂等条件是 `page_lsn >= rec.lsn` 即跳过；page_lsn 已随页持久化
（§7.8.1），未缓存页由 `page_lsn()` 读穿透取得。Redo 与 Undo 均按池容量
分批 `flush_dirty`——工作集超过帧数不再导致恢复失败。恢复扫描
（analysis / redo / find_last_checkpoint）全部走 `scan_stream` 流式接口，
不再一次性物化整份日志（大 WAL 的 OOM 风险）。

**恢复期 Undo 按「所有 loser 的回滚动作按全局 LSN 降序交错」执行**，
不是逐事务完整回滚：两个未提交事务交错写同一字节时，只有全局降序才能把
它们从历史里一致地减掉。残余约束（实现无法消除）：无锁事务与**已提交**
事务写过同一字节时，loser 的 before-image 仍会覆盖 winner 的值——严格
2PL 下不存在这种交错，见 transaction.h 的构造函数约束。

#### 7.9.1 三条必须同时成立的不变量

```
(1) redo 起点 = min{DPT 中所有 recLSN}
(2) undo 起点 = max{所有活跃事务 last_lsn}     ← §7.7 的 max-recLSN
(3) page_lsn 单调推进：任何「应用到页」都设 page_lsn = 该动作日志的 LSN
```

(3) 是前两条能生效的基础。关键细节：**回滚时 `page_lsn` 必须设为新写 CLR 的
LSN，而不是原记录的 LSN**。设成原记录 LSN 会导致后续 Redo 重放到那条 CLR 时
因 `page_lsn < clr.lsn` 而把刚撤销的改动又应用一遍——undo 被静默反转。

#### 7.9.2 CLR 的 Redo 语义：必须重放 before-image

CLR 记录的是**已完成的回滚动作**。因此重放 CLR 时要应用它的 before-image
（即那个回滚动作本身），而不是 after-image。写成 after-image 会把已撤销的
修改重新应用回去。这是 ARIES 实现里最容易搞反的一处。

#### 7.9.3 CLR 必须先写、后改页

```cpp
const Lsn clr_lsn = wal.append(CLR, txn, undo_next, rec.body);  // 先写日志
apply_change(pool, change, clr_lsn, /*undo_action=*/true);       // 再改页
```

于是 `page_lsn == clr_lsn`，`flush_dirty` 会把 WAL 刷到 CLR 的位置才写页——
**CLR 的持久化由此被 WAL-before-page 自动保证**，不需要额外的 fsync 逻辑。
顺序反了（先改页后写 CLR）就会给 CLR 造出一个它本不该有的 WAL-before-page
漏洞。

#### 7.9.4 页的持久化：`PageStore::sync()`

`write()` 返回只说明数据进了 OS 页缓存。若 `flush_dirty` 在 write 之后不
sync 就把页标成干净，「干净」的含义就退化成「已交给内核」——恢复时会把这些页
当成无需 redo，静默丢数据。所以 `PageStore` 有独立的 `sync()`，
且 `flush_dirty` 分两阶段：**写全部页 → sync → 才统一标干净**。sync 失败则
全部保持脏页，下次重试。

#### 7.9.5 flush_dirty 的并发复核

`flush_dirty` 采集脏页后**释放锁**去刷 WAL。这期间别的线程可能把某页的
`page_lsn` 推到更高。若直接写，页上的 page_lsn 就超过了已持久化的 WAL 位置——
WAL-before-page 恰好在「结构性强制」的函数内部被违反，比不做强制更糟。
因此重新加锁后**逐页复核** `page_lsn <= durable_lsn`，不满足则重试；
连续 8 次仍不满足即报错并保持脏页（死循环会把负载问题伪装成挂起）。

复核保证的是 **LSN 与内容的对应关系**，而不只是 LSN 数值：阶段 2 的复核与
整页读在同一次持锁期间完成，而页内容的唯一变更入口 `apply_bytes` 持同一把锁
（§7.8 锁纪律），所以「复核通过后写出的字节」必然就是「复核所对应的那个完整
状态」。缺了这条纪律，复核只校验 `page_lsn` 这个数字，页内容却可以是某次
memcpy 的半成品——WAL-before-page 形式上成立，落盘的仍是撕裂页。

#### 7.9.6 Undo 的遍历语义

按 `last_lsn` 降序处理各事务（max-recLSN 起步，倒着走），使同一事务的逆操作
顺序与原操作顺序相反。沿 `prev_lsn` 链回退时：

- 遇到 CLR → 该段已回滚过，直接跳到它的 `undo_next_lsn`（不重复回滚）
- 遇到 COMMIT/ABORT → 活跃事务不该走到这里，报错（日志与 Analysis 不一致）
- 链上记录不存在 → 报错，不静默跳过
- 全部回滚完为每个事务写 ABORT，最后 `flush_dirty` 让回滚落盘

#### 7.9.7 未解决的问题

- `prev_lsn` 在 CLR 中复用为 `undo_next_lsn`，靠 `type` 区分——
  header 应有独立字段。当前靠类型判断，可读性差。
- 恢复期再次崩溃会丢失 undo 进度（ATT 仅在内存），需周期性落盘
  （checkpoint 未实现）。
- `read_range` 对历史段无索引（7.4），Undo 的随机点查会是 O(段大小)。
  这是**现在做历史段索引的实际理由**——Analysis、页缓存、Redo/Undo
  都已落地，Undo 才真正需要它。
- **变长更新未支持**：UPDATE 的 old_value 与 new_value 必须等长。Undo 是按
  字节区间拷贝 before-image 回页上，**无法把区间缩短**——实测
  `old="keep"(4) → new="dirty"(5)` 回滚后得到 `keepy`，尾部残留一个字节。
  格式本身允许长度不同，但 `validate_update_lengths()` 在 redo/undo 入口处
  显式拒绝并报错，不留到恢复时产生残留。变长更新需要额外的区间截断元数据。
- 行级 DELETE 语义未定义：after-image 为空时本实现不截断页内容。
- 并行 Redo：按 `page_id` 分片，但必须定义页 latch 获取顺序以防死锁，
  并说明 redo 期间是否允许新事务写入（会破坏 truncate 前提）。
#### 7.9.8 Undo 前置校验：把无锁误用变成可检测的失败 `[已实现]`

`include/wal/redo.h`（`undo_change` / `UndoVerify`）、`src/redo.cpp`，
`BufferPool::peek_bytes`（`src/buffer_pool.cpp`），roadmap 1.4a。

**动机**：M7 之后「无锁事务与已提交事务写同一字节」只剩文档约束（§7.9 开头、
`transaction.h`）。施工 powercut 工作负载时真的踩过一次——测试写死了陈旧的
`old_value`，回滚把同页早前已提交的值盖掉，靠旁路意图日志的断言才抓到。
生产调用方犯同样的错时没有任何断言，结果是**不报错但数据错**。

**判据：页当前值必须等于待回滚记录的 after-image。**

待回滚的记录把 `[off, off+len)` 从 `old` 改成 `new`。按全局 LSN 降序回滚，
它之后**没有任何未回滚的写**碰过这段字节，所以页上此刻必须还是 `new`。
不等 → 有别人在这段上写过（loser 与 winner 交错，或日志里的 before-image
本身就是陈旧读）→ 继续写 `old` 就是覆盖不属于该事务的值。

⚠️ 判据**不是**「当前值 == before-image」。同一事务两次改同一段
（`X→Y` 在 lsn 10、`Y→Z` 在 lsn 12）时，降序回滚 lsn 12 之前页上是 `Z`，
而它的 before-image 是 `Y`——拿 before-image 做判据会把完全正确的回滚判成
损坏（假阳性）。这一个反例就足以否掉 roadmap 1.4 里「校验当前值 == before-image」
的表述，实现按 after-image 走。

**顺序不变量：校验必须在写 CLR 之前。**

先写 CLR 再校验，被拒绝的那条 CLR 会永久留在日志里；下一次恢复的 redo
会**无条件**重放它（redo 假定日志是历史事实，不做这种校验），于是被这次
拒绝的覆盖换个时间点补上了——「报了错却照样损坏」。所以 `undo_change`
把三步收进一个函数，顺序写死：

```
1. 校验（peek_bytes 只读快照，不标脏）   ← 不符则中止，不写 CLR、不改页
2. 写 CLR
3. 应用 before-image（page_lsn = CLR 的 LSN，WAL-before-page 自动成立）
```

**边界**（都是显式记录的，不是遗漏）：

| 情形 | 行为 |
|---|---|
| after-image 为空（DELETE 形态） | 没有「应该还在」的值可比 → 跳过校验，按旧行为应用 |
| before-image 为空（INSERT 形态） | undo 本身是 no-op，`apply_change` 早退 |
| 页载入失败（撕裂页） | 直接报错，不当成「值不符」；撕裂由 §12.6 的 doublewrite 处理 |

**策略开关**：`WAL_UNDO_VERIFY=strict|warn|off`，默认 `strict`。

- `strict`：不符即报错，调用方得到 `abort: undo failed: ...` / `recover` 失败。
- `warn`：打到 stderr 后继续。**不是受支持的配置**，只为取证/迁移期观察——
  它明确放行已知的数据损坏。
- `off`：精确复现旧行为，用于 A/B 取证与性能基线。

**检测 ≠ 修复。** 交错一旦发生，没有自动还原的路径：正确值在 winner 的日志
里，但 loser 的回滚无权替 winner 决定最终值。因此严格模式下「锁被误用的库」
会**拒绝继续回滚**（运行时 abort 失败、恢复期 `recover` 失败），这与 1.3 之前
页撕裂的处理一致——宁可打不开，也不静默损坏。区别在于页撕裂有 doublewrite
这份副本可依，这里没有。

**结果**（2026-11-21，Release，故障注入 ON）：

| 用例 | 断言 |
|---|---|
| `redo_test` / `undo_rejects_winner_clobber` | loser `XXXX→YYYY`、winner `YYYY→ZZZZ` 已提交、崩溃时页上是 `ZZZZ` → `undo()` 失败且 `next_lsn` 不变（没写 CLR）、页仍是 `ZZZZ`、不符计数 +1 |
| `txn_test` / `abort_rejects_clobber_of_committed` | 运行时 abort 路径同上；额外断言 `TxnRunState::kRunning`（失败后事务不终结，交给恢复期或重开引擎裁决） |
| `buffer_pool_test` / `peek_bytes_read_only` | `peek_bytes` 不标脏、不改 `page_lsn`、未载入页按需载入后仍是干净页；跨页尾与空区间显式报错 |
| A/B：`WAL_UNDO_VERIFY=off` | 两个用例都改为断言**旧行为确实发生**：页被覆盖成 `XXXX` / `AAAA`，`abort()` 返回成功。这条 A/B 是「修复真的改变了结果」的证据 |

**为什么没有做 1.4b（区间重叠告警）**：它需要一份全局的
`txn_id → (page, offset, len)` 区间表，每次 `update()` 都要在热点路径上
登记并与其他活跃事务比对（加锁或加内存），而它能给出的只是「可能冲突」——
同一页不同区间、同区间顺序写都会误报。恢复期仍然只能靠本节的校验，
所以 b 不是 a 的替代品。当前判定：不做，理由留档；若将来出现真实的并发
无锁使用场景再评估。

**顺带固化 1.4c**：powercut 工作负载每轮都读页面**当前值**做 `old_value`
（那次踩坑后改的）。加上本节的校验后，这个工作负载退化成写死初始值时会
在 `abort()` 处直接失败，而不是静默损坏——比「固化一个负向用例」更强：
引擎自己会报，不依赖某个测试记得断言。

#### 7.9.9 恢复链遍历的 I/O 合并 `[已实现]`

Undo 的链遍历是**反向随机跳转**（`cur = prev_lsn`），redo 的顺序流式读帮不上
忙。旧实现每走一步就是 `scan(cur, cur+1)`：一次 `open` + 两次 `pread`（记录
头 + 记录体）+ 一次 `close`。一个改了一万行的事务回滚，就是几万次系统调用，
而每次只搬几十字节。

三处改动，判据一字未改。

**① 顺序读缓冲（`RecordReader`，32 KiB 块）**

`read_range_stream` 内部把「头一次 pread + 体一次 pread」换成「每 32 KiB
一次块读」，命中块内时纯 `memcpy`。语义完全等价：读不全仍然返回 false，
调用方照旧走「历史段 = 真实损坏 / 当前段 = 合法 torn tail」分支。记录体超过
块大小时从该记录起点重读，不跨越文件末尾（越界读在模拟层下会读到影子之外的
零字节，把损坏伪装成完好）。

32 KiB 的依据：一条 UPDATE 记录约 60–100 字节 → 一块装 300–500 条；同时它是
「随机单条读」的最坏过读量，在页缓存里可忽略。

**② 链窗口预读（`ChainReader`，256 个 LSN）**

遍历不再逐条 `scan(cur, cur+1)`，而是一次 `read_range_stream` 覆盖
`[cur-255, cur]` 的全部记录，在内存里按 LSN 查表；链 LSN 严格递减，所以窗口
只需向后开。窗口内会含别的事务的记录——这是有意的代价，用一点内存换掉每步
一次的随机 I/O。

内存上界是**一个窗口**的字节数，与链长无关。这一点是刻意的：整段物化（把
`[first_lsn, last_lsn]` 一次全读进来）会让大事务的内存峰值等于其日志长度，
回滚一个批量导入事务就能吃掉几百 MB。

判据不变：`at()` 查不到就是「链断裂」，返回错误。绝不返回空指针让调用方
「跳过」——那会把回滚不完整伪装成成功（与 §7.9.6 同一条纪律）。

**③ 刷脏触发从「条数」改成「脏页数」**

旧实现按「处理了多少条记录」计数，阈值 = 池容量。于是同一个页上改 1024 次
会刷 64 次盘；doublewrite 之后一次刷盘是 3 个 fsync（§12.6 的代价），这部分
正是本节要还回去的账。真正会导致 `buffer pool exhausted` 的条件只有一个：
**脏页占满了全部帧**（`evict_one_locked` 只能驱逐干净页）。所以触发条件改为
`dirty_count() >= capacity()`。

但触发条件里还必须带上 `applied_since_flush != 0`。池里的脏页不一定是我们
弄脏的（recLSN 路径、调用方提前标脏），而这些页的 `page_lsn` **可以高于
WAL 末尾**；对它们发起 `flush_dirty`，内部 `wal.flush(page_lsn)` 会为某个
永不出现的位置等待 durable——不是报错，是**挂起**。旧实现的
`if (since_flush == 0) return true;` 提前返回恰好绕开了它，去掉计数器时不能
把这条语义一起丢。现在两个条件都在 `need_flush(pool, applied_since_flush)`。

**顺带修复的缺陷**：`flush_dirty` 现在对「`page_lsn >= wal.next_lsn()`」的脏页
**显式报错**而不是永久等待。真实路径上不可能出现这种页（`page_lsn` 一律来自
已追加记录，必然 `< next_lsn`），它只可能来自人工构造；但把用法错误伪装成
卡住是最糟的失败形态。

⚠️ **这个判据本身踩过一次竞态**（roadmap 4.3 抓到）：`next_lsn` 原本在**取池锁
之前**读一次，于是出现

```
T1 读 wal_end = 82          ← 上界快照
T2 append 拿到 LSN 85，apply_bytes 把 page_lsn 写成 85
T1 加锁看到 page_lsn 85     → 「越过 WAL 末尾」→ 误报
```

那不是未来的 LSN，而是**过期的上界**。`next_lsn` 单调递增，在**观察到
`page_lsn` 之后**逐页读一次即可（原子 load，开销与一次内存访问同量级）。
四线程满载下这个窗口一秒内就命中，表现为 `abort` 的收尾失败。

**结果**（`redo_test` / `undo_io_coalescing`，1024 条 UPDATE 的单事务）：

| 指标 | 旧路径 | 现在 | 倍数 |
|---|---|---|---|
| 顺序扫描：pread / 交付记录 | 2049 / 1025（2 次/条） | 3 / 1025 | ~683× |
| Undo 链遍历：`read_range_stream` 调用 | 1024（每步一次） | 5（窗口填 5 次） | ~205× |
| Undo 阶段 pread | 2064 | 5 | ~413× |
| 同页 1024 次修改的刷盘次数 | 64（按条数计数） | 1（收尾一次） | 64× |

四条断言里前两条带 A/B 开关（`WAL_READ_UNBUFFERED=1` 精确复现逐记录 pread，
用例反过来断言旧行为）；后两条无开关（旧路径已删除），用**绝对上界**断言：
同页 1024 次修改的刷盘次数 ≤ 2，旧策略必然等于 64。

**边界**：

- 40 个页 > 16 帧时，刷盘次数**不可能**远小于 `N/16`——工作集超过容量时，
  每 16 次修改就必须把 16 页推下去，这是容量决定的，不是策略浪费。此时只
  断言两端：确实在批量刷（≥2）、没有退化成逐条刷盘（≤N/8）。
- `WAL_READ_UNBUFFERED` 在 `SegmentManager` 构造时读取一次，运行期翻转无效。
  一个 `ReadStats` 只能有一种口径，否则「pread / 记录」这个比值混着两种模式，
  测出来没有意义。
- 新增计数只统计 `read_range_stream` 的记录读路径：`open()` 的段扫描与边车
  索引读取是每段一次的常数开销，混进来会冲淡「每条记录几次 I/O」这个关键比值。
- 恢复基准（roadmap 2.1）仍未落地。本节的验收用**计数器**替代基准：`pread`
  次数是可数的，机器无关，比「快了多少」更适合作为回归判据。

#### 7.9.1 恢复与写入必须互斥 `[已实现]`

`recover()` 在 `end = wal.next_lsn()` 处判定「崩溃瞬间仍活跃的事务」，据此沿它们
的链做 Undo。若此刻允许并发写入，会出现一类**静默的数据损坏**：

```
恢复判定事务 T 仍活跃（它在检查点 ATT 里）
  → T 提交，COMMIT 拿到 LSN > end，commit() 返回 **OK**
  → 恢复随后沿 T 的链 Undo、写 CLR —— 把一个已提交成功的事务改回去
```

客户端拿到的是「提交成功」，没有报错、没有告警，数据没了。

这不是「多扫一点日志」的效率问题，而是**已提交数据被撤销**。所以约束必须是
结构性的，而不是「请不要在恢复时写入」这种约定：

| 操作 | 恢复期间 |
|---|---|
| `append()` | 返回错误 |
| `truncate()` | 返回错误 |
| `discard_before()` | 返回错误（它会删掉恢复正在读的段） |

`recover()` 用 RAII 进出恢复模式，中途任何 `return Err(...)` 都不会把引擎永久
卡在恢复模式；测试断言 `recover()` 返回后 `in_recovery() == false`。

##### 一个必要的例外，且必须是线程局部

Undo 自己要写 CLR 与 ABORT —— 守卫若把恢复自己的日志也挡掉，恢复就完不成。
于是需要一个放行作用域，但**放行范围必须是线程局部的**：

- 用普通成员变量或计数器：恢复线程进入作用域写 CLR 时，**所有线程**都被放行，
  而那正是守卫要防的事 —— 守卫形同虚设。
- 用 `thread_local` 标记：只有持 `RecoveryWriterScope` 的那个线程能写。

这条区别只有在一份测试里同时具备「作用域已生效」与「另一个线程尝试写入」时才
能区分出来。我第一版测试把另一个线程放在作用域**外面**发起，于是把标记改成
全局计数器也能通过 —— 断言看着在测这件事，实际没有鉴别力。

##### 测试

`recovery_rejects_concurrent_writes`（C19）不依赖线程时序：用 `begin_recovery()`
显式进入恢复模式，于是「提交被拒」是确定的；再用另一个线程在
`RecoveryWriterScope` **生效期间**尝试 append，验证放行只对恢复者生效。

##### 测试

`recovery_rejects_concurrent_writes`（C19）不依赖线程时序：用 `begin_recovery()`
显式进入恢复模式，于是「提交被拒」是确定的；再用另一个线程在
`RecoveryWriterScope` **生效期间**尝试 append，验证放行只对恢复者生效。

还要钉住 RAII 的价值 —— `recover()` **失败**的路径。这一条第一版是假的：注释写着
「恢复失败时也必须退出恢复模式」，下面的代码却是手工 `begin`/`end` 摆拍，测的其实是
`begin_recovery` 的 CAS，与 `recover` 的 RAII 无关。真正的失败路径要真的让
`recover()` 失败（造一条缺 BEGIN 的链断日志），再断言两件事：`in_recovery()` 为假，
**且真的还能 append**。只断言标志位不够 —— 标志与 `append` 的实际行为可能脱节，
必须真写一次才知道引擎还能用。

这条断言防的具体故障是：任何一条 `return Err(...)` 分支忘了 `end_recovery()`，引擎
就永久停在恢复模式，之后**所有**写入被拒、库再也起不来，而症状（「写不进去」）与
病因（一个恢复标志泄漏）完全对不上号。

变异测试：去掉 append 的守卫 → 失败 7 项；把 `thread_local` 改成普通全局变量
→ 失败 4 项（正是上面那条「放行范围过宽」）。

### 7.10 事务层 `[已实现]`

### 7.10 事务层 `[已实现]`

`include/wal/transaction.h`、`src/transaction.cpp`，测试
`tests/transaction_test.cpp`（13 个用例）。

#### 7.10.1 顺序保证：调用方没有别的路径

`flush_dirty` 早已把 WAL-before-page 强制住，但它管不了**调用方是否先标脏、
后写日志**——那种情况下 `flush_dirty` 会永久等待（它会等一条不存在的日志
记录）。那是挂起风险，不是数据损坏，但同样不可接受。

`Transaction::update()` 消除这个顺序依赖：

```cpp
const Result<Lsn> lsn = wal_.append(UPDATE, txn_id_, last_lsn_, body);
if (!lsn.ok()) return Err(...);          // 日志失败 → 页完全不动
apply_change(pool_, c, lsn.value(), false);
```

所有更新都必须经由 `update()`，内部保证「append 日志 → 应用到页」。
没有第二条路径能改页。

#### 7.10.2 commit 必须已持久化才返回

```cpp
append(COMMIT, ...);
wal_.flush(last_lsn_);   // ← 少这一行，「提交成功」就是谎言
```

调用方拿到「提交成功」就必须能在崩溃后看到这次提交。变异测试确认：去掉
这一行后 3 条断言失败。

#### 7.10.3 析构未提交事务必须回滚

析构一个仍在 running 的事务等于静默放弃。若不回滚，未提交的改动会一直留在
页缓存里，最终被某个**无关的** `flush_dirty` 刷盘——把「放弃」变成「提交」。

析构函数不能返回错误，所以只能尽力而为。这是 API 层面的取舍：正常路径应
显式 commit 或 abort，析构回滚只是兜底。

#### 7.10.4 scan() 只能看到已持久化的记录

`scan()` 读的是段文件，而 `append()` 只是把记录推进 ring buffer。所以遍历
`prev_lsn` 链之前**必须先 flush 到链尾**，否则会得到
`record missing at lsn N`——一条刚写下的记录对自己的遍历不可见。

`Transaction::abort()` 因此在回滚前显式 flush。这同时满足一个更强的要求：
回滚必须基于已持久化的日志，否则「回滚失败」与「崩溃」无法区分。

#### 7.10.5 运行时 abort 与恢复期 Undo 的差异

两者共用 `undo_transaction()`，但有一个**必须显式区分**的参数
`skip_past_clr`：

| | `skip_past_clr` | 理由 |
|---|---|---|
| 恢复期 Undo | `true` | 链上可能有上次崩溃留下的半截回滚，要跳到 `undo_next` 继续做完 |
| 运行时 abort | `false` | 链上的 CLR 都是本次运行内写的；跳转会把更早、已正确回滚过的记录再回滚一遍，**把正确旧值覆盖成更旧的旧值** |

写成两份实现迟早会各自漂移，届时 abort 的语义就会与恢复不一致。

#### 7.10.6 ABORT 的持久化必须显式做

`flush_dirty` 只保证 WAL 刷到 `max page_lsn`，而 `page_lsn` 是各 CLR 的 LSN。
ABORT 追加在所有 CLR 之后，LSN 更大，**不会被 `flush_dirty` 覆盖**。

少这一步的后果：`abort()` 返回「已回滚」但 ABORT 尚未落盘。此时崩溃，恢复期
Analysis 会认为该事务仍然活跃并重做一遍回滚。回滚本身幂等所以不损坏数据，
但「abort 已完成」这个承诺是假的。因此 `abort()` 与 `undo()` 都显式
`flush(abort_lsn)`。

#### 7.10.7 ABORT 的 prev_lsn 必须指向最后一条 CLR

回滚期间追加了若干 CLR，所以该事务的最后一条日志是最后一条 CLR，不是回滚
前的 `last_lsn`。用后者会让 `verify_txn_chains` 把这次正常回滚误判为链断裂。

同理，`analyze()` / `verify_txn_chains()` **必须把 CLR 排除在链校验之外**——
CLR 的 `prev_lsn` 复用为 `undo_next_lsn`，不是「上一条日志的 LSN」。曾因
漏掉这一豁免导致：CLR 被判链断裂 → `chain_broken` 置位 → 紧随的 ABORT 被
跳过 → 事务永远留在 ATT → 恢复时反复回滚。

### 7.10.8 活跃事务表（ATT 的运行期来源）`[已实现]`

`include/wal/txn_registry.h`、`src/txn_registry.cpp`，测试
`tests/transaction_test.cpp`（`registry_lifecycle`）、
`tests/checkpoint_test.cpp`（`checkpoint_records_running_txn`、
`checkpoint_with_committed_txn_not_undone`、
`recover_clears_txn_registry`）。

检查点的 ATT 必须回答一个问题：**崩溃瞬间哪些事务还在进行**。答错的后果
是静默的数据泄漏，而不是「多扫一点日志」：

```
事务 T 的 BEGIN 早于检查点
  → 检查点之后的增量 Analysis 看不到 T
  → 若检查点的 ATT 里也没有 T，恢复认为「没有活跃事务」
  → Redo 之后不 Undo
  → T 的未提交改动留在页上，变成可见数据
```

调用方自己维护一份列表是不够的：漏登记的路径（直接 `wal.append`、异常路径、
漏改的分支）不会有任何编译期或运行期信号，而后果是未提交数据上盘。所以
`Transaction` 自动维护这张表：

| 时机 | 操作 |
|---|---|
| `begin()` 成功 append 后 | `add(txn_id, first_lsn)` |
| 每次 `update()` append 后 | `touch(txn_id, last_lsn)` |
| `commit()` / `abort()` | `remove(txn_id)` |
| 析构（兜底） | `remove(txn_id)` |
| `WalEngine` 析构 | `clear()` |

#### 每引擎一份，而不是进程全局单例

`WalEngine::txn_registry()` 返回本引擎的表。两个理由，都是正确性而非风格：

- **同进程可能开着多个 WAL**（多库 / 多租户）。检查点 A 绝不能把引擎 B 的
  事务写进自己的 ATT —— 否则恢复 A 时会去回滚 B 的日志，而那些 LSN 在 A 里
  根本不存在。
- **全局表会跨实例泄漏**：一个引擎 `close()` 后残留的僵尸事务，会让下一次
  检查点记下一个「永远活跃」的事务。

`wal_engine.h` 只前置声明 `class TxnRegistry;` 并用 `unique_ptr` 持有，以免
`wal_engine.h → txn_registry.h → analysis.h → wal_engine.h` 形成循环包含。

#### `touch()` 的单调性

`touch()` 忽略比当前值更小的 `last_lsn`。日志只追加，`last_lsn` 不该回退；
一次迟到的 `touch` 若把值改小，会把 Undo 的起点往回拉，**漏掉该事务后续的
记录** —— 那正是未提交数据泄漏的另一种形式。

#### Analysis 必须从种子开始（ARIES 的规定）

`analyze_seeded(wal, seed_att, start, end)` 是恢复路径的**必需**接口，不是
便利函数。检查点经常在有事务正在运行时产生，那些事务的 BEGIN 落在扫描区间
之前。若调 `analyze()`（无种子），它们会被判成「BEGIN 不在区间内」→
`broken_chains++` → `recover()` 直接拒绝恢复。于是「在有活跃事务时做检查点」
会变成一件**让下次恢复彻底失败**的操作。

种子同时初始化 `expected_prev[txn] = seed.last_lsn`，所以增量链校验依然成立：
区间内第一条记录的 `prev_lsn` 应当正是检查点时记下的 `last_lsn`。

种子里**已结束**的事务必须剔除（`if (finished()) continue;`）。这个状态真实
可达：`commit()` 先 append COMMIT，再从注册表摘除，检查点若正好插在两步之间，
快照里就是一个「已提交但仍在表里」的事务。`redo.cpp` 的 Undo 也会跳过已结束的
事务（纵深防御），但 ATT 的语义就是「仅活跃」，在 Analysis 里剔除才是正确位置。

#### 变异测试

| 变异 | 结果 |
|---|---|
| `CheckpointManager` 传空 ATT | C13 失败 3 项，其中包含 `page 2 != "origmore"` —— **未提交数据上盘** |
| `recover()` 丢弃种子（调 `analyze`） | C13 与既有恢复用例失败；恢复直接拒绝（链断裂） |
| `analyze_seeded` 不剔除已结束事务 | analysis 用例失败 2 项 |

第一条特别值得注意：空 ATT 不只是「恢复拒绝」，而是让未提交的改动留在页文件
里，**看起来恢复成功了**。这类静默损坏不会产生任何错误信号。

#### 3.0 恢复必须把已回滚的事务从活跃表里清掉

恢复期回滚走的是 `undo()`，它用**裸 `wal.append()`** 写 ABORT 记录，**不经过**
`Transaction::abort()` —— 于是注册表里那些事务仍然是 active。后果不是「多扫一点
日志」：

- 紧接着的检查点会把已 abort 的事务**记成活跃**，下一次恢复又去回滚它。回滚本身
  幂等、不损坏数据，但纯属白做，而且报告里 `txns_aborted` 会莫名非零。
- **保留策略拿 ATT 里未完成事务的 `first_lsn` 当回收下界**（见 8.3），一个幽灵
  事务会**永久钉住 WAL 回收** —— 磁盘一天天涨，而且没有任何报错指认元凶。

正常的崩溃重启换一个进程，注册表自然是空的，所以这个不一致只在**恢复与登记同
进程**时可见 —— 恰恰是管理工具、在线恢复与测试的用法。因此 `recover()` 在 Undo
之后按 `att` 把这批事务逐个 `remove()`。

这条不是从「活跃表」这一层想出来的，而是顺着「恢复之后引擎还能不能用」这个更
朴素的问题查出来的 —— 同进程内跑一遍 `recover()` 再检查注册表与下一个检查点的
ATT，才暴露出幽灵事务。

#### 3.1 每引擎一份这件事必须被端到端验证

「事务表是每引擎一份而不是进程全局单例」这个决定，此前只有各测各的单元测试，
从未端到端验证过 —— 而它错起来是灾难性的：A 的检查点若记下 B 的事务，恢复 A
时会去回滚 B 的日志，而那些 LSN 在 A 里根本不存在。

`two_engines_are_isolated` 同进程开两个引擎（各自的 WAL 目录与页文件），交替
操作，然后检查三件事：两个引擎返回的**不是同一张表**；A 的检查点 ATT 只含 A 的
事务；恢复 A 之后 B 的页数据与后续提交毫发无损。

第一条是刻意的**直接断言**：后面两条是间接的，依赖「恰好有事务在某个检查点窗口
里活跃」这个时序；而地址比较是即时的、无概率的。

变异（把访问器改成返回某个共享实例）会失败 2 项，而且失败的**方向**很说明问题：

```
&wal_a.txn_registry() != &wal_b.txn_registry()   ← 直接命中
B 没有活跃事务，ATT 必须为空（若含 A 的事务即说明表是全局的）  ← 行为后果
```

注意污染是**从 A 流向 B**：A 的事务在 B 做检查点时还活跃着，于是被写进了 B 的
ATT。反过来 A 的 ATT 不会含 B 的事务，因为 B 早已提交、已从表里摘除。

#### 3.1 ATT 的采集点必须晚于 `CHECKPOINT_BEGIN` 的 LSN

这是 ATT 正确性的**时序**前提，也是最容易写错的一处。错误顺序：

```
t0  采集 ATT —— 事务 T 还不在表里
t1  T 的 BEGIN 落日志，LSN = L < K
t2  append CHECKPOINT_BEGIN，LSN = K
```

设 `K` 为 `CHECKPOINT_BEGIN` 的 LSN。恢复的 Analysis 从 `K + 1` 起扫（检查点
已经快照过 ATT/DPT，不必重扫自己），于是 T 的 BEGIN（`L < K`）**永远扫不到**；
检查点的 ATT 里又没有 T。恢复认为「没有活跃事务」→ 不 Undo → **未提交改动留在
页上变成可见数据**。

这个窗口从采集时刻一直延伸到 `CHECKPOINT_BEGIN` 落盘，中间隔着 `collect_dpt()`
与编码，**不是几条指令的窄缝**。

正确顺序（`create_checkpoint`）：

```
1. append CHECKPOINT_BEGIN          ← LSN = K
2. 采集 ATT + DPT                   ← 必须晚于第 1 步
3. append CHECKPOINT_END（携带两张表）
4. flush(CHECKPOINT_END)
5. 刷脏页
```

采集在 `K` 之后则三种情况都安全：

| 事务最后一条记录的 LSN | 恢复为何仍能找到它 |
|---|---|
| `< K` | 采集点更晚，必然已看到它 |
| `[K, 采集点]` | 采集点更晚，必然已看到它 |
| `> 采集点` | 落在 Analysis 的扫描范围内 |

为此 `create_checkpoint` 的 ATT 参数改成了 `AttProvider` **回调**：由
`create_checkpoint` 在 `CHECKPOINT_BEGIN` 落盘之后调用。传一个已经算好的 map
无法保证这一点——调用点必然在函数调用之前。

两个重载：

| 重载 | ATT 来源 | 用途 |
|---|---|---|
| `create_checkpoint(wal, pool)` | `wal.txn_registry().snapshot()` | **生产路径**，采集时机由实现保证 |
| `create_checkpoint(wal, pool, att)` | 调用方给定的 map | 测试 / 手工构造；调用方自负采集时机 |
| `create_checkpoint(wal, pool, provider)` | 回调 | 测试可精确观测采集时刻（C15） |

#### 3.2 `append` 与「更新事务表」必须相对于快照原子

单独一把 mutex 只能保证单次操作原子，无法保证「append 日志」与「更新
`last_lsn`」这一对操作相对于快照是原子的：

```
线程 A: append(UPDATE) 成功      ← 记录已可见，LSN = L
线程 A: （尚未 touch）
线程 B: snapshot() 看到 last_lsn 还是旧值
```

若 `L < K`，恢复的 Analysis 扫不到这条记录，Undo 就从过时的 `last_lsn` 起步
——**漏掉这条改动**，未提交数据留在页上。

`TxnRegistry::append_gate()` 是一个 `std::shared_mutex`：`Transaction` 在
append 与更新事务表之间持有**共享**锁，`snapshot()` 持有**独占**锁。用
`shared_lock` 而非 `unique_lock` 是为了不牺牲并发 append——多个事务仍可同时
append，只有快照需要独占。锁序恒为 `gate_ → mutex_`。

对应测试：`transaction_test.cpp` 的 `registry_lifecycle`、
`checkpoint_test.cpp` 的 C15 / C16。

### 7.10.9 `append_gate` 的临界区边界：锁内不做 I/O `[已实现]`

宽松的规则（「事务全程持共享锁」）实现上最简单，但它把 **fsync 关进了锁内**，
而这把锁的另一端是检查点的**独占**请求。两者相遇时后果不是「慢一点」：

```
4 写线程持续提交（每个 commit 都在锁内等组提交的 fsync）
  → append_gate 几乎 100% 被读方占用
  → 检查点的独占请求拿不到锁（MSVC shared_mutex 不保证写优先）
  → 检查点停摆 → 回收水位停住 → 段只增不减 → 磁盘写满
```

长稳压测实测：单次检查点 `total=13553ms`，其中 **`gate=13550ms`**，其余三阶段
（append BEGIN/END、flush END、flush dirty）合计 3ms。同期段数在 30 秒内从 0
涨到 41（20 MB），而吞吐、句柄、内存三项判据全部正常——**只有「磁盘有界」看得
出来**。这就是「在锁内做 I/O」的代价：它不会让任何单次操作失败，只会在长时间
运行后把系统拖死。

#### 临界区边界（三条，按正确性推导，不是按耗时取舍）

| 路径 | 必须在闸门内 | 可以移到闸门外 |
|---|---|---|
| `update` | append(UPDATE) → touch(ATT) → **apply_bytes** | — |
| `commit` | append(COMMIT) → **finish(ATT, committed)** | `flush(COMMIT)`、`remove` |
| `abort` | 每条 CLR 的 append+apply、append(ABORT) → **finish(ATT, aborted)** | pre-flush、`flush(ABORT)`、`flush_dirty`、`remove` |

三条边界的理由各不相同：

1. **`update` 的 apply 必须在内**：检查点在同一把闸门下采 DPT。若某条记录的
   LSN 已小于 `CHECKPOINT_BEGIN`、而它对应的页还没标脏，DPT 就不含该页；
   redo 起点退到检查点后，这条改动被永久漏掉。
2. **`commit` 只需要覆盖 append+finish**：快照唯一危险的窗口是「COMMIT 已追加、
   ATT 仍写 kActive」（恢复会把已提交事务当 loser 回滚）。`finish()` 与 append
   同处一个临界区，这个窗口不存在。「已 finished 但 COMMIT 尚未 fsync」是安全的
   ——检查点随后要 fsync 自己的 END，WAL 是连续前缀，那条 COMMIT 必然随之落盘。
3. **`abort` 的 finish 必须与 ABORT 的 append 同临界区**：这是长稳压测抓到的
   第二个缺陷（见下）。收尾的 fsync 与刷页都可以出去。

#### 为什么 `finish(aborted)` 可以早于 ABORT 的 fsync

反直觉，但两个方向都安全：

- **检查点落盘了**：一条持久化的检查点若记着「aborted」，它的
  `CHECKPOINT_END` 必然在 ABORT 之后 fsync 成功；WAL 是连续前缀 ⇒ ABORT 必然
  已持久化，恢复跳过 Undo 是对的。
- **检查点没落盘**：恢复会用更早的检查点，那时 CLR 落在扫描区间内，链遍历按
  `CLR.prev_lsn`（= undo_next）正确跳过已回滚的部分。

反过来（先持久化 ABORT、后标 aborted）才危险：中间拍的快照会记成「active +
last_lsn = 最后一条 UPDATE」，而 CLR 的 LSN 都在检查点之前、扫描区间之外，
恢复于是从那条 UPDATE 重新回滚——页上早已是 CLR 写回的旧值，Undo 前置校验
（§7.9.8）当场报 `当前值 != after-image`，**整份恢复失败**。实测命中：
`txn 4294973646`（writer 0 / seq 13，正好是被 abort 的那个），页 6 偏移 64。

同一个不变量还有一条窄缝：`undo_transaction` **中途失败**时已写下的 CLR 也要
反映到 ATT 的 `last_lsn`，否则回滚期间拍的快照同样会记下过时的起点。为此
`undo_transaction` 现在逐条吐出 `last_written`（不再只在成功返回时赋值），
`Transaction::abort` 在失败分支里 `touch` 到那个位置。

#### 残留

`update` 的「池容量耗尽后重试 flush」与 `undo_transaction` 的
`need_flush`（脏页数 ≥ 容量）仍在闸门内做 fsync。它们的触发条件分别是
「事务改过的页数 > 帧数」与「单事务回滚产生的脏页 ≥ 帧数」，与本文件的
小事务负载无关；大事务场景下会重现同一类饥饿，届时需要把「分批刷脏」
移到锁外（翻页边界上重新取闸门），属于已知风险而非未知。

对应测试：`tests/soak_test.cpp`（§10.7）；回归面是 `wal_txn_test` /
`wal_ckpt_test` / `wal_redo_test`。

### 7.11 行锁与死锁避免 `[已实现]`

`include/wal/lock_manager.h`、`src/lock_manager.cpp`，测试
`tests/lock_test.cpp`（7 个用例，含真实多线程并发）。

#### 7.11.1 锁是正确性前提，不是性能优化

没有锁时，两个事务并发更新同一区间不只是丢更新，而是**静默的数据损坏**：

```
T1 读到 P[0..4)="AAAA"，写 before="AAAA" after="BBBB"
T2 读到 P[0..4)="BBBB"，写 before="BBBB" after="CCCC"，commit → 页="CCCC"
T1 abort → Undo 把 "AAAA" 写回 → T2 已提交的 "CCCC" 被销毁
```

关键在后两步：**回滚销毁别人的提交**。它比丢更新严重得多——没有任何错误
信号，事后无从察觉，redo/undo 的幂等性也救不了（Undo 本来就该把页恢复成
该事务开始时的样子）。

所以防线不在 abort 时刻，而在**冲突的更新必须当场被拒**。测试
`test_concurrent_update_rejected_before_clobber` 就锁在这里：T1 保持 running
时，T2 的重叠 `update()` 必须失败。

#### 7.11.2 严格全局定序（而非死锁检测）

采用「按 `(page_id, offset)` 升序获取」：每个事务记住所持有的最大锁位置，
请求更低位置直接拒绝。从根上排除死锁。

**为什么不做等待图 + 死锁检测**：检测到环后必须选牺牲者并撤销其已做的修改，
而本项目的 WAL 只允许追加——无法像数据库那样「撤销到 savepoint 再重试」。
代价与复杂度都远高于定序。

定序的实践代价也低于直觉：页面访问顺序常常本就是有序的，且**排序键相等但
区间不重叠不算冲突**——同一页的不同行仍可并发，这正是最常见的模式。

若未来实测定序成为瓶颈，应引入 wound-wait 等**无需撤销**的方案，而不是
检测 + 撤销。

#### 7.11.3 三项判定的顺序不能随意

`lock()` 里的判定顺序是有意义的：

| 顺序 | 判定 | 为什么必须在这个位置 |
|---|---|---|
| 1 | 重入（已持有覆盖该区间的独占锁 → 幂等成功） | 重入请求天然「排在自己后面」，若先做定序判定会被误报成死锁风险 |
| 2 | 冲突（与其他事务重叠且非双共享） | 冲突可操作（换区间 / 等对方结束），定序只是预防性提示。同时命中时先报真正挡住它的是什么 |
| 3 | 定序（`key.order() <` 本事务最大排序键） | 排除死锁的最后一道防线 |

把重入放在定序之后会让合法的重入被误报——这个顺序错误确实发生过，是
`test_strict_ordering` 抓出来的。

#### 7.11.4 共享→独占升级显式拒绝

支持升级需要判断本事务还持有哪些共享锁，且并发升级的死锁分析会显著复杂化。
**半支持的升级比不支持更危险**——它会让调用方以为升级成功。故显式报错。

#### 7.11.5 取锁必须在写日志之前

```cpp
if (locks_ != nullptr) {
    const Status ls = locks_->lock(txn_id_, lk, LockMode::kExclusive, last_lsn_);
    if (!ls.ok()) return Status::Err("update: " + ls.error());
}
// 之后才 append 日志、再改页
```

若日志已写而取锁失败，这次事务就带着一条「以为自己改过某页」的日志，
但页其实没变。Undo 会拿这条日志的 before-image 去覆盖别人的数据——**一次
失败的 update 变成了数据损坏**。取锁失败时必须完全不做任何更新。

#### 7.11.6 锁持有到事务结束（严格 2PL）

`commit()` / `abort()` 末尾才 `unlock_all()`。顺序不能反：
- **abort 之前释放**：CLR 还没写完，区间就交还给别的事务，它会读到或覆盖
  正在被回滚的中间状态。
- **commit 之前释放**：更糟——commit 的 fsync 可能失败，此时事务状态是
  「日志里有 COMMIT 但未持久化」，不确定。不释放锁比错误释放安全。

`Transaction` 不传 `LockManager` 时完全不加锁（向后兼容单线程用法），
但文档与构造签名都标明：**并发场景必须传入**。

#### 7.11.7 已知限制

- 锁只在进程内（`LockManager` 无跨进程语义）。多进程共享同一 WAL 目录时，
  目录独占锁（见 7.1）会阻止第二个进程启动，所以本项目的模型本身就是
  单进程。
- 无共享锁的实际使用场景支撑：所有更新都是独占。
- `Transaction::update` 内的多次调用必须按 `(page, offset)` 升序，否则被拒。
- 错误信息里区分了 `out-of-order` 与 `conflict`，便于定位。

## 八、检查点与 WAL 截断 `[部分实现：8.1 检查点已实现，归档工具见 9.2 未实现]`

### 8.1 检查点 `[已实现]`

底层 `create_checkpoint(wal, pool)` 的落盘顺序如下（**不是**下面早期草稿里的
「BEGIN → 后台刷页 → END」）：先 `append(CHECKPOINT_BEGIN)` → 采集 ATT + DPT →
`append(CHECKPOINT_END)`（携带两张表）→ `flush(END)` → 最后才刷脏页。
END 必须先持久化再刷页，否则 redo 起点算错（见 §8.1.1 的顺序推导）。

```cpp
Lsn create_checkpoint(WalEngine& wal, BufferPool& pool) {
    Lsn begin = wal.append(CHECKPOINT_BEGIN, ...);   // 1
    auto att  = registry.snapshot_locked();           // 2 采集须晚于 BEGIN
    auto dpt  = collect_dpt(pool);                    //   刷脏页之前
    Lsn end   = wal.append(CHECKPOINT_END, att, dpt); // 3
    wal.flush(end);                                   // 4 END 必须先持久化
    pool.flush_dirty(wal);                            // 5 最后才刷脏页
    return begin;
}
```

#### 8.1.5 异步 / 周期性检查点（CheckpointManager）`[已实现]`

`include/wal/checkpoint.h` 的 `CheckpointManager` 在底层同步 `create_checkpoint`
之上提供异步执行（`src/checkpoint.cpp:305-441`）：

- `request_checkpoint()`：非阻塞触发一次；若已有在进行 / 待办的请求，直接返回
  错误而不排队（让调用方看得见「检查点太频繁」这类配置错误）。worker 按需起线程，
  不要求先调 `start_periodic()`。
- `start_periodic(interval_ms)` / `stop()`：周期执行与停机握手；停机无条件 join，
  避免 joinable 线程析构触发 `std::terminate`。
- `wait_for_idle(timeout_ms)`：等待当前 / 待办检查点结束。
- `checkpoints_completed()` / `checkpoints_failed()` / `last_error()`：可观测性；
  worker 内吞掉所有异常（含非 std 异常），后台线程绝不让异常逃逸杀掉进程。

**验证**：`tests/checkpoint_test.cpp::test_async_checkpoint_non_blocking` 断言
「请求不阻塞同步刷页 + 周期模式多次完成 + stop 后不再新增」；本机构建
（Debug + `ENABLE_FAULT_INJECTOR=ON`）全量 `ckpt` 22/22 通过。早期记录的
「异步化在 `FlushCoordinator::stop_and_join()` 稳定崩溃、尚未查清根因」已随
`CheckpointManager` 的按需起线程 / 无条件 join 修正关闭。

> 历史：本小节原为悬空引用（§2.2、§11 表格引用 8.1.5 但章节不存在），
> 2026-11-21 依据源码与实跑测试补建。

### 8.2 保留策略与四维截断 `[已实现]`

`include/wal/retention.h`、`src/retention.cpp`，测试
`tests/retention_test.cpp`（10 个用例）。

`truncate()` 是**被动**的：只能删尾部（回退到某个点）。保留策略要删的是
**最老的段**，需要另一个方向的操作（见 8.3）。在它出现之前，WAL 目录只能
单调增长。

#### 8.2.1 四个维度

「可以删到哪」由四者共同决定，取**最小值**：

| 维度 | 来源 | 删多了的后果 |
|---|---|---|
| 检查点 redo 起点 | 检查点 DPT + `CHECKPOINT_BEGIN`（8.1.2） | 重启后无从重放 |
| 活跃事务 `first_lsn` | 检查点快照的 ATT | Undo 的 `prev_lsn` 链断裂 |
| **复制水位** | `RetentionRegistry` 登记 | 从库永久缺日志 |
| **备份水位** | `RetentionRegistry` 登记 | 备份基线不完整 |

维度 1、2 在 `compute_truncate_lsn` 里。维度 3 现在有**真实的消费者**
（`WalShipper`，见 8.4）；维度 4（备份 / 归档）仍只有水位登记接口、没有真实
工具，因此备份侧**依旧无法自动知道它需要什么**——这正是 `RetentionRegistry`
存在的理由：它把「外部消费者需要什么」显式化，哪怕那个消费者暂时不存在。

#### 8.2.2 最重要的一条：未知 ≠ 无需求

消费者未注册时，它的真实水位是**未知**，不是 0。若把「未知」当成 0，截断水位
就只由维度 1、2 决定 —— 于是日志会在「复制刚接上、还没确认任何 LSN」的窗口里
被删掉，从库永久缺日志，且**没有任何报错**。

所以默认行为是：**没有注册任何外部消费者时，什么都不回收**
（返回 `kNullLsn`）。想回收必须显式声明其一：

- `set_allow_unregistered_reclaim(true)` —— 确认本部署无复制/备份
- `register_consumer()` —— 有消费者，由它报水位

**「已注册但还没报过水位」同样算未知**，也返回 `kNullLsn`。这正是最容易出事的
窗口。

#### 8.2.3 水位只应单调不减

`advance()` 拒绝倒退。倒退几乎总是消费者侧出了问题；静默接受会让截断水位跟着
回退，从而删掉消费者**仍然需要**的日志。

`register_consumer()` **不继承旧水位**：重新注册的消费者尚未确认任何 LSN。
继承会让一个刚重启的复制端看起来「已经追上了」，从而允许提前删日志。

#### 8.2.4 不能删掉检查点自己

检查点记录就在 WAL 里。删掉它所在的段，`recover()` 会直接失败（"no checkpoint
found"，见 8.1.2）。所以 `CHECKPOINT_BEGIN` 的 LSN 是**独立于 redo 起点**的
硬下界——直觉上「redo 起点之前的都能删」会漏掉这条。

两个函数刻意分开，就是为了让这条规则可测：

- `compute_reclaim_lsn()` —— 不保护检查点记录
- `reclaim_protect_lsn()` —— 额外把 `CHECKPOINT_BEGIN` 也算作下界

#### 8.2.5 保留窗口必须在删除**之前**收紧

`ReclaimOptions` 有 `min_segments`（默认 2）与 `min_bytes`（默认 64MB）。

窗口必须先算出「最多能删几段」，再据此收紧水位，然后才调用
`discard_before`。**事后再检查窗口毫无意义——段已经删了。**

（本项目第一版正是先 `truncate` 再算窗口，`droppable` 算出来却被丢弃，成了死代码。）

#### 8.2.6 已知限制

- 回收**没有与写入并发协调**：`reclaim_segments` 必须在没有并发写入时调用，
  否则水位可能在 `find_last_checkpoint` 与 `discard_before` 之间变化。
  实际部署应由外部串行化（例如只在维护窗口调用）。
- `dry_run` 只报告计划，不删文件。
- 维度 3、4 依赖外部消费者**如实**报水位。库无法验证消费者是否真的追上；
  一个谎报水位的消费者会让日志被提前删掉。
### 8.3 `discard_before` —— 丢弃头部整段 `[已实现]`

`SegmentManager::discard_before(lsn)` / `WalEngine::discard_before(lsn)`。

保留策略要删的是**最老的段**，而 `truncate()` 删的是**尾部**——两者方向相反，
没有 `discard_before` 就无法回收，WAL 目录只能单调增长。

#### 8.3.1 段粒度是刻意的

`discard_before(X)` 删掉所有 `last_lsn < X` 的整段。**保留下来那段的首条记录
可能 `< X`** ——这是保守方向，安全。

段粒度避免了「重写段内记录」：那需要把整个段搬移到新文件，而保留策略本来就
是按段回收的，多留一个段只是让恢复多扫一点。真实数据库的 WAL 回收同样是段粒度。

#### 8.3.2 三条硬约束

1. **绝不删当前段**。它是唯一的写入目标，且 Windows 上被占用的文件删不掉。
2. **删不掉的段必须报错**。静默跳过会让「目录里少了文件但清单还记着」，
   下次 `open()` 就会因「清单说有、文件没有」而拒绝启动——保留策略跑一次
   把库搞坏。
3. **边车索引与段文件同生共死**。删段时一并删 `<seg>.idx` 并清内存缓存，
   否则下次读会 seek 到已删除的偏移（见 7.4.3）。

删完后必须重建段目录与清单，并把写位置重新定位到新的当前段。

#### 8.3.3 回收后段号不再从 0 开始

丢掉头部段之后，最老段的段号 > 0（但仍保持**相对连续**）。`open()` 的段号
连续性校验是相对的（`dir[i].seg_no == dir[i-1].seg_no + 1`），因此不受影响；
重启后段目录起点、末尾 LSN 都保持不变，且能继续追加。

回归测试 `test_reopen_after_reclaim`：若 `open()` 错误地要求段号从 0 开始，
这条会失败——而那正是「保留策略跑一次就再也打不开 WAL」的形状。
## 九、复制与归档 `[未实现]`

### 8.4 复制消费者（shipper）`[已实现]`

`include/wal/wal_shipper.h`、`src/wal_shipper.cpp`，测试
`tests/shipper_test.cpp`（4 个用例）。

8.3 的四个回收维度里，「复制水位 / 备份水位」此前只有**登记接口**，没有真正的
消费者 —— 于是这两个维度永远是「未知」，WAL 只能无限增长。shipper 就是那个
消费者：它从 WAL 尾部读记录、交给下游、并据此推进水位。

三条语义都是正确性，不是功能：

| 语义 | 违反后果 |
|---|---|
| **上界是 `durable_lsn()`，不是 `next_lsn()`** | 未落盘的记录被发出去并确认；本地随后崩溃 → 从库已确认的数据消失，且无任何报错 |
| **水位只在下游确认后推进，且永远连续** | 跳过任何一条 → 从库出现**永久空洞**，而空洞在从库上与正常数据无法区分 |
| **先注册后推进** | 「未注册却已确认」的窗口 → 保留策略可能删掉尚未发出的日志 |

#### 8.4.1 为什么是同步 `pump()` 而不是后台线程

后台线程的生命周期、停机握手、异常传播都要额外一套机制，而这个组件的正确性
完全取决于「什么时候推进水位」这一个时序。同步 `pump()` 让它可被确定性测试；
想要后台跑，调用方自己套一层循环即可。

#### 8.4.2 部分成功也是「卡住」

`sink` 送出前 N 条、拒绝第 N+1 条时，水位停在 N，而 N+1 之后的数据**一条都没发
出去** —— 这同样是卡住状态。所以 `last_error_` 只在「真的全部送出」时才清除。

这条是写实现时漏掉的：`pump()` 原本在推进水位后无条件清错误，于是
`pump_until()` 会以为一切正常而继续，**卡住的事实被抹掉**。测试
`sink_failure_holds_watermark` 立刻抓到了它。

#### 8.4.3 与保留策略的联动才是重点

只测 shipper 自己的水位，测不出「它有没有真的解开保留策略」。`S4` 用**同一个
注册表**在推进前后对比回收结论：

| 时刻 | 期望 |
|---|---|
| shipper 已注册、尚未发过任何东西 | 拒绝回收（`blocked`，因为水位「未知」而非 0） |
| 追平到 durable | 能回收若干头部段 |
| `stop()` 之后 | **又必须拒绝回收** —— 该维度回到「未知」，我们不再保证那些日志被下游保有 |

最后一条容易被当成 bug：`stop()` 之后回收能力**下降**是正确行为。

#### 8.4.4 检查点必须放在数据中间

回收只能删「检查点所在段之前」的段。若测试把检查点建在开头，前面什么都没有，
回收必然删不掉任何段 —— 那样测到的是「本来就没东西可删」，不是「水位解开阻塞」。
`S4` 因此先写 400 条、建检查点、再写 400 条。这个错误在实现 S4 时真的发生过：
第一版删了 0 段，我一度以为是水位没生效。

#### 变异测试

| 变异 | 结果 |
|---|---|
| 上界用 `next_lsn()` 而非 `durable_lsn()` | 失败 6 项（含「未 flush 的记录被发给下游」） |
| 部分失败也清 `last_error_` | 失败 2 项 |
| 出错时仍推进水位（跳过失败那条） | 失败 8 项（含「送达顺序必须与日志顺序完全一致」） |

### 9.1 WAL Shipper（设计要点）

后台线程按 `ship_interval` 批量发送，记录每个副本的 `last_confirmed_lsn`
与连续失败次数。副本不健康时跳过并调度重试。

### 9.2 归档（设计要点，**未实现**）

压缩（zstd）→ 加密（AES-256-GCM）→ 写入 `archive/` → 更新索引。

**不可在截断路径上同步执行**：64MB 段 zstd 约 300MB/s，会直接击穿
fsync p99 告警阈值。必须 offload 到独立线程 + 有界队列。

> **落地状态（2026-12-09）**：按段冷存 + 水位接入已落地（M2，见 9.4），
> **压缩与加密仍未实现**。一个前提性约束当时没写：本仓库至今**零第三方依赖**
>（CMake 只链 `Threads`），zstd 与 AES 都要引入依赖，而 AES-GCM 还需要密钥
> 管理与 nonce 唯一性保证——自实现的风险远大于「先不加密」。索引里已预留
> `codec` 与 `raw_bytes` 字段、并要求未知 codec 显式拒绝，所以将来加压缩不必
> 改格式版本；但不要把本节读成「已承诺的压缩/加密能力」。

### 9.3 备份（离线）`[已实现：M1]`

`include/wal/backup.h`、`src/backup.cpp`、`tools/wal_admin.cpp`，测试
`tests/backup_test.cpp`（注册为 ctest `backup`）。

9.2 与 `retention.h` 的维度 4 一直缺一个**真实的消费者**：备份侧只有水位
登记接口。本节补的是它的最小形态——一个能拷出**可独立恢复**备份集的工具层。

#### 9.3.1 只做离线，判据落到字节

判据是「备份集能恢复出一个字节一致的库」，不是「备份期间还能写」。页文件是
**原位覆盖写**（`buffer_pool.h` 的 doublewrite 协议），在线拷页要处理「拷到
撕裂页」与「staging 与页槽不同批次」两个时序问题，那需要引擎侧的静止窗口，
属于 M3。离线的前提由 `DirLock` 结构性保证：源 WAL 目录被本工具持锁期间，
任何 `WalEngine` 都打不开它。

#### 9.3.2 备份集里放什么

```text
<set>/BACKUP.meta            头部 + 逐段条目（各自带 CRC）
<set>/wal/<16 位段号>.wal     只含 valid_bytes 字节（torn 尾已裁掉）
<set>/pages.dat              页文件原样拷贝（含 doublewrite staging 区）
```

**不放** `wal_manifest.bin` 与 `<seg>.idx`：两者都是缓存不是真相（7.1.1、
7.4）。缺了它们 `open()` 回退全量扫描——正确，只是慢；拷进去反而会让**旧**
清单与备份集的段集合不一致，触发「清单说有、文件没有」的拒绝启动。也不放
`.wal.lock`（运行时状态）。

#### 9.3.3 三条硬约束

| 约束 | 出处 | 违反后果 |
|---|---|---|
| 备份集必须能找到检查点 | `recover()` 无检查点即失败（8.1.2） | 备份集「看着完整但打不开」 |
| 页文件必需（默认） | 无页文件时每页读成零页 | 恢复「成功」但数据全空 |
| 拷贝长度 = `valid_bytes`，不是文件大小 | `segment_manager.cpp` 的 torn 尾截断点 | 把崩溃残留当数据拷走 |

前两条用 `allow_no_checkpoint` / `allow_without_pages` 显式放弃可恢复性；
`BackupMeta::restorable()` 把「这个备份集能不能独立恢复」写成结构性判断，
`backup_restore` 拒绝不可恢复的集合，而不是靠调用方自觉。

#### 9.3.4 两个 CRC 各管一段

`BackupSegEntry` 有 `crc32c`（段字节流）与 `entry_crc32c`（条目自身）两个
字段。合并成一个会立刻出事：写 meta 时要用 CRC 保护条目，就会把段内容 CRC
覆盖掉——文件完好，verify 却报「段 CRC 不匹配」。第一版正是这么写的，被
`tests/backup_test.cpp` 的首个运行打出来。

#### 9.3.5 判据

主判据是**影子模型逐字节一致**，且必须满足 `redo.applied > 0`：

- 若页文件已是最新状态，redo 一条都不用放，测试就退化成「只验证拷页」，
  而备份最核心的风险恰恰是「WAL 段少了一截而没人发现」；
- 所以工作负载故意让页文件落后于 WAL（中途检查点后继续写、不刷页），恢复
  必须靠备份集里的段把后续更新重放出来。实测 `redo_applied=48`。

负向判据六条：中间段缺失、记录字节翻转、页槽字节翻转、meta 篡改、源被引擎
占用（`DirLock`）、非空目标目录。每条都断言**具体错误原因**，不只断言失败。

#### 9.3.6 已知边界

- **`DirLock` 只锁 WAL 目录**。常见布局是 `<root>/wal` + `<root>/pages.dat`
  （soak 就是），此时页文件不在锁的覆盖范围内。`BackupReport.warnings` 会
  显式报出来，但「源已停止写」仍由调用方保证——这里没有静默的余地。
- **没有增量备份**。PITR 与在线备份已分别在 9.5 / 9.6 落地，但**备份本身仍不
  推进 `kBackup` 水位**——推进它的是归档（9.4.4）。备份与归档是两种东西，各自
  的水位语义不能合并（`retention.h` 的枚举键控只允许一个 `kBackup` 消费者，
  两者同时存在时必须由一个协调器合成 min）。

### 9.4 按段归档（M2）`[已实现：M2]`

`include/wal/archive.h`、`src/archive.cpp`、`tools/wal_admin.cpp`，测试
`tests/archive_test.cpp`（注册为 ctest `archive`）。

#### 9.4.1 归档不是备份的子集

备份是一个**可独立恢复**的快照（WAL 段 + 页文件）；归档是**WAL 段本身的
冷存副本**（不含页，不保证可独立恢复）。把归档做成备份的子集是常见错误：
备份是可丢弃的派生品（丢了再备一次），归档是唯一的原始字节流（删了就没有
了）。两者的保留策略、校验强度、写入顺序都不同，所以是两个模块。

#### 9.4.2 布局

```
<arch>/index.bin                     append-only：24B 头 + 52B 条目
<arch>/wal/<16 位十进制段号>.wal       源段逐字节副本（裁到 valid_bytes）
```

`wal/` 子目录本身就是一个合法 WAL 目录（缺 manifest / 索引，`open()` 回退
全量扫描重建）。这不是巧合：它让「把归档段装回一个目录再 `recover`」成为可
执行的验证手段，而不只是一句说法。

条目里两个 CRC 各管一段（与备份踩过同一条坑）：`crc32c` 覆盖段文件全部字节，
`entry_crc32c` 覆盖条目自身。`bytes`（落盘长度）与 `raw_bytes`（逻辑长度）
分开、`codec` 未知值必须显式拒绝——否则将来加压缩时，旧工具会把压缩流当明文
段去扫，扫出「record magic mismatch」这种误导性错误。

#### 9.4.3 写入序即正确性

```
copy → fsync(file) → rename → fsync(dir) → index append → fsync(index) → advance
```

只有这个顺序能让崩溃的两种结局不对称：文件在前、索引在后，崩溃最多留下
「文件有、索引没有」的**孤儿**——水位没有前进，该段仍受回收保护，下次运行
按内容 CRC 比对后 adopt（不重写）。反过来是「索引有、文件没有」且水位已前进
= 归档永久缺段且无人知晓，正是本项目红线里的静默数据损坏。

`archive_verify` 对前者计 `orphan_files` 并告警（非致命），对后者直接失败。

#### 9.4.4 水位：`kBackup` 的第一个真实消费者

归档完成后把 `kBackup` 推进到**第一个未归档段的第一条 LSN**——语义上这正是
「我还需要的最低 LSN」。三条必须知道的性质：

1. `advance()` 拒绝倒退（`retention.cpp:45-53`）。索引被删/被截断而水位仍在
   前面时不静默钳制，而是显式失败：钳制前进会直接删掉从未归档的段。
2. 已注册但未报过水位 = **未知** = 回收一律 blocked（`retention.cpp:147-151`）。
   所以每次 `archive_run` 结束都 `advance()` 一次，哪怕这次没归档任何段——
   否则「归档进程活着但一直没动静」会把回收永久卡死。
3. 水位只在**归档完成后**推进；归档未完成时回收必须被挡住，否则归档永远追
   不上回收。

#### 9.4.5 两条被测试打出来的东西

**① 索引尾部残片不能在它后面直接 append。** 第一版遇到 `tail_repaired` 只记
一条 warning 就继续追加，新条目与半条残片拼成一条「长度刚好、CRC 不对、且
不是最后一条」的记录，整个索引从此打不开。撤回修复后跑同一用例的证据：

```
archive index entry 2 CRC mismatch (seg 12370169555311111083)
```

修法：追加前把索引截到 `24 + n×52` 边界。截断只删尾部，幂等可重入；崩在
截断与追加之间只会留下干净的索引（孤儿文件由 adopt 收尾）。

**② 水位推进了，回收仍可能被维度 1 挡住。** 归档测试第一版在「从不刷页」的
负载上期待回收能删段，结果拿到 `blocked`。原因不是水位，而是检查点里 DPT 的
recLSN 还停在 LSN 1（页从未刷过），redo 起点无法前进——**这是正确行为**。
判据因此改成「先刷页、再建检查点，让水位成为唯一约束维度」，否则测到的是
维度 1 而不是维度 4。这条也说明了归档能解决什么、不能解决什么：它只解开水位，
不能替代「页要刷过」这个前提。

#### 9.4.6 判据

| 判据 | 手段 |
|---|---|
| 归档段真的能用 | 只用 `<arch>/wal/*` + 源 `pages.dat` 拼目录 → `open` + `recover` → 与「归档边界处最后一个完整提交」的影子逐字节比对，且 `redo.applied=39 > 0` |
| 归档范围 | `watermark == 当前写段 first_lsn`；当前段永不归档；`last_archived_lsn < watermark` |
| 回收受水位约束 | 每个被删段都在索引里；保留段 `first_lsn >= 水位` |
| 幂等 | 重跑：`archived=0 adopted=0`，水位不变 |
| 崩溃 | `archive_after_rename` 故障点 → 索引为空 + 恰好 1 个孤儿文件 → verify 只告警 → 重跑 `adopted=1` |
| 不静默接受 | 缺文件 / 内容翻转 / 条目翻转 / 未知 codec 四类负向全部拒绝 |
| 索引残片 | 尾部 13 字节垃圾 → `tail_repaired`、verify 只告警、下次归档截掉续写后段号仍连续 |

「归档边界处最后一个完整提交」这个比对目标是刻意的：最后一个段在任何时刻都
在被追加，归档永远拿不到它。用最终影子比会要求「归档了没有归档的段」，那是
作弊；用边界影子比才能同时验证归档覆盖范围、以及跨边界事务在恢复时被正确
undo。

#### 9.4.7 已知边界

- **不压缩、不加密**（见 9.2）。
- **不保证独立可恢复**：归档可能从任意点开始、未必含检查点；恢复单元是
  「归档 + 最近一次备份」。
- **CLI 归档是离线的**：`wal_admin archive` 要通过引擎打开 WAL 目录（因此要求
  写者已退出），且水位只存在于进程内的 `RetentionRegistry`，命令退出即消失。
  在线持续归档必须在持有同一 registry 的进程里调用 `archive_run()`。
- **一个归档目录只允许一个归档者**（`DirLock`，锁文件是归档目录下的
  `.wal.lock`，属运行时状态不是数据）。
- **归档不删源段**：回收仍由 `reclaim_segments` 按水位决定。把「归档」与
  「回收」合成一个调用会让「归档成功但回收失败」无法表达。

### 9.5 恢复到指定 LSN（M4）`[已实现：M4]`

`backup_restore_to_lsn()`、`wal_admin restore --to-lsn N`，测试
`tests/pitr_test.cpp`（ctest `pitr`）。

#### 9.5.1 语义

`to_lsn` 是**开区间上界**（与 `WalEngine::truncate` 一致）：保留
`lsn < to_lsn` 的记录，删掉 `lsn >= to_lsn` 的。结果等于「到 `to_lsn` 为止
已提交的事务全部生效，`to_lsn` 处仍未提交的事务被回滚」。

实现是 `verify → restore → open → truncate(to_lsn) → close`，**零引擎改动**：
截断点落在历史段时，`SegmentManager::truncate` 会把该段变成当前段并裁尾
（`segment_manager.cpp:500-540`），这条路径已被检查点与回收用例覆盖过。
再写一份截断逻辑只会多一处漂移点。

#### 9.5.2 一条不可验证的前提，决定了整个边界规则

PITR = 页（基线）+ 重放到 `to_lsn`。**页必须不晚于 `to_lsn`**，否则重放
只能往前加、不能倒退：页上已有的、`to_lsn` 之后的改动会留下来，结果「比要求
更新」而且看不出来。

这条前提在磁盘上**无法验证**：页格式刻意不持久化 `page_lsn`
（`buffer_pool.h:86-90`，`PageTrailer.reserved` 恒 0），撕裂能靠尾块 CRC
发现，「这一页属于哪一刻」却没有留下任何证据。

所以不猜，只用一条可推导的规则把风险关死：

> `create_checkpoint()` 的最后一步是 `pool.flush_dirty(wal)`
> （`checkpoint.cpp:264-268`）——**检查点返回时页文件正好停在
> `checkpoint_lsn` 那个状态**，而备份集记录了这个 LSN。

于是 `to_lsn > meta.checkpoint_lsn` 时页基线严格早于目标，重放
`(checkpoint_lsn, to_lsn)` 必然得到 `to_lsn` 的状态；`to_lsn <=
checkpoint_lsn` 一律拒绝。代价是 **PITR 只能落到最后一个检查点之后**，
更早的时间点需要更老的备份集——这是有意的取舍，不是缺口。

#### 9.5.3 另外三条必须拒绝的输入

| 输入 | 为什么拒绝 |
|---|---|
| `to_lsn == 0` | 0 是 `kNullLsn`，不是时间点；截断到它会删掉整份 WAL（含检查点） |
| `to_lsn > end_lsn + 1` | 会「成功」但静默返回比要求更旧的状态（备份集到不了那里） |
| 在线备份集 + `to_lsn <= end_lsn` | 在线备份的页是在 WAL 末尾拷的，页状态早到哪一刻不可知（见 9.6） |

还有一条**内部不变量**兜底：截断后若仍存在 `lsn >= to_lsn` 的记录，直接
报错而不是返回成功。probe 时（临时把截断改成空操作）这条先于页码比对触发：

```
internal: WAL still contains a record at 146 >= target 101 after truncate
```

#### 9.5.4 判据

| 判据 | 手段 |
|---|---|
| 目标落在事务边界 | `to_lsn = 第 3 轮最后一个 COMMIT + 1` → `applied_until` **精确等于**那条 COMMIT；恢复后与「第 3 轮结束」的影子逐字节一致；`redo.applied=32 > 0` |
| 目标落在事务中间 | `to_lsn = UPDATE 记录 + 1`（COMMIT 被丢掉）→ `applied_until` 精确等于那条 UPDATE；恢复期 Undo 把该 loser 回滚，页仍是第 3 轮的值；`redo.applied=33` |
| 整份还原 | `to_lsn = end + 1` → 未截断，`segments_dropped=0`，并且**必须有 warning**（否则用户以为做了一次 PITR） |
| 不静默接受 | `to_lsn ∈ {0, checkpoint, checkpoint-1, end+5}` 四类全部拒绝 |
| 目标目录 | 非空且无 overwrite 拒绝；有则重做 |

「目标落在事务中间」这条最关键：它同时证明截断点精确、以及截断后的 WAL 仍然
自洽到可以 analyze + undo。只测「截在提交之后」这两件事都测不到。

### 9.6 在线备份（M3）`[已实现：M3]`

`backup_create_online()`，测试 `tests/online_backup_test.cpp`（ctest
`online_backup`）。**没有 CLI 入口**：它需要已打开的引擎句柄，外部进程给不出。

#### 9.6.1 与离线备份的差别只有两处，但都影响正确性

- 源目录取 `wal.dir()`，**不取 DirLock**（引擎自己持着它）；
- 页文件必须保证**拷贝期间不被改写**，否则拷到的是撕裂页。

做法：`pool.flush_dirty(wal)` → 取 `append_gate` **独占** → 记录
`end_lsn = wal.next_lsn()` → `flush(end-1)` → 拷段与页 → 放闸门。
持闸门期间新事务的 `update/commit` 阻塞，已 append 未 apply 的在途事务先跑完，
于是没有页会在拷贝中途被改写。

`flush_dirty` 与 `flush(end-1)` **不是正确性前提**：页比 WAL 旧由 redo 补齐
（盲重放 + 等长更新幂等）。它们的作用是把差额压小，并保证段文件里确实有
`<= end_lsn` 的字节（组提交可能还把它们留在 stripe 里，直接 `pread` 会读到
「文件比 `next_lsn` 短」，扫描器会当成 torn 尾，备份就悄悄少一截）。

#### 9.6.2 代价与边界

- **写请求在拷贝期间被阻塞**，时长 ≈ 页文件 + 已封闭段的拷贝时间。这不是
  InnoDB 那种「拷贝期间仍可写」的实现，`BackupReport.warnings` 会明说。
- 不能在**已持有写闸门**的上下文里调用（事务体内、检查点内），否则自己等自己。
- 调用方不得在另一线程同时调 `pool.flush_dirty()`——那会绕过闸门写页。真发生
  只会产出 CRC 不符的页，`verify` 显式失败，不会静默。
- **只能整份恢复，不能 PITR**：见 9.5.3。

#### 9.6.3 判据

写线程持续提交（每事务改一页，记录 COMMIT 的 LSN），主线程在它跑着的时候
备份；恢复后与 **`end_lsn` 时刻的影子**（含端点）逐字节比对，并断言写入在
备份之后**确实继续**（`commits after=7`）。

| 判据 | 结果 |
|---|---|
| 主判据：恢复后等于 `end_lsn` 时刻的影子，`redo.applied=10 > 0`、`used_checkpoint=1` | 通过 |
| 快照点精确 | 临时把影子改成不含端点 → 立刻失败（`page 2 differs`），证明判据卡在 `commit == end_lsn` 这条边界上 |
| 跨段 | 段容量 768 → 4 段（当前段在写 + 已封闭段在拷）仍一致 |
| 在线判定 | `meta.online=1`；对同一备份集做 PITR 被拒绝 |
| 负向 | 引擎未打开、目标目录非空 → 拒绝 |

### 9.7 增量备份（M5）`[已实现：M5]`

`backup_create_incremental()` / `backup_restore_incremental()`，
`wal_admin incremental` / `restore-incremental`，测试
`tests/incremental_backup_test.cpp`（ctest `incremental_backup`）。

#### 9.7.1 增量的支点是 M4 那条论断，不是「省空间」

M4 已经把「用重放替代拷贝」做成了：只要页不晚于目标，`redo` 就能补齐差额。
增量备份是同一论断的另一个用法——恢复时的页由**基线**提供，增量只补
`(base_end_lsn, new_end_lsn]` 的 WAL。所以增量集里没有 `pages.dat`。

这不是体积优化，它换掉的是唯一无法验证的东西：如果增量也拷页，链上就有两份
「页状态早到哪一刻不可知」的副本（页格式不持久化 `page_lsn`，见 9.5.2），而
两份页的先后关系**从磁盘上判不出来**。不拷页就没有这个问题：整条链只有一份
页，且它来自一个已经被 `verify` 过的全量备份集。

实测：源 305KB 页 + 5 段时，增量是 3 段 / 88 记录 / 5944 字节。

#### 9.7.2 首段必须整段重拷（这条是 probe 逼出来的）

基线时刻末段被裁到当时的 `valid_bytes`；之后同一段又被写入。若增量只拷
「段号 > `base_last_seg_no`」的段，`base_end_lsn` 之后、该段末尾之前的记录
就永久丢失。所以范围是 **`[base_last_seg_no, ...]`，含首段、整段重拷**，
恢复时覆盖基线里的同名段（`copy_prefix` 删除重建，不留旧尾巴）。

**丢失的后果比「少几条记录」严重得多**。把实现临时改成从 `first_idx + 1`
起扫，并同时撤掉 `verify` 与恢复端的两道首段守卫，取证：

```
restore: base_segs=3 inc_segs=2 overwritten=0
recovered: redo applied=0
```

`redo.applied=0` 说明恢复退化成「页已是最新」——因为裁剪版末段的
`last_lsn` 与下一段的 `first_lsn` 之间出现 LSN 断层，引擎重建清单时在断层处
截断了 WAL，**后续段整体静默不可见**。也就是说，这个缺陷的表现不是「数据
少一截」，而是「WAL 少一半而恢复看起来正常」。判据因此同时卡两处：影子逐
字节比对，以及 `redo.applied > 0`。

守卫正常时的表现是**早于任何数据损坏就拒绝**（先 verify 自洽性，再恢复端
三元组）：

```
incremental set starts at segment 3 but declares base last segment 2
```

#### 9.7.3 基线身份三元组，外加一条同源证明

`base_end_lsn` + `base_last_seg_no` + `base_page_crc32c`。前两项定位「从哪
续」，第三项确定「接在哪个页状态上」——两份 `end_lsn` 相同的基线可能有不同
的页，只有内容 CRC 能把它们分开。恢复时与基线 meta 逐项比对，任一不符即拒绝。

三元组只证明「这是同一份基线」，不证明「源目录就是那个库」。所以创建时还有
一条硬检查：**基线末段必须是源目录同名段的字节前缀**。基线保存的是源段在备份
时刻裁到 `valid_bytes` 的副本，源段之后只会在尾部增长——前缀关系是同源的必然
结果，也是唯一可验证的表征：

```
base last segment 2 does not match the same segment in the source dir
(first 1080 bytes differ): this base set belongs to a different database
```

**缺了这条会怎样**：两个都从段 0 开始、写入轮数相近的小库，段号完全对得上、
三元组也各自自洽、`end_lsn` 也满足「有新记录」。于是产出一个「A 的页 + B 的
WAL」的增量集，恢复后的库数据全错，而 `verify`、`redo` 计数、影子之外的任何
信号都不会报异常。probe 取证：把这条检查短路（`false && ...`），「跨源目录」
用例立刻失败。

接错基线或接错源都不会让恢复失败，它只会产出一个**带着错误数据、看起来完全
正常**的库。所以这里没有「尽力而为」的选项。

#### 9.7.4 单层，不做链

不支持「增量接增量」。理由不是实现难度，而是可验证性：每多一层就多一份
「这一层的页状态是什么」的推理，链上任何一环出错都是静默的。需要更细的恢复
点时，先 `backup_restore_incremental` 落到目录、再对它做一次全量备份当新
基线——那一步会重新建立一份有页、可独立恢复、可校验的基线。

同一基线可以产出多份增量，但恢复时只能接一份（段范围重叠，接两份会互相
覆盖）。这条约束由接口形态保证：`backup_restore_incremental` 每次只接受一个
增量集。

#### 9.7.5 meta 用扩展块，不改 version

增量信息需要 28 字节（三元组），而 `MetaHeader` 只剩 4 字节 `reserved`。
选择在头部之后追加一个 `MetaExtIncremental`（32 字节，自带 CRC），由
`kFlagIncremental` 决定是否存在——**不扩 `MetaHeader`、不升 version**。改了
version 会让所有既有备份集（包括全量）一起失配；而扩展块方案下，老读者读到
这一位不认识，会按「48 + n×40」算长度并与实际不符，直接报 size mismatch
拒绝。这是响亮失败，不是静默误读。

#### 9.7.6 判据

| 判据 | 手段 |
|---|---|
| 主判据 | 基线 + 增量落成目录 → `open` + `recover` → 与**最终**影子逐字节一致，`redo.applied=48 > 0` |
| 段范围 | 增量首段 == 基线末段；末段 == 源末段；段数 == `src_segs - (base_segs - 1)`；`skipped == base_segs - 1` |
| 真的省了 | 增量段数严格少于源段数（否则「增量」名不副实） |
| 覆盖正确 | `overwritten == 1`；落成目录的**每个段**与源目录同名段逐字节相同——基线末段是裁剪版、增量里是完整版，覆盖写错会在这里露出来 |
| 不可当全量 | `backup_restore(inc)` 拒绝（`restorable()` 对增量返回 false） |
| 接错基线 | 用同源目录此刻再做一个全量当基线 → `base end_lsn (146) != incremental base_end_lsn (74)` 拒绝 |
| 接错源目录 | 另一库（段号相同、写得更多）当源 → `does not match the same segment in the source dir` 拒绝 |
| 空增量 | 基线已覆盖到最新 → `no new records after base end_lsn 146` 拒绝 |
| 缺段 | 删增量首段 → verify 失败（不是当成 torn 尾） |
| 源被占用 | `DirLock` 拒绝（与离线全量同一口径） |

主判据必须在两个会话之间做一次 `recover` 再继续写——这是真实用法（进程重启
后不重放就写，事务的 `old image` 会来自过期页）。跳过它，测的就不是这条链路。

#### 9.7.7 已知边界

- **离线**：与全量备份同一口径，要求写者已退出（`DirLock`）。
- **单层**：见 9.7.4。
- **不缩短恢复时间**：恢复仍需重放「基线之后」的全部 WAL。增量省的是备份
  带宽与空间，不是恢复时间。
- **页码不变**：增量的 `page_bytes=0`，`verify` 会给出「只能与基线一起恢复」
  的 warning；`restorable()` 返回 false，所以任何走「独立恢复」路径的入口
  （`backup_restore`、`wal_admin restore`）都会先拒绝。

---

## 十、测试与验证

### 10.1 构建 `[已实现]`

```bash
cmake -S . -B build -DENABLE_FAULT_INJECTOR=ON   # 故障注入默认关闭
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

`ENABLE_FAULT_INJECTOR` 必须用 `option()` 正式声明——否则
`if(ENABLE_FAULT_INJECTOR)` 读的是未定义变量，用户无法从命令行开启。
且需用 `PUBLIC` 而非 `PRIVATE`：测试要调用 `FaultInjector::arm()`。

`ENABLE_ASAN` / `ENABLE_TSAN` 的 CMake 分支只写了 GCC 风格参数，
仅在 GCC/Clang 下可用。

### 10.2 故障注入 `[已实现]`

`FAULT_POINT(name)` 在命中时抛 `FaultInjector::FaultTriggered`。
已插入的崩溃点（`src/segment_manager.cpp`）：

| 崩溃点 | 位置 | 预期恢复行为 |
|--------|------|-------------|
| `wal_before_write` | `append()` 写段文件前 | 无记录落盘 |
| `wal_after_write_before_fsync` | 写后、fsync 前 | 尾部被当作 torn write 截断 |
| `wal_after_fsync` | `sync()` 之后 | 记录已持久化，必须存活 |
| `wal_open_before_truncate_tail` | `open()` 定位后、截断前 | 再次恢复结果一致（幂等） |
| `wal_after_truncate` | `truncate()` 之后 | 恢复反映截断后状态 |
| `archive_after_rename` | 归档段 rename+fsync(dir) 之后、索引追加之前 | 留下孤儿文件；verify 只告警，重跑按 CRC 比对后 adopt |

**写线程必须捕获该异常**。否则异常逃出线程函数触发 `std::terminate`
（`0xC0000409`）——那是真崩溃而非模拟崩溃，测试无法检查磁盘状态。
捕获后需置 `running_ = false` 并设置错误标志，让 `flush()` 明确报错
而非误报成功（已写入但未 fsync 的记录不应被当作已持久化）。

### 10.3 测试清单 `[已实现]`

26 个 ctest 目标（含 `backup` / `archive` / `pitr` / `online_backup` /
`incremental_backup`，见 9.3 / 9.4 / 9.5 / 9.6 / 9.7；`manifest_boundary`
见 7.6.4）。断电注入的三个目标（`powercut` / `torn` / `metadata`）不是
「分钟级」而是**小时级**：每个断电点都要重启一次子进程、跑完整工作负载，
点数是实测出来的（2026-12-10：290 / 469 / 366 点）。单点 7–20 s（越靠后的
点要跑越远的负载），全量在该机上为 44–74 分钟（三个套件并行时的墙钟）。
其余目标以 `recovery` 为主导（本机慢盘上约 2.5 分钟，其余合计十几秒）。
修复前用过「ON/OFF 两轮 × 全绿」作为门槛，现在由 `ci/run_checks.sh` 的
矩阵承担。

> **ctest 默认超时 1500 s 对这三个套件是错的。** 它们会被判成 `Timeout`，
> 而 Timeout 的语义是「失败」——等于把「慢」报成「缺陷」。这正是这三个
> 套件在 M1–M5 期间一直没有重跑的真实原因（不是忘了）。CMake 里现给
> 10800 s 预算，慢就是慢。
`soak` 是其中唯一按**时间**而非用例数计的（CI 里跑 20 秒的短跑，24h 挂机
用同一条命令行加长，见 §10.7）。

| 目标 | 覆盖 |
|------|------|
| `wal_smoke` | append / flush / scan / recover / truncate 基本通路 |
| `wal_recovery_test` | 16 个用例，逐个计时输出 |
| `wal_fault_test` | 8 个崩溃点注入（写路径 5 + 段滚动 3） |
| `wal_analysis_test` | ARIES Analysis 的 8 个用例（含种子与已结束事务） |
| `wal_buffer_pool_test` | 页缓存 13 个用例（WAL-before-page / recLSN / sync / 驱逐 / 撕裂检测 / doublewrite 定点修复 / peek 只读 / 越界 page_lsn 显式失败） |
| `wal_redo_test` | ARIES Redo/Undo 的 15 个用例（CLR 语义 / 幂等 / DPT 接入 / 全局降序 / Undo 前置校验 / I/O 合并计数） |
| `wal_txn_test` | 事务层的 13 个用例（顺序保证 / commit 持久化 / abort 回滚 / 事务表 / 无锁误用拒绝） |
| `wal_ckpt_test` | 检查点的 17 个用例（顺序 / 跨重启恢复 / 损坏处理 / ATT / 异步 / 并发） |
| `wal_retention_test` | 保留策略 10 个用例（水位 / 守卫 / 回收 / 回收后恢复） |
| `wal_shipper_test` | 复制消费者 4 个用例（只发已持久化 / 拒绝即停 / 重启续传 / 解开回收阻塞） |
| `wal_lock_test` | 行锁冲突 / 死锁避免 / 锁表语义 |
| `wal_segindex_test` | 稀疏索引边车（写读一致 / 损坏侧车不影响读 / 缺段回退） |
| `wal_bgthread_test` | 写线程组提交 / 后台刷盘 vs 更新 / 条件变量 worker |
| `wal_cvworker_probe` | 条件变量触发因素的独立四形状二分（不依赖 WAL，便于跨工具链复现） |
| `wal_fuzz_test` | 字节级模糊测试（固定种子 + 轮数，CI 里跑；判据区分结构破坏与内容破坏，见 7.6.4） |
| `wal_manifest_boundary_test` | 清单边界一致性：段短于 `valid_bytes` 必须拒绝启动 / 超出部分必须被忽略 / `open` 成功就必须读得出来（§7.6.4） |
| `wal_powercut_test` | 断电注入：未 fsync 的写整条消失（§12.1，290 点） |
| `wal_torn_test` | 断电注入：在途写被截断在任意字节（§12.4，469 点，页撕裂必须被 staging 修复） |
| `wal_meta_test` | 断电注入：rename / unlink / create 未持久（§12.5，366 点） |
| `wal_soak_test` | 长稳压测：4 写线程 + 周期检查点 + 周期回收 + shipper（§10.7） |

`tests/checkpoint_test.cpp` 中与 ATT 相关的四个用例：

| 用例 | 断言 | 变异后 |
|---|---|---|
| `checkpoint_records_running_txn` | 事务跨检查点仍未提交 → 崩溃后全部改动被撤销 | 空 ATT 时 3 项失败（含未提交数据上盘） |
| `att_captured_after_checkpoint_begin` | ATT 采集点的标记 LSN > `begin_lsn` | 采集挪到 BEGIN 之前时立即失败 |
| `checkpoint_concurrent_with_transactions` | 4 线程事务 + 并发检查点 → `recover()` 成功、幂等、无残留未提交数据 | 空 ATT 时报「残留未提交数据」 |
| `checkpoint_with_committed_txn_not_undone` | 快照里已提交的事务不被 Undo | — |
| `recover_clears_txn_registry` | 恢复后活跃表为空、后续检查点 ATT 为空、引擎仍可提交 | 去掉清理 → 幽灵事务留在表里，后续检查点 ATT 非空 |
| `two_engines_are_isolated` | 两个引擎各持一张事务表；A 的 ATT 不含 B 的事务；恢复 A 不碰 B | 把访问器改成返回共享实例 → 2 项失败（B 的 ATT 混进 A 的事务） |

C16 的设计要点：约 1/4 的事务被**故意泄漏**（`new` 之后不 delete），于是崩溃
时它们仍在运行。若所有事务都规规矩矩结束，崩溃时没有活跃事务，ATT 写错也
无所谓——那样这个用例对 ATT 缺陷毫无鉴别力。这一点是实测出来的：第一版 C16
让所有事务正常结束，空 ATT 变异下**照样通过**。
| `wal_lock_test` | 锁与并发的 7 个用例（冲突 / 定序 / abort 覆盖防护） |
| `wal_segindex_test` | 稀疏索引的 5 个用例（边车 / CRC 回退 / 重启后命中） |
| wal_bgthread_test | 后台线程并发 7 个用例（append / flush / CV worker 持锁约束） |
| wal_cvworker_probe | CV worker 四形状二分（默认跑支持的形状，ll 复现缺陷） |
| `wal_fuzz_test` | 恢复路径确定性模糊测试（见 10.4），含 Analysis 不变量 |

`tests/recovery_test.cpp`：

1. `test_crc32c_agreement` — 软硬件路径一致 + 标准向量 `0xE3069283`
2. `test_corruption_rejected` — 中部 CRC 损坏拒绝启动且数据未被截断
3. `test_torn_tail_truncated` — 尾部不完整静默截断
4. `test_missing_segment_errors` — 删除中间段后 `open()` 因段号缺口拒绝启动
5. `test_multi_segment_scan` — 小容量段滚动出多段，校验段号连续、
   段间 LSN 不交叠、每段不超容量、跨段扫描结果与全量一致
6. **`test_lsn_monotonic_in_file`** — 关键回归防线
7. `test_no_lsn_reuse_after_truncate` — truncate + recover 不复用 LSN
8. `test_read_range_indexed` — 稀疏索引结果集与全量扫描一致
9. `test_manifest` — 清单覆盖除末段外全部段、重开后目录逐项一致、
   清单损坏/缺失时静默回退全量扫描并自愈重写
10. `test_durable_lsn_has_no_gaps` — `durable_lsn` 单调不减、指向的记录可读，
    收尾全量校验 LSN 序列连续
11. `test_read_path_reports_corruption` — 历史段损坏时 `scan` 必须报错
12. `test_reopen_then_append` — 只调 `open()` 不调 `recover()` 后追加不得挂起
13. `test_truncate_removes_segments_cleanly` — 删段后目录不得残留已删条目，
    且重新打开必须成功
14. `test_dir_lock_rejects_second_open` — 同目录第二个引擎被拒绝、不同目录互不
    影响、失败尝试不得误释放锁、析构后可重新打开
15. **`test_empty_rolled_segment_recovers`** — 段滚动中途崩溃留下的空段必须能打开、
    原记录一条不少、能继续追加、**新 LSN 大于崩溃前末条**、再次打开仍正常
    （见 7.6.1 / 7.6.2）
16. **`test_truncate_then_append_must_not_gap`** — 同进程内 `truncate` 之后继续追加，
    LSN 必须从截断点重新开始、flush 不得挂起、磁盘上的 LSN 必须连续、重开后追加
    仍正常（见 7.6.3）

`tests/analysis_test.cpp`（8 个用例，重点在「日志不完整」而非正常路径）：

1. `test_all_committed` — 全部已提交时 ATT 为空、commit_lsns 完整
2. `test_uncommitted_in_att` — 未提交事务留在 ATT，max_lsn 为其 last_lsn
3. `test_aborted_not_active` — ABORT 的事务不算活跃
4. **`test_missing_begin_not_fabricated`** — BEGIN 不在扫描区间内时，
   **绝不能**臆造 `first_lsn = kNullLsn` 的事务
5. `test_broken_prev_lsn_detected` — prev_lsn 断裂必须被 `verify_txn_chains` 检出
6. `test_clr_and_max_rec_lsn` — CLR 视为事务最后一条日志
7. `test_max_rec_lsn_across_txns` — Undo 起点取各活跃事务的**最大** last_lsn
8. **`test_seeded_analysis_survives_begin_before_range`** — 有种子时
   「BEGIN 早于扫描起点」的事务不再判为链断裂；同一份日志不给种子则**必然**
   判为断裂 —— 证明种子是必需的，也即 `recover()` 必须用 `analyze_seeded`
9. 同上附带断言：种子里已 COMMIT / 已 ABORT 的事务不得留在 ATT
   （`commit()` 先 append COMMIT 再摘除注册表，这个中间态真实可达；
   若不剔除，恢复会去 Undo 一个已提交事务）

第 4 项经变异测试确认：把「BEGIN 缺失时跳过」改回 `operator[]` 凭空创建，
该用例与模糊测试立即失败。

第 9 项经变异测试确认：去掉 `if (finished()) continue;` 后该用例失败 2 项。

`tests/buffer_pool_test.cpp`（13 个用例）：

1. `test_basic_with_wal` — 基本读写、刷盘、recLSN 上报后清空
2. **`test_wal_before_page`** — 写页**那一刻**的 `durable_lsn` 必须 ≥ `page_lsn`
3. **`test_no_page_write_when_wal_cannot_sync`** — WAL 无法持久化时
   `flush_dirty` 失败且**零页写入**，页保持脏以便重试
4. `test_capacity_exhaustion` — 只驱逐干净的未 pin 页；脏页与被 pin 的页
   都保留；无法驱逐时返回错误而非等待
5. `test_rec_lsn_captured_on_first_dirty` — recLSN 取首次变脏的 LSN，
   而 `page_lsn` 取最大值
6. `test_page_persistence` — 重建池后能读回页内容；读回的页为干净
7. `test_unopened_engine_accessors` — 未 `open()` 的引擎上所有公开访问器
   不得崩溃
8. `test_new_page_read` — 读取超出文件末尾的页返回零页而非错误
9. `test_page_content_persisted_across_reopen` — 页内容与槽位布局跨重开一致
10. `test_corrupt_page_detected` — 原位槽字节被改坏后 `read` 显式报错
11. `test_doublewrite_repair` — 打开时用 staging 镜像修好撕裂页，且抹掉整个
    staging 区后原位页仍自足（§12.6）
12. `test_peek_bytes_is_read_only` — `peek_bytes` 不标脏、不改 `page_lsn`、
    未载入页按需载入后仍干净；跨页尾与空区间显式报错（§7.9.8 的地基）
13. `test_flush_dirty_rejects_future_page_lsn` — 脏页的 `page_lsn` 越过
    WAL 末尾时 `flush_dirty` **显式报错**（错误信息含页号与两端 LSN），
    零页写入、页仍脏。2.3 之前这里是**永久等待**：`wait_durable` 等一个
    永不追加的位置，没有错误也没有超时（§7.9.9）

第 2、3 项经变异测试确认（禁用 `flush_dirty` 里的 WAL flush 后共 5 处断言
失败）。**这里有个关键的测试设计教训**：只在 `flush_dirty` 返回后查
`durable_lsn` 是无效的——写线程可能恰好已自行推进水位线，违反规则的实现
也能蒙混过关（实测确实蒙混过关过两轮）。必须在写发生的瞬间取样
（`MemStore::write` 里记录 `durable_at_write`），或构造一条无法同步的路径。

> 另一条平台约束：Windows 上带打开句柄的文件无法删除。测试里
> `FilePageStore` 必须先析构再 `remove`，且 `fs::remove` 要带
> `error_code`（否则抛异常）。`.wal.lock` 同理——目录锁持有期间
> `remove_all(wal_dir)` 在 Windows 上会失败。

第 6 项：4 线程 × 1500 次并发 append 后校验段文件内 LSN 严格递增、
无重复、无空洞。**修复前能稳定复现 53 处逆序**。

第 10 项经**变异测试**确认有效：把「只写连续前缀」改回「整批写入」后，
第 10 项与第 6 项都会失败。

> 写自采样型用例时的两个陷阱（都实测踩过）：
> - `read_range` 每次调用都要 open 段文件，采样线程无节制自旋会把磁盘 IO
>   抢光，让写线程几乎无法推进（实测 50s vs 3s）。必须限流。
> - 写线程迭代数不能太小——600 次时整个跑完只有 20 来次采样，
>   用例看似通过实则几乎不设防。

### 10.4 模糊测试 `[已实现]`

`tests/fuzz_test.cpp`。随机操作序列下检验不变量，而不是检验某个具体场景。
确定性种子，失败时打印可直接重放的 seed：

```
wal_fuzz <base_seed> <rounds> <ops_per_round>
wal_fuzz <失败轮次的 seed> 0 <ops>     # rounds=0 表示直接使用该 seed
```

CI 用固定种子 `20240617 120 24`。随机操作覆盖：

- 追加 + flush 批次
- truncate（跨段删除）
- 重启（销毁并重建引擎，交叉验证磁盘上的 LSN）
- 磁盘破坏：随机字节翻转 / 文件截短 / 段文件删除

**核心不变量是「前缀语义」**：破坏后存活的 LSN 必须是期望集合的一个前缀。
不能断言「全部存活」——截短段文件会干净地丢掉尾部若干条，当前段末条记录
被随机字节打坏也会被当作 torn write 截断，这些都是合法行为。
真正危险的是**内部空洞**：某个 LSN 没了、比它大的却还在。

> **约束：同一时刻只能有一个 `WalEngine` 指向同一目录。**
> 该约束现由目录独占锁强制（12.1.1），第二个引擎会被明确拒绝。
> 但模糊测试仍需显式销毁引擎再破坏磁盘——因为「锁冲突」会让
> `open()` 失败，测试就无法继续验证破坏后的行为。
> 模糊测试早期版本没有这个约束，`probe.open()` 直接把第一个引擎
> 正在追加的文件截断了。

这个测试发现了三个真实缺陷（详见 13.4）：`open()` 不重置 LSN 分配器、
`truncate` 目录残留已删段、读路径静默返回残缺结果。

### 10.5 静态审计工具链

| 工具 | 用途 | 备注 |
|------|------|------|
| AddressSanitizer | 越界、UAF | CMake `ENABLE_ASAN`，仅非 MSVC |
| ThreadSanitizer | 数据竞争 | CMake `ENABLE_TSAN`，仅非 MSVC |
| Clang-Tidy | 代码规范 | 未接入 CI |

### 10.6 未覆盖

- **压力与性能**：已有 `wal_bench`（§11.3 / §11.4）与 `wal_soak_test`（§10.7），
  但**24 小时挂机尚未做过**——CI 里只跑 20 秒短跑，长跑的验收口径见 roadmap 4.3。
- **同一目录多实例**：未定义行为（`DirLock` 会明确拒绝），模糊测试已规避。
- **并发 Redo / 恢复期写入**：恢复期间的 `append` / `truncate` / `discard_before`
  现在被**结构性拒绝**（见 7.9.1），所以「恢复与写入并发导致已提交数据被撤销」
  这条路径已经封死；但「多线程同时对同一目录调用 `recover()`」仍由
  `begin_recovery()` 的 CAS 拒绝，未做端到端并发测试。
- **多引擎同进程**：每引擎一份事务表已实现，`two_engines_are_isolated` 覆盖了
  同进程双引擎的检查点与恢复互不干扰；但两个引擎**并发**写入的场景未测。
- **备份 / 归档消费者**：复制侧已有真实 shipper（见 8.4），备份侧仍只有水位
  登记接口、无真实工具，备份水位需部署方自行维护。
- **测试清理错误被吞掉（已查清）**：本套件多数用例用 `remove_all(dir, ec)` 删测试目录，
  `ec` 不检查 —— 于是「根本没删干净」在输出里完全看不见；下一次运行才因目录锁或残留段
  莫名失败，病灶与病因隔了整整一个用例、还跨进程。把这个错误变成可见之后，根因浮出
  水面：`tests/checkpoint_test.cpp` 里的 `FileStore` 析构是 `= default`，**从不关闭
  fd**。于是每个用例都泄漏一个 `pages.dat` 句柄，进程存续期间该文件永远删不掉。
  C19 已改为有界重试 + **硬断言**，并修好 `FileStore`。
  排查时排除了三个看似合理的假设，都不是原因：析构顺序（`coordinator_` 声明在
  `segments_` 之后，故先析构并 join 刷盘线程，顺序是对的）、detached 线程（本仓库没有）、
  故意泄漏的 `Transaction`（无泄漏的用例同样失败）。
  最关键的线索是 **`pages.dat` 删不掉、而 WAL 段与 `.wal.lock` 都删得掉** —— 一次
  `remove_all` 的部分失败把范围缩到了页文件这一侧，而不是「WAL 目录有问题」。
  仍待整改：其余用例的清理错误依旧被吞掉，且部分用例在引擎仍存活时就删目录。

---

### 10.7 长稳压测（soak）`[已实现]`

`tests/soak_test.cpp`，命令行：

```
wal_soak_test <data_dir> [seconds] [threads=4] [window_ms=1000]
                    [ckpt_ms=2000] [reclaim_ms=1000] [segcap=524288]
                    [rate=0] [csv=...]
```

#### 为什么需要它

缺陷分两类。「单次操作错」在 ctest 里一次就现形。「每次都对、重复十万次后整体
错」只在时间尺度上现形：

- fd / 句柄泄漏：每个段滚动多留一个，几十次看不出来，几万次耗尽；
- 注册表 / 锁表残留：事务没注销，ATT 随检查点越来越大；
- 段滚动与回收的长期交互：清单重写、头部删除、删除后重开；
- 检查点失败重试的累积效应；
- 复制水位与回收的竞态：回收绝不能跑到「已确认水位」之前。

ctest 的尺度是几十秒、几千条记录，压不出这些。

#### 负载

| 角色 | 做什么 | 为什么这样设计 |
|---|---|---|
| 4 写线程 | 每线程独占 8 页、区间不相交；每事务 1–3 个 64 字节等长更新，按 (page, offset) 升序；每 9 个事务 abort 一个 | 不相交是为了不让锁冲突污染吞吐判据；升序是严格 2PL 的硬要求；abort 覆盖 CLR/ABORT/Undo 校验路径 |
| 维护线程 | 周期检查点 → 周期回收，**串行** | 两者并发会互撞（`find_last_checkpoint` 扫段 vs `reclaim_segments` 删段），那是测试自身的竞态，会把长跑变成随机失败源 |
| shipper 线程 | pump 到第二目录；sink 校验 LSN 严格 +1 | 连续性就是「水位无空洞」的黑盒判据——跳过一条在从库上与正常数据无法区分 |
| 采样线程 | 1s 窗口：吞吐 / 句柄 / 私有字节 / 段数与字节 / 检查点成败 / 已删段 / 复制滞后 / ATT / 锁表 / 机器侧供给（进程 CPU、他人占用、宿主 steal、cgroup 限流、全机 iowait） | 判据必须可数；曲线只用于展示 |

#### 判据

| 判据 | 口径 | 阈值 |
|---|---|---|
| 零错误 | 任何 `Status` 失败、任何读己之写不一致 | 0 |
| 读己之写 | commit 返回后立刻回读最后一槽 | 100% 一致 |
| 吞吐不衰减 | 稳态窗口首/尾三分位**中位数** | ≥ 0.70（无限速）；不足时按供给量归因，见下 |
| 达产率 | 窗口事务数 / (rate × 线程数) | ≥ 0.90（限速） |
| 句柄稳定 | 稳态内 max−min；首/尾中位数 | ≤ 16；+8 以内 |
| 内存稳定 | 私有字节首/尾中位数 | +32 MiB（ASan 构建 +256 MiB） |
| 磁盘有界 | 峰值段数 / 峰值 WAL / 已删段 | ≤ 32 / ≤ 8 MB / > 0（或段数 ≤ 4） |
| 复制连续 | sink 看到的 LSN 严格 +1；`confirmed == durable` | 必须成立 |
| 收尾干净 | ATT 大小、锁表大小 | 0 / 0 |
| 重启一致 | `recover()` 成功、用上检查点、无 loser、redo 实际重放 > 0 | 必须成立 |
| 恢复后状态 | 每页每槽与**影子模型**逐字节一致；恢复后刷盘重开页文件再比一次 | 0 不符 |

两条口径不能混用：限速跑里吞吐恒等于设定值，「衰减」判据会永远通过——那正是
roadmap 2.2 的教训（先证明差值随被测变量变化，再谈百分比）。限速跑改判
「达产率」，分子用**事务数**（commit + abort）而不是 commit 数：负载里 1/9 是
abort，拿 commit 数比设定值会天生少 11%（实测 0.89，纯口径错误）。

#### 吞吐判据要归因（这个比值有两个自变量）

吞吐比里混着**引擎有多快**和**机器给了多少 CPU**。20 秒短跑在共享 runner 上
会把后者的波动记到前者账上：同一份二进制、同样参数，4 核本机连跑 11 次落在
0.97–1.06，而 CI 上出现过 0.63——引擎没动，机器动了。所以每窗口同时采供给量
（`cpu_cores` 本进程 / `other_cores` 他人 / `steal_cores` 宿主 / `throttle_ms`
配额 / `iowait_cores` 全机），CSV 同步落盘，判据失败时按证据分三档：

| 结局 | 条件 | 输出 |
|---|---|---|
| 通过 | 比值 ≥ 0.70 | `[PASS]`（供给量照打，绿色跑也能看出机器在变慢） |
| 告警 | 比值 < 0.70，CPU 少了（< 首段 85%），且损失**被解释满**（他人 + steal 增量 ≥ 损失 80%，或被配额按住） | `[WARN]`，不计失败但计数，`RESULT` 行明写项数 |
| 失败 | 其余：CPU 没少（引擎慢），或 CPU 少了却没人占用 | `[FAIL]` 并给出证据数值 |

两条口径要点：

- **守恒，不是伴随。** 只要求「他人占用涨了一点」是不够的——多核机器上
  `other_cores` 自身的抖动就有半核，那等于给真回退留后门。损失必须被解释到
  80%，且 `other` 已剔除 `steal`（否则同一份 CPU 在两列各记一次，三列不可加）。
- **全机 iowait 只展示，不参与判定。** 它是整机口径，邻居的磁盘负载同样抬高
  它；拿它做「线程被 I/O 阻塞」的证据，等于把别人的 I/O 记到本进程账上。

阈值与归因都是纯函数（`tests/soak_verdict.h`），由 `tests/soak_verdict_test.cpp`
表驱动锁住 12 个场景（含实测的 1.00 / 0.63 / 0.53 / 1.06，以及守恒线两侧、
steal 只算一次、iowait 不改变判定）。改阈值必须同时改那张表。

#### 实测（Release / clang-cl，本机，600 秒，4 线程满载）

| 指标 | 结果 |
|---|---|
| 事务 | 599,318 commit + 74,907 abort，1,348,446 次更新，**0 错误** |
| 读己之写 | 599,318 次抽查，0 不符 |
| 吞吐 | 首段中位数 1273 → 尾段 1180 txn/s（**0.93**，599 个窗口） |
| 句柄 | [135, 143]，跨度 8；首/尾中位数 141 → 141 |
| 私有字节 | 5.8 → 6.8 MB（+1.0 MiB） |
| 检查点 | 295 次，0 失败；单次 4–33 ms（`WAL_DIAG_CKPT`） |
| 回收 | 577 轮（198 轮无可删），删 694 段；峰值 5 段 / 2.28 MB |
| 复制 | 2,847,300 条，LSN 连续，`confirmed == durable` |
| 重启 | redo 重放 1373 条；186 个槽与影子模型一致；恢复结果落盘后再比仍一致 |

两条诚实解读：

- 尾段 0.93 **不是单调衰减**：曲线里有个别窗口掉到 94 / 146 txn/s（回收与
  检查点撞在同一秒，其中一次 `reclaim took 513ms` 是扫全量日志找检查点）。
  中位数口径下这不足以说明退化；要区分「抖动」与「退化」需要 24h 的样本量和
  分位数（p10/p50/p90），不是把 10 分钟的中位数再算细。
- 句柄 141 在 10 分钟内完全平坦，而段滚动发生了 694 次（每次都要开/关段文件）
  ——这是「没有 fd 泄漏」的直接证据：泄漏会立刻表现为单调上升。

#### 它抓到的两个缺陷

都不属于「累积型」——长跑的价值不只在于时间，也在于**并发 × 频率**：

1. **`flush_dirty` 的「越过 WAL 末尾」判据读的是过期上界**（§7.8）。
   `next_lsn` 在取池锁之前读一次，另一个线程随后追加并把新 LSN 写到页上，
   于是出现「page_lsn 85 越过 WAL 末尾 82」的假阳性——它不是未来的 LSN，
   而是过期的上界。满载下 1 秒内命中，`abort` 的收尾被误判为失败。
2. **共享闸门跨 fsync 导致检查点饥饿**（§7.10.9）。单次检查点
   `total=13553ms`，其中 `gate=13550ms`；30 秒内段数涨到 41（20 MB），
   而吞吐、句柄、内存三项判据全部正常。

两条都已修，回归面是 `wal_txn_test` / `wal_ckpt_test` / `wal_redo_test`。

#### 24h 验收未做

CI 里注册的是 20 秒短跑（`ctest -R soak`），用来持续压并发/回收路径并验证
工具自身；roadmap 4.3 的验收口径是 24h 无失败 + 资源曲线，命令已写死在
CMakeLists 注释里：

```
wal_soak_test soak_data 86400 rate=50 ckpt_ms=5000 reclaim_ms=2000
```

限速 50/s×4 是为了让一天的总写入量可控（约 1–2 GB），同时仍覆盖段滚动、
回收、检查点与复制；不限速跑一天会写掉几百 GB，磁盘成为唯一瓶颈，反而压不出
要测的东西。

---

## 十一、性能

### 11.1 结构性瓶颈 `[已实现代码中的已知点]`

- `append()` 每条记录一次堆分配 + 两次 `memcpy`（`ByteView` 未接入）。
- `SegmentManager::append` 每条记录一次 `lseek` + 一次 `write`
  （可用 `pwrite` 省掉 lseek）。
- `Slot::data` 为 `std::vector`，`try_push` 每次拷贝并可能重新分配。
  预分配 capacity 或改用字节 arena 可减少分配器压力。
- `Slot` 无 `alignas`，跨核 false sharing。
- 写线程每条记录一次 `segments_.append()`，内部持锁 + `lseek` + `write`；
  可改为整批拼接后单次写。
- `notify_pending()` 每次 `append()` 都取一次 `mutex_`，高并发下是热点。
- `read_range` 每次调用为每个段 `open` + `close` 一次 fd。

### 11.2 稀疏索引与清单的效果 `[已实现]`

- `read_range` 从 O(段大小) 降到 O(kIndexStride) 条记录（仅当前段）。
- `open()` 重建段目录从 O(整个 WAL) 降到 O(段数) + O(最后一个段)。

### 11.3 性能指标与基线 `[已实现]`

早期文档给过两条互相矛盾的指标：「并发写入 ≥ 90,000 ops/s」与
「append + commit p99 ≤ 175 µs」。后者意味着最多约 5,700 次 fsync/s
（1 / 175µs），与前者差一个数量级——除非「ops」不含 commit。

现在有了可复跑的基准，这条矛盾有了实测答案：**本引擎每次 commit 都要等
一次 fsync，提交吞吐的上限就是 fsync 频率**。90,000 txn/s 在单盘上不可能；
175 µs 的 p99 只有把 fsync 从提交路径里拿掉才谈得上——那等于放弃 commit
的持久性承诺，与本项目的核心目标直接冲突。旧指标作废。

#### 测量口径

- 工具：`bench/`，CMake 目标 `wal_bench`（**不注册进 ctest**）。基准要真实
  fsync 与真实页文件，跑一遍是分钟级，且结果依赖卷，不适合放进 CI。
- 负载：等长 8 字节 UPDATE；一个事务 = BEGIN + N×UPDATE + COMMIT。
  `commit()` 返回即「COMMIT 已持久化」，所以每次提交必然含一次 fsync。
- 页文件与 WAL 同目录、同一卷；页缓存 256 帧。
- 吞吐与延迟每配置跑 3 轮取中位数，并打出**极差**（`spread`）——它就是这组
  数字的分辨力下限：极差 ±31% 时，任何小于 31% 的优化都无法被这组数字证明。
- 复跑（Linux / Windows Git Bash 均可；`--dir` 建议指向 SSD）：

```bash
cmake -S . -B build-bench -DENABLE_BENCH=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build-bench --target wal_bench
./build-bench/wal_bench all --txns 3000 --budget 0 --repeat 3 --dir /fast/walbench
# 锁开销单独测（§11.4）：不建事务、不 fsync，靠诊断开关做 A/B
./build-bench/wal_bench append --txns 600 --repeat 8 --dir /fast/walbench
```

#### 基线

环境：Windows / 24 硬件线程 / clang 22.1.0 Release；数据目录在系统 SSD
（`fsync` 实测 p50 ≈ 1 ms）。

**提交吞吐**（每配置 3 轮 × 3000 事务 = 9000 样本；`p50/p99` 为 commit 延迟）

| 页热度 | 更新/事务 | txn/s | 极差 | 更新/s | p50 | p99 | 页缓存命中 |
|---|---|---|---|---|---|---|---|
| hot | 1 | 1207 | ±5% | 1207 | 750 µs | 1400 µs | 99.3% |
| hot | 4 | 1233 | ±14% | 4933 | 754 µs | 1338 µs | 100% |
| hot | 16 | 867 | ±31% | 13864 | 1152 µs | 1514 µs | 100% |
| cold | 1 | 816 | ±6% | 816 | 1120 µs | 1466 µs | 6.1% |
| cold | 4 | 638 | ±2% | 2553 | 1122 µs | 1525 µs | 6.0% |
| cold | 16 | 280 | ±37% | 4473 | 1015 µs | 9794 µs | 6.2% |

hot = 32 页（装得进缓存）；cold = 4096 页（远超缓存，脏页逼近容量上限时
引擎走 update() 内的 flush_dirty 重试路径）。

**commit 延迟分布**（3000 事务/轮 × 3 轮 = 9000 样本，单更新事务）

| p50 | p90 | p99 | max | mean |
|---|---|---|---|---|
| 714 µs | 1212 µs | 1401 µs | 1744 µs | 763 µs |

**组提交**（写者页区间互不相交，无锁冲突；单轮）

| 写者数 | txn/s | 相对单写者 |
|---|---|---|
| 1 | 1161 | 1.0× |
| 2 | 1626 | 1.4× |
| 4 | 3254 | 2.8× |

**恢复**（写完不刷尾页 → 重新 open + `recover()`；3 轮取中位数）

| 组 | 事务 | tail | 检查点间隔 | WAL | open | recover | redo 记录数 |
|---|---|---|---|---|---|---|---|
| A | 750 | 375 | 单次 | 0.6 MB | 86 ms | 166 ms | 6000 |
| A | 3000 | 375 | 单次 | 2.4 MB | 306 ms | 592 ms | 24000 |
| A | 12000 | 375 | 单次 | 9.6 MB | 1151 ms | 2327 ms | 96000 |
| B | 3000 | 0 | 单次 | 2.4 MB | 313 ms | 584 ms | 24000 |
| B | 3000 | 750 | 单次 | 2.4 MB | 317 ms | 621 ms | 24000 |
| B | 3000 | 3000 | 单次 | 2.4 MB | 320 ms | 727 ms | 24000 |
| C | 3000 | 0 | 375 | 2.4 MB | 304 ms | 200 ms | 3000 |
| C | 3000 | 0 | 93 | 2.5 MB | 300 ms | 151 ms | 192 |

tail = 最后一次检查点之后写入的事务数；A 组的变化量是「日志总长」，
B 组是「单次检查点的位置」，C 组只有「检查点间隔」。

#### 结论

1. **fsync 决定上限**。单更新事务 p50 = 714 µs、p99 = 1401 µs，几乎全是
   一次 fsync 的代价；把同一二进制放到仓库所在的机械/虚拟盘上，p50 变成
   55 ms、吞吐 16.7 txn/s（约 78× 慢）。**绝对数字不可跨卷比较**，引用基线
   必须连同卷一起写。
2. **组提交有效但只摊销等待**。4 写者 3254 txn/s，是单写者的 2.8×；每个
   提交自己的 p50 不降反升（723 → 1194 µs），因为一次 fsync 服务的提交数
   变多、但每个提交都要等这一轮。要继续提高吞吐只能减少 fsync 次数
   （组提交窗口）或换更快的持久设备，不是优化 append 路径能解决的。
3. **事务越大越不划算**（hot：1 → 16 更新/事务，txn/s 1207 → 867）。
   commit 固定成本不变，单事务记录数增加只延长 fsync 前的批内组装时间。
4. **冷页集代价明显**：4096 页 / 256 帧下命中率 6%，吞吐降到 280–816 txn/s；
   cold+16 的 p99 飙到 9794 µs，来自脏页逼近容量上限时的 flush_dirty 重试
   （一次刷全部脏页 + 页文件 fsync）。这是当前页缓存「不可驱逐脏页」的直接
   体现，也是 2.3 之后值得单独立项的点。
5. **单次检查点不缩小 redo**。B 组的 redo 记录数恒为 24000（= 全量）：检查点
   的 DPT 在刷脏页**之前**采集，而 `page_lsn` 不持久化（见 7.8 与
   `buffer_pool.h` 的 PageTrailer 说明），重启后所有页的 recLSN 仍指向各自
   最早那一次更新，redo 只能从那里开始。真正有效的是**周期**检查点：间隔
   375 → redo 3000 条、间隔 93 → redo 192 条。
6. **恢复里最贵的不是 redo，而是扫描**。A 组 0.6 MB → 9.6 MB：`open()` 86 →
   1151 ms（重建段目录 + 扫描最后一段），`recover()` 166 → 2327 ms
   （`find_last_checkpoint` 全程扫描 + Analysis + Redo）。9.6 MB / 2327 ms
   折合约 4.2 万条记录/s，这是 2.4 并行 redo 与 2.3 I/O 合并的靶子。
   2.3 落地后 Undo 阶段的 pread 从 2N 降到个位数（§7.9.9），但「扫描主导」
   这一点不变——`open()` 与 `find_last_checkpoint` 仍与日志长度线性，它们
   才是 2.4 要压的部分。
7. **测量分辨力有限**。本机极差 ±2–37%（外部干扰：杀毒扫描、后台 IO）。
   roadmap 2.2 的验收线是「锁开销 >5% CPU」，用在线场景的基准**测不出来**
   ——它的分母里含着毫秒级的 fsync 等待。要回答这个问题必须换口径单独测，
   见 §11.4。

### 11.4 append 热路径的锁开销 `[已实现：评估结论为不立项]`

每条记录写入都要过 `maintenance_gate_` 的共享锁（§7.9.1 的假持久化修复
带来的代价）。roadmap 2.2 的立项判据是「构成可测瓶颈（>5% CPU）」，本节
是这条判据的测量与结论。

#### 为什么不能沿用 §11.3 的基准

在线场景的口径是 txn/s 与 commit 延迟，分母里含着一次 fsync（本机 0.8–1 ms）。
锁的成本是**纳秒级**，被毫秒级的 IO 等待一除，占比落到千分位以下——
不是「影响很小」，而是**这个口径看不见它**。所以另开 `wal_bench append`
场景，分三段测三个不同的问题。

三条降噪措施（缺一条结论就不可信）：

- **只测 append**：E1 不建事务、不 fsync，分母只剩写入路径本身。
- **配对 + 顺序交替**：每轮连续跑「持锁」「跳过锁」各一遍，用**同轮差值**
  做样本；且第 0 轮先持锁、第 1 轮先跳过，交替进行。固定「总是先跑持锁组」
  会把冷启动成本（目录与页文件首次创建、NTFS 日志）算进差值——实测让
  E1 的差值从 16.8 ns 漂到 30.8 ns，E2 从 −0.6 μs 漂到 +2.5 μs。
- **用线程 cycle 而不是 CPU 时间**：`GetProcessTimes` 的更新粒度是时钟中断
  （15.6 ms），在微秒窗口里读出来只有 0 或 15625 μs 两个值，第一版因此
  得到「跳过锁反而多花 305 ns/次」这种荒谬结果。改用
  `QueryThreadCycleTime`（单 cycle 精度，且阻塞期间不增长——正好符合
  「CPU 占比」的定义）。

#### 三段实验

| 实验 | 测什么 | 方法 |
|---|---|---|
| E1 | 锁在**写入路径**里的绝对成本 | 30.7 万条裸 append，每批 800 条后 flush 等排空（批内远小于 ring 的 1024 深度，避免背压自旋这种贵两个数量级的开销混进来） |
| E2 | 锁在**真实事务**里占多少 | 完整事务（BEGIN + k×UPDATE + COMMIT），扫 k = 1/4/16 判别差值是否随 append 次数线性增长 |
| E3 | 锁**本身**的伸缩性 | 直接对 `std::shared_mutex` 做共享获取，1/2/4/8 线程。不含引擎，只为回答「多写者下会不会成为 cache line 争用点」 |

**结果**（`wal_bench append --txns 600 --repeat 8`，C: 卷，clang 22.1 Release）：

| 指标 | 值 |
|---|---|
| E1 持锁 / 跳过锁（墙钟） | 389.9 / 374.9 ns/次 |
| E1 配对差值（墙钟） | **+17.3 ns/次（4.4%）**，极差 −0.6 .. +28.3 |
| E1 配对差值（线程 CPU） | **+16.9 ns/次（4.5%）**，极差 −1.8 .. +33.6 |
| E2 k=1（3 次 append）线程 CPU | 20.8 μs/txn，差值 +0.82 μs（+3.9%），极差 −4.2 .. +9.9 |
| E2 k=4（6 次） | 22.9 μs/txn，差值 +1.16 μs（+5.0%） |
| E2 k=16（18 次） | 39.4 μs/txn，差值 +1.44 μs（+3.7%） |
| E3 1/2/4/8 线程 | 19.0 / 38.5 / 43.8 / 63.9 ns/次 |

墙钟与线程 CPU 两个独立口径在 E1 给出同一个数字（17.3 vs 16.9），这是
「差值确实是 CPU 消耗而不是调度噪声」的直接证据。

#### E2 的差值不可采信——判别实验

E2 的差值（+0.8 ~ +1.4 μs）比 E1 推出的预期值大一个数量级：每事务
3 次 append × 17 ns ≈ **51 ns**。判别办法是改变 append 次数：

- **若差值来自锁**，它必须随 k 线性增长（k=1→16 是 6 倍），且绝对值为
  51 → 306 ns。
- **实测**：0.82 → 1.44 μs，只涨 1.76 倍，绝对值全部大一个数量级，且三组
  极差都跨零。

所以那 1 μs 是**固定偏置**，与 append 次数无关——两组用不同目录、不同
文件系统状态，这类偏置无法通过加轮次消掉。小样本（150 事务）时它还伪装成
「随 k 超线性增长」（0.62 → 2.21 → 13.37 μs），样本加到 600 后立刻塌回噪声。
**这条记录的用处是提醒：A/B 的差值必须先证明它随被测变量变化，否则它什么
都没说明。**

#### 结论：不立项

把 E1 与 E2 的实测数字组合（分子分母都是实测，只做除法）：

| 项 | 值 | 来源 |
|---|---|---|
| 单次 append 的锁成本 | 17 ns | E1 配对差值 |
| 单事务 append 次数（k=1） | 3（BEGIN / UPDATE / COMMIT） | transaction.cpp |
| 单事务的锁成本 | **51 ns** | 3 × 17 |
| 单事务的线程 CPU | 20.8 μs | E2 |
| **锁占事务 CPU** | **0.25%** | 51 ns / 20.8 μs |

判据是 >5%，实测 0.25%，**关闭 2.2，不做**。

即使把口径换成最不利于这个结论的 E1（分母只算写入路径），也只有 4.4%——
低于判据线，且那是「写入路径内部的占比」，不是「CPU 占比」。

E3 给多写者场景留了一个观察：8 线程争用时单次共享获取从 19 ns 涨到 64 ns
（×3.4）。若将来要做多写者（当前定位是单写者，见 README），这把锁是第一个
该换的东西——但即便到时，64 ns 相对 append 路径本身的 390 ns 也只是 16%，
仍不是首要矛盾（首要矛盾是 ring 背压与单写线程，见 §11.1）。

#### 诊断开关

`WAL_DIAG_NO_MAINT_GATE=1` 让 `append()` 跳过共享锁，**只为复现本节而存在**。
它不是优化选项：

- 跳过之后「检查 `accepting_`」与「分配 LSN + push」不再是一个原子段，
  维护窗口（truncate / recover）期间的 append 可能拿到随后被丢弃的 LSN
  ——正是这把锁要防的假持久化。
- 构造时读取，设置即在 stderr 报警（与 `WAL_NO_DOUBLEWRITE` 同惯例）。

保留而不删的理由：本节的结论是「不做」，而「不做」这个判断将来会被重新
提起（换了 STL、换了平台、加了写线程）。届时重跑 `wal_bench append` 就能
复核，不必先把开关加回来。

---

## 十二、部署与运维

### 12.1 目录结构 `[部分实现]`

```text
data/wal/
├── 0000000000000000.wal     # 段文件，%016llu.wal
├── 0000000000000001.wal
├── wal_manifest.bin         # 段目录清单（append-only，逐条 CRC）
└── .wal.lock                # 目录独占锁（OS advisory lock，见 7.0）
```

### 12.1.1 目录独占锁 `[已实现]`

`include/wal/dir_lock.h`。同一目录开两个 `SegmentManager` 会互相踩踏——
两者各自持有 fd 并对同一文件做 lseek/write/truncate。这是**静默的数据损坏**，
没有任何报错。因此 `open()` 会获取目录独占锁，第二个引擎明确失败。

两层保护，缺一不可：

| 层 | 机制 | 为什么需要 |
|----|------|-----------|
| 进程内 | 静态注册表（canonical 路径集合） | POSIX 记录锁按**进程**而非 fd 生效，同一进程内两个 fd 各自都能「加锁成功」 |
| 跨进程 | OS advisory lock（`fcntl` / `LockFileEx`） | 内核在进程崩溃时自动释放，不会留下需人工清理的死锁 |

**不用「owner 文件 + PID」方案**：`kill -9` 后 PID 文件会变成需要人工判断的脏状态。

锁只在首次 `open()` 时获取（`recover()` 会重复调用 `open()`，
不能因此把自己锁在外面），持有到 `SegmentManager` 析构。

> Windows 实现的坑：`_open()` 返回的是 CRT 文件描述符，**不是** Win32 `HANDLE`。
> 必须用 `_get_osfhandle` 转换；直接 `reinterpret_cast` 会拿一个无意义的句柄
> 去调 `LockFileEx`，表现为「永远加锁失败」，于是所有 `open()` 都报锁冲突。

回归测试 `test_dir_lock_rejects_second_open`，并经变异测试确认
（禁用锁后该用例立即失败）。

`archive/`（压缩 + AES-GCM 加密）、`checkpoints/` **均未实现**。

### 12.2 监控指标 `[未实现]`

当前可从公开 API 手工获取：`durable_lsn()`、`next_lsn()`、`error_lsn()`、
`error_message()`、`segment_list()`。

### 12.3 告警阈值（设计）

- WAL 生成速率 > 100 MB/s 持续 5 分钟
- fsync p99 > 10 ms
- checkpoint age > 300 s（依赖检查点，未实现）
- 复制延迟 > 60 s（依赖复制，未实现）
- 段文件数 > 1000

---

## 十三、设计与实现的差异记录

### 13.1 待办（设计已定，代码未实现）

| 项 | 章节 | 现状 | 影响 |
|----|------|------|------|
| `read_range` 跨段索引 | 7.4 | 仅当前段有 `index_`，历史段从段首线性扫 | Undo 的随机点查会是 O(段大小)；建议等 ARIES 落地后再做 |
| 段回收策略 | 7.5 | 只有 `truncate()` 能删段，无「保留 N 段 / 时间窗口」策略 | WAL 目录会无限增长 |
| `ByteView` 接入 | 3.2 | 已定义但无人引用；`append` 每条记录一次堆分配 | 分配器成为吞吐瓶颈 |
| `BlockHeader` / 块对齐 | 4.3 | 定义存在，写入路径不写块头 | torn write 只能靠记录级 CRC，无法按块界定损坏范围 |
| ARIES Analysis | 7.7 | ✅ 已实现（ATT + 链校验） | — |
| ARIES Redo / Undo | 7.9 | 部分实现（不支持变长更新 / 行级 DELETE） | 变长更新恢复时残留字节 |
| 检查点与 ATT 落盘 | 7.9.7 | 未实现 | 恢复期再次崩溃会丢失 undo 进度 |
| `Transaction` 调用侧 | 7.8 | 未实现 | WAL-before-page 的调用顺序靠约定，无编译期保障 |
| 检查点与四维截断 | 8 | 未实现；`truncate()` 不考虑活跃事务/复制槽/备份 | 截断可能删掉仍需保留的日志 |
| 压缩 / 加密 | 9.2 | 未实现（按段归档已于 9.4 落地，仅 store） | 零第三方依赖；加密还需密钥管理与 nonce 唯一性，须单独立项 |
| 备份 / PITR / 增量 | 9.3 / 9.5 / 9.6 / 9.7 | 已实现（离线、在线、`--to-lsn`、单层增量） | 仅剩「更早时间点」（需更老备份集或用归档段重建）与「增量链」 |
| 监控指标 | 12.2 | 未实现 | 无法观测 |
| 性能基准 | 11.3 | 未实现，且原指标自相矛盾 | 无法验证吞吐目标 |
| k 路归并 | 6.4 | 用 `std::sort` | stripe 数增加后成为瓶颈 |
| stripe 数 / 容量可配 | 6.2 | 硬编码 `4` / `1024` | 无法按负载调优 |
| 多实例语义 | 12.1.1 | 已实现目录独占锁（进程内 + 跨进程） | ✅ 已完成 |
| `ByteView` 命名空间 | 3.2 | 留在全局命名空间 | 接入时需迁入 `wal::` |

### 13.2 未根治的正确性风险

- **`kMaxGapSpins` 降级行为**：LSN 永久丢失时放弃该条并报错，
  此时段文件会出现 LSN 空洞。生产环境应改为 fail-stop（拒绝启动）。
- **`gap_wakeup_` 握手的时序**：写线程清标志 → sleep → 复查。
  若生产者在写线程清标志之后、复查之前完成 push，标志会被覆盖丢失，
  写线程多睡一轮（50µs）后仍会醒来重试——不影响正确性，只增加延迟。
  `try_push` 每次成功都置位，故最坏情况是多睡 500µs。
- **`segment_list()` 与 `read_range` 的 TOCTOU**：`read_range` 在锁内取
  目录快照后释放锁做 I/O，其间写线程可能滚动段。快照中的段号仍会
  被读取（文件存在），但新段的记录不在快照里。当前靠「快照缺失的段
  不会产生错误结果」保证语义宽松，若将来要求强一致需重新审视。
- **无锁事务的区间冲突：只能检测，不能修复**：`Transaction` 不传
  `LockManager` 时，loser 的 before-image 与 winner 的已提交值交错没有
  任何自动还原路径——正确值在 winner 的日志里，但 loser 的回滚无权替
  winner 决定最终值。§7.9.8 的 Undo 前置校验把它从「静默损坏」变成显式
  失败（`WAL_UNDO_VERIFY=strict` 下 abort / `recover` 报错），代价是这类
  库打不开。适用范围不变：无锁模式仅供单线程 / 区间不相交场景。

### 13.3 有意偏离

| 项 | 偏离 | 理由 |
|----|------|------|
| `Result<void>` | 用独立的 `Status` 类 | `Result<void>` 无法实例化 |
| CRC 覆盖范围 | header 前 40 字节，排除 `crc32c` 与 `padding` | 「覆盖整个 header」会自指 |
| `verify_record` 版本策略 | 仅拒绝 `version > kFormatVersion` | 硬拒 `!=` 会把旧版本文件误判为损坏并静默截断 |
| `current_seg_` | 保持 `std::atomic` | `read_range` 无锁读它做上界钳制，是正确性依赖 |

### 13.4 已修复缺陷归档

代码审查与模糊测试发现并已修复：

| 优先级 | 缺陷 | 修复 | 测试 |
|--------|------|------|------|
| **P0** | `open()` 不重置 LSN 分配器 → 写线程死等、`append()` 永久挂起 | `open()` 从 `file_end_lsn_ + 1` 重置 | `test_reopen_then_append` |
| **P0** | 中部 CRC 损坏被当作 torn write 静默截断 | 区分两类损坏，中部拒绝启动 | `test_corruption_rejected` |
| **P0** | 段缺失时 `read_range` 静默跳过返回残缺结果 | 改为报错 | `test_missing_segment_errors` |
| **P0** | `FAULT_POINT` 未插入任何写入路径 | 插入 5 个点；`option()` 声明 | `wal_fault_test` |
| **P0** | `FAULT_POINT` 未覆盖段滚动路径 | 插入 3 个滚动边界注入点 | `test_crash_at_all_roll_points` |
| **P0** | `writer_cv_` 谓词漏 `!retry_batch_.empty()` → 永久阻塞 | 谓词补全 | — |
| **P1** | `read_range` 读到历史段损坏时静默 `break` 并返回 OK | 历史段任何校验失败都报错 | `test_read_path_reports_corruption` |
| **P1** | `truncate` 目录残留已删段 → 下次 open 永久拒绝启动 | 改为保留「边界段」并让其成为新当前段 | `test_truncate_removes_segments_cleanly` |
| **P1** | 段文件内 LSN 乱序（实测 53 处逆序） | 只写连续前缀 + `pending_` 持有 | `test_lsn_monotonic_in_file` |
| **P1** | `error_msg_` / `error_lsn_` 发布顺序颠倒 | `report_error()` 封装 | — |
| **P1** | `read_range` 从段首线性扫至文件尾 | 稀疏索引 | `test_read_range_indexed` |
| **P1** | `crc32c` 无条件用 SSE4.2 → 老 CPU SIGILL | 运行时检测 + 软件回退 | `test_crc32c_agreement` |
| **P1** | 写线程抛异常 → `std::terminate` | try/catch + 停机标志 | `wal_fault_test` |
| **P1** | 写线程停止后 `append()` 背压自旋不退出 | 检查 `running()` | `wal_fault_test` |
| **P1** | 软件回退 `crc32c_sw` 索引越界（`v >> 24` 未掩码） | 修正为 slicing-by-8 双字处理 | `test_crc32c_agreement` |
| **P1** | 段目录每次 `open()` 全量重建 → 启动 O(整个 WAL) | append-only 清单 + 自愈回退 | `test_manifest` |
| **P1** | 段目录条目按 `current_seg_` 定位，重开后整体错位 | 改用 `index_of_segment_locked(seg_no)` | `test_manifest` |
| **P1** | 段号缺口 / 段间 LSN 交叠 / 段头与文件名不符均被静默接受 | `open()` 三项一致性校验 | `test_missing_segment_errors` |
| **P1** | 段头 CRC 只写不验 | `scan_segment` 校验 CRC + `segment_no` 一致性 | — |
| **P1** | `truncate` 只能截当前段，历史段永不回收 | 跨段删除 + 边界段截尾 | `test_multi_segment_scan` |
| **P2** | `open()` 失败残留 `coordinator_` → 永久失败 | 失败时 `reset()` | — |
| **P2** | `truncate` 不回退 `file_end_lsn_` → LSN 复用 | 同步回退并重建索引 | `test_no_lsn_reuse_after_truncate` |
| **P2** | `start()` 不重置 `durable_lsn_` | 重置全部状态 | — |
| **P2** | `open()` 两次全文件扫描 | 合并为单次 `scan_segment` | — |
| **P1** | 同目录多实例互相踩踏 → 静默数据损坏 | `DirLock`：进程内注册表 + OS advisory lock | `test_dir_lock_rejects_second_open` |
| **P0** | `rewrite_manifest_locked` 在 `size() < 2` 时提前返回 → 截断到首段 / 回收后只剩当前段时残留旧清单，下次 `open()` 因「清单说有、文件却不在」**确定性拒绝启动**（无需崩溃即可触发） | 改为无条件重写（只剩当前段时写空清单，`manifest_load` 判不可用 → 回退全量扫描） | `test_truncate_to_first_segment_reopen` / `test_reclaim_to_current_reopen` |
| **P1** | `truncate` / `discard_before` 先删文件后重写清单 → 「删完若干段、清单未重写」的崩溃窗口同样锁死 WAL | 重排为「内存裁剪目录 → 重写清单 → 删文件」：任何崩溃点的清单都只覆盖确定保留的段，崩溃最多让截断/回收「少做一点」 | 同上两条回归测试 |
| **P1** | 写线程干净停机时 `wait_durable` 对未持久化目标返回 `Ok`（谓词的 `!running_` 只该负责唤醒，不该负责成功） | 停机且 `durable_lsn < target` 时显式报错 | — |
| **P1** | 关停 + 持续写失败时写线程无限重试 → `stop_and_join()` 永不返回、析构挂死；关停中 gap 自旋同理 | 关停路径丢弃未持久化条目并退出，由 `wait_durable` 对应报错 | — |
| **P1** | 写线程异常停止后 ring 残留条目在重启后与新分配的 LSN 撞号（`std::sort` 不稳定决定谁被写盘） | `start()` 排空并丢弃 ring 残留（从未持久化，flush 报错是诚实语义） | — |
| **P1** | `kMaxGapSpins` 降级每 1 亿次自旋只丢 1 条记录且 `next_expected_lsn_` 不推进（约 14 小时/条） | 按本节 13.2 的结论改为 **fail-stop**：停写线程、所有 flush 立即报错 | — |
| **P1** | `Transaction` 析构中 `abort()` 失败后仍从注册表注销 → 未回滚改动留在页上、ATT 漏记 → 未提交数据静默变可见（违反不变量 17） | abort 失败时保留注册表条目与锁（恢复期重试回滚），stderr 留痕 | — |
| **P2** | `read_range` 的 `cur_seg_snap` 在锁外读取 → 与目录快照之间滚动段会把新当前段误判为历史段，写一半的记录被当成真实损坏报错 | 移入锁内与快照同取 | — |
| **P2** | `truncate` 后 `pending_start_lsn_` 不重置 → 下一条 append 把边界段头 `start_lsn` 覆盖成中间值（该字段当前无读者，属潜伏缺陷） | 跟随新当前段的实际状态重置 | — |
| **P2** | `analyze_seeded` 吞掉 scan 错误，ATT 残缺仅靠 redo 对超集的重复扫描间接兜底 | `AnalysisResult` 增加 `scan_error` 字段，`recover()` 显式检查，消除隐式耦合 | — |
| **P1** | **BufferPool 撕页竞态**：`fetch_page` 返回裸 `Page*`，`apply_change` 在池锁外 memcpy 改页内容，与 `flush_dirty` 池锁内的整页读并发。形式上是 data race（UB），实质是把「半新半旧」的页写盘；若撕裂发生在 `append` 之后、`mark_dirty` 之前，页上 `page_lsn` 仍是旧值，WAL-before-page 复核会放行，崩溃后该撕裂**永久留在盘上**（日志里没有这条更新，恢复期 Redo 修不了它） | 立锁纪律不变量（§7.8）：页内容变更唯一入口 `BufferPool::apply_bytes`（取页→memcpy→标脏全在池锁内一次临界区完成），`page_lsn` 读取改用只读访问器 `BufferPool::page_lsn()`；`apply_change` 与 redo 的幂等探测随之收口。不新增锁、不重排锁序，两阶段复核语义不变（§7.9.5） | `wal_bgthread_test` 的 `test_bg_flush_vs_update`（4 线程 × 各自 16 字节槽位压同一页 + 后台 `flush_dirty`，在 `PageStore::write` 处逐槽校验「落盘快照必为某次完整写入」+ seq 单调 + 终态无丢失） |

**后续加固（未实施）**：① 页校验和（页尾 CRC32C）——把「WAL 记录尚未落盘时
被写盘的撕裂页」从静默损坏变成恢复期显式失败，需先定义页格式版本与旧
`pages.dat` 的兼容策略；② `fetch_page` 改为返回不可变视图/句柄，彻底消除
「裸指针 + 约定」对纪律的依赖；③ `ENABLE_TSAN` 进入 CI 常规矩阵
（ThreadSanitizer 在 Windows 目标上不受支持，只能在 Linux runner 上验证）。


---

## 十四、实现路线图

| 阶段 | 交付物 | 状态 |
|------|--------|------|
| **P0 原型** | 单文件 append-only WAL，LSN、CRC、scan、flush | ✅ 已完成 |
| **P0 正确性** | 损坏分类、段缺失报错、故障注入、LSN 顺序不变量 | ✅ 已完成 |
| **P0/P1 段管理** | 按字节容量滚动、段目录、清单、跨段索引、跨段 truncate | ✅ 已完成（7.1–7.5） |
| **P1 接口安全** | 同目录独占锁（`DirLock`） | ✅ 已完成（12.1.1） |
| **P1 回归防线** | 恢复路径模糊测试 + 变异测试验证用例有效性 | ✅ 已完成（10.3 / 10.4） |
| **P1 段管理** | 段回收策略、历史段索引 | ⬜ 未开始（13.1 前两项） |
| **P2 恢复** | ARIES Analysis（ATT） | ✅ 已完成（7.7） |
| **P2 恢复** | 最小页缓存（WAL-before-page + recLSN + sync） | ✅ 已完成（7.8） |
| **P2 恢复** | ARIES Redo / Undo（CLR、DPT 接入） | ✅ 已完成（7.9） |
| **P1 事务集成** | `Transaction` 层：先写日志再标脏 | ✅ 已完成（7.10） |
| **P2 恢复** | 检查点与 ATT/DPT 落盘、跨重启恢复 | ✅ 已完成（8.1） |
| **P1 事务集成** | 行锁与死锁避免（严格定序 + 严格 2PL） | ✅ 已完成（7.11） |
| **P2 恢复** | 异步 / 周期性检查点（CheckpointManager，不阻塞调用方） | ✅ 已完成（8.1.5） |
| **P2 性能** | 历史段 LSN 索引（Undo 的随机点查） | ✅ 已完成（7.4） |
| **P2 生产化** | 指标、告警、基准（需先厘清指标定义） | ⬜ 未开始 |
| **P2 保留** | 四维截断 + 段回收（discard_before） | ✅ 已完成（8.2 / 8.3） |
| **P3 扩展** | 备份归档工具、CDC、压缩加密、k 路归并 | ⬜ 未开始（复制侧 shipper + 水位接入已完成，见 8.4；备份侧仍缺真实归档工具） |
| **P4 高级** | 并行 Redo、PITR、跨地域复制 | ⬜ 未开始 |

**建议的下一步顺序**：

恢复链路现已**跨重启闭合**，事务层有行锁保护，历史段点查有稀疏索引。剩下的
按优先级：

1. **备份侧真实归档工具与水位上报**（§8.2 / §8.4）。复制侧 shipper + 水位
   接入与四维截断已完成，`truncate()` 之外已有 `discard_before` 做头部回收；
   仍缺的是备份侧真实工具去上报「备份已保有到哪」，否则备份水位维度无法闭合。
2. **厘清性能指标定义**（11.3）。`read_stats()` 已提供了一个可用的读放大
   观测点，可作为该节的起点。
3. **并行 Redo**（P4）。需先定义页 latch 获取顺序与 redo 期间的写入准入。

---

## 十二、断电级持久性验证（power-cut）`[已实现]`

`tests/powercut_test.cpp` + `wal_io.h` 的断电模拟层。这是对「write 成功 ≠
持久，fsync 才是持久点」的端到端检验，也是对第 4.x 节全部持久化协议
（组提交 / 检查点顺序 / manifest rename / 目录 fsync / WAL-before-page）
在崩溃一致性下的整体回归。

三个注入模式共用同一份工作负载与判据（`tests/powercut_common.h`），各自只
注入一个故障维度、互补而非替代：

| 模式 | 用例 | 注入什么 | 断电点数 |
|---|---|---|---|
| 内容丢失 | `powercut_test.cpp` | 未 fsync 的写整条消失（§12.1） | 208 |
| 内容撕裂 | `torn_test.cpp` | 在途写被截断在任意字节（§12.4） | 389 |
| 目录项丢失 | `meta_test.cpp` | rename / unlink / create 未持久（§12.5） | 284 |

### 12.1 模型

- **影子页缓存**：`FAULT_INJECTOR` 构建下，`io::pwrite` 只把数据放进按路径
  键控的写序队列；`io::fsync` 才把队列真正写进文件并刷盘；`io::pread` /
  `io::file_size` 读「磁盘 + 影子」合并视图（等价 OS 页缓存的读己之写）。
  **WAL 记录写必须走 `io::pwrite`**：`SegmentManager::append` 曾用
  `::lseek + ::write` 绕过模型，导致记录写完全不进影子、断电也不丢，
  这一缺陷已于 torn 注入落地时修正（详见 §12.4 末段）。
- **断电**：模拟事件（pwrite / fsync / truncate 全局计数）到达预设编号时
  子进程 `_exit(70)`——影子丢弃，未 fsync 的数据全部丢失。扩展方向的
  truncate 同样走影子（ftruncate 的长度变更在 fsync 前不断电安全——这个
  语义不建模的话，段头未写完的崩溃残留段会被 32 个零字节顶成「坏段头」，
  S4 的重建路径失效）。
- **两进程**：断电必须发生在另一个进程里（影子在进程内存）。父进程对
  工作负载的每一个模拟事件（约 120+ 个）逐一断电，子进程以全新视角重启后
  核验。

### 12.2 判据与结果

工作负载：8 页、24 个事务（读-改-写，每 5 个里 1 个 abort）、每 6 个事务
一个检查点；意图日志（W=commit 前 / C=commit 返回 Ok，走绕过模拟层的旁路
文件）记录引擎对调用方的持久性承诺。

对每个断电点，重启后必须满足：

1. `recover()` 成功——WAL 与页文件、manifest 在崩溃后相互一致；
2. 任何页不得出现 abort 专属标记值（未提交数据泄漏 = 恢复期 Undo 失守）；
3. 最后一条意图为 C 的页必须精确等于 C 的值（**已提交数据绝不丢**）；
4. commit 在途（尾随 W）被断电的页，值只能是意向值或更早已提交值；
5. 断电落在初始检查点持久化之前时恢复显式拒绝（L10 设计内行为，此时
   意图日志必无 C 记录——WAL 连续前缀持久化的推论）。

实测（Release，2026-11-21，故障注入 ON）：**208 个断电点全部通过**，
零已提交数据丢失、零泄漏、零恢复失败。（先前记录的 251 点是 WAL 记录写
尚未接入模拟层时的数字——那时记录写不进影子、断电也不会丢，事件构成与
现在不同，不可与 208 直接比较。）

### 12.3 模型边界（解读结论必须知道）

- 元数据操作（rename / unlink / 目录项）在本节的模型中**立即持久**——本节
  证明不了目录项持久性（Windows 无 dir fsync 等价原语，见 wal_io.h 的
  平台语义说明）。目录项丢失由 §12.5 的独立模式注入；
- 默认模型**无 torn write**：一次写要么全在影子、要么不落盘；页级撕裂由
  PageTrailer CRC 检测 + doublewrite staging 修复（§12.6），段尾撕裂由段
  管理器 torn-tail 逻辑防御。撕裂本身由 §12.4 的独立模式注入，两者互补
  ——本节的结论只对「整条写丢失」成立；
- 组提交批处理时序非确定，**断电点总数与各类占比每次运行都不同**
  （同一份二进制复跑：powercut 207/208、torn 388/389 且显式损坏 34→45、
  meta 284）。下文各节的数字都是「那一次运行」的实测值，不是常量；
  跨运行只能比较**类别构成**（例如「显式损坏全部来自页撕裂、WAL 记录 0」），
  不能比较绝对条数；
- 三种模式各自只注入一个维度（内容丢失 / 内容撕裂 / 目录项丢失），**没有
  组合注入**；真实断电报告仍未覆盖（roadmap 1.5）。

### 12.4 torn-write 注入 `[已实现]`

`tests/torn_test.cpp`，与 `powercut_test.cpp` 共用 `tests/powercut_common.h`
（同一份工作负载与核验骨架，只在故障模型与判据宽严上分叉——否则两边结论
无法互相参照）。

**模型**：`power_sim_enable_torn(crash_at, seed, fixed_prefix)`。断电瞬间，
该文件未 fsync 写队列里**前面的写完整落盘、最后一条按前缀落盘**，磁盘上
留下「连续前缀 + 半条尾」。这与真实文件系统按页批量回写后的形态一致：
前面的数据刷完了，正在传的那条被截断。

前缀长度取 `[1, n-1]`——取 0 退化成「全丢」（= powercut 已有语义），取 n
退化成「全在」，两者都不构成撕裂。默认由 `(seed, 事件号)` 决定，同 seed
完全可复现；`fixed_prefix` 可钉死长度做边界扫描（落在记录头 48 字节、页
尾块 4096 的接缝上最容易骗过校验）。

**判据**：允许显式失败（段 / 清单校验失败后引擎报错拒绝恢复），
**绝不允许静默损坏**（恢复成功却读出半新半旧的值、已提交数据变回旧值、
未提交标记 AAAA 留在盘上）。撕裂注入要抓的正是后者——显式失败已被
powercut 覆盖，静默损坏没有。

**页级撕裂自 1.3 起不再豁免**（`VerifyPolicy::allow_page_corruption=false`）：
doublewrite 之后页撕裂必须被自动修复，再报 `page N is corrupt` 就是缺陷。
段头 / 清单 / 记录中部的撕裂仍然豁免——引擎拒绝启动是正确的显式失败，
与「页文件是唯一副本」不是同一件事。

**结果**（2026-11-21，doublewrite 落地后）：**473 个断电点通过**，
`recover ok 401`、`no-ckpt 71`、显式损坏 **0（页 0 / 其它 0）**、页不可读 0、
核验 3208 页、**staging 修复 633 页**；换 seed（20261121）复跑 471 点，
显式损坏 0、修复 638 页。修复计数 > 0 是「机制真的被走到了」的证据——
只看「零损坏」分不清「修好了」与「根本没测到」。

⚠️ **点数是快照，不是常量。** 同一份二进制不同次运行会给不同的点数
（2.3 落地后的复跑：469 点、修复 640 页、显式损坏 0；另一次 467 点、
修复 632 页）——工作负载的事件数取决于后台刷盘线程与写线程的实际交错，
注入层只在**发生的事件**上打点。所以判据是「显式损坏 = 0 且修复计数 > 0」，
不是「点数等于某个数」；引用点数时必须连同那次运行一起写。

**同一份二进制、`WAL_NO_DOUBLEWRITE=1` 的 A/B**：389 个断电点里
**28 个以页撕裂拒绝恢复**（`page N is corrupt: ... no valid doublewrite
image`），测试失败。这正是 1.1 时的形态（当时 34 次），差别只在注入点数量
随事件序列变化。

**页撕裂为什么曾不能恢复**：redo 是物理部分覆盖（offset + bytes），必须先
读旧页再改。页槽位 CRC 坏掉后 `fetch_page` 报
`page N is corrupt: trailer checksum mismatch`，重做无法进行。1.3 用
doublewrite 把这条路径闭合（§12.6）。

**顺带修掉的真缺陷**：`SegmentManager::append` 曾用 `::lseek + ::write`
写 WAL 记录，**绕过了 `wal::io`**。模拟层因此看不到任何记录写（`.wal`
在事件轨迹里只有 2 次 pwrite，都是段头），断电时这些记录因为已进 OS 页
缓存而不会丢——powercut 实际只验证了「进程被杀」。改为 `io::pwrite` 后
事件数 115 → 208，断电语义才真正收紧（未 fsync 的记录会丢）。

### 12.5 元数据丢失注入 `[已实现]`

`tests/meta_test.cpp`，与 `powercut_test.cpp` / `torn_test.cpp` 共用
`tests/powercut_common.h`（同一份工作负载与判据，只改**工作负载形状**与
故障模型）。

**要解决的问题**：12.1 / 12.4 的模型把 rename / unlink / 目录项变更当作
**立即持久**。这是模型的一等偏差——POSIX 上目录项要 `fsync_dir` 才持久，
Windows 上 `io::fsync_dir` 恒返回 `kUnsupported`（没有等价原语）。结果是
「引擎有没有在该刷目录的地方刷」这件事此前**零验证覆盖**：漏刷一次不会
报错，只在真实断电后表现为「清单说有的段不见了」或「rename 没生效」。

**模型**（`power_sim_enable_meta(crash_at, ignore_dir_sync)`）：

- 目录项操作统一收敛到 `io::rename_file` / `io::remove_file` / `io::open_rw`
  的新建判定。此前 manifest / seg_index / segment_manager 直接调
  `std::filesystem`，模型层完全看不见——与「WAL 记录写用 `::lseek + ::write`
  绕过模拟层」是同一类漏洞（§12.4 末段）。
- 每个操作**立即生效**（后续 open / stat / read 都看得见，等价 OS 页缓存），
  同时记入所属目录的「未持久表」；`io::fsync_dir(dir)` 才清算这张表。
- 断电瞬间按**逆序撤销**所有未持久操作：create → 文件不存在；rename →
  目标恢复旧内容、源文件仍在（`.tmp` 残留）；unlink → 文件复活
  （「删了但没持久」的真实形态）。
- 撤销前先**关闭所有已知 fd**：Windows 上仍被打开的目录项既不能删也不能
  改名（`_open` 不带 `FILE_SHARE_DELETE`），不先关就等于只覆盖了一半。
- 记账口径：`fsync_dir` 返回非 `kFailed` 即视为持久。要验证的正是「引擎
  有没有在该刷的地方刷」——那是它唯一能控制的事；平台是否兑现（Windows 上
  永远 `kUnsupported`）由 `ignore_dir_sync=true` 单独量化，不混进日常门禁。
- **严格 POSIX 口径：对文件内容 fsync 不会让它的目录项持久。** ext4 / XFS
  事实上会在 fsync 新文件时顺带提交目录项，把那个实现细节写进模型等于替
  平台开脱，「新建文件后忘了刷目录」这种真实缺口就测不出来了。

**工作负载形状**（与 powercut / torn 共用骨架，只改形状）：段容量 2 KB 强制
滚动（一次完整运行产生 13 次 CREATE / 6 次 RENAME / 6 次 UNLINK / 12 次
fsync_dir），每个检查点之后 `discard_before(durable_lsn)`——回收是唯一会
触发 unlink 与「清单 rename 覆盖已存在目标」的路径。

**结果**（2026-11-21，Release，故障注入 ON）：**284 个断电点全部通过**，
`recover ok 247`、`no-ckpt 37`、显式损坏 0、页不可读 0、核验 1976 页。
即：目录项丢失后引擎要么恢复正常（清单失效 → 全量扫描自愈；段复活 →
重写清单），要么在检查点尚未持久时显式拒绝——**没有一次静默丢失或
半新半旧**。

**测出的真缺陷（已修）**：`FilePageStore` 新建页文件后**从不刷父目录**。
`fsync(fd)` 只背书内容，不背书「这个名字存在于目录里」；目录项丢失 = 整个
页文件消失而 WAL 完好——恢复会「成功」，页却全部读成零页（短读被
`FilePageStore::read` 当成「从未写过的页」，返回零页且不报错），是**静默
丢数据**。定向 A/B（同一组 6 个断电点）：关掉这行 `fsync_dir` → 3 个点
共 32 项检查失败（`page 1 got "" want "V008"（已提交数据丢失）`）；打开 →
0 失败。

**Windows 风险量化**（`WAL_META_IGNORE_DIR_SYNC=1`，`fsync_dir` 全部视为
空操作）：14 个抽样断电点里 11 个以「no checkpoint found」拒绝恢复——目录项
一条都留不下时，清单 / 段 / 检查点会一起消失。这**不是**引擎缺陷，而是
平台能力边界，必须写成运维约束：本引擎的目录项持久性依赖 POSIX 的
`fsync(dir)`；部署在 Windows 上要接受「目录项可能丢失」，或者改用 POSIX。

**模型边界**：mkdir 不在模型内（只覆盖文件级目录项 create / rename /
unlink）；目录项丢失与数据撕裂是两个独立维度，**没有组合注入**（torn +
meta 的叠加是后续项）。

### 12.6 doublewrite：页级撕裂的根治 `[已实现]`

`include/wal/buffer_pool.h` + `src/buffer_pool.cpp`（`FilePageStore`），
roadmap 1.3。解决的正是 §12.4 末尾那条「页文件是唯一副本」的限制。

**为什么必须有它**：页文件是页面内容的唯一副本。4 KB 原位写被断电截断后，
`PageTrailer` CRC 只能**检测**（报错），不能恢复——而 redo 是物理部分覆盖，
必须先读旧页。结果是「一次断电让库打不开」：1.1 的 torn 注入里 34 个断电点
全是这条路径，1.2 又证明目录项丢失时引擎还能自愈（清单失效 → 全量扫描），
两者一对比，能让数据库**因断电而拒绝启动**的只剩页撕裂。

**协议**（每批脏页，批上限 `kDwbSlots = 64`）：

```
1. staging 写（页数据 + 32 字节槽尾块：magic "DWBS" / 页 CRC / page_id）
2. fsync                    ← 落盘点 A：此刻 staging 是完整的
3. 原位写（页数据 + PageTrailer）
4. fsync                    ← 落盘点 B：时刻 T 之后原位页可信
5. 作废本批 staging（把每个槽尾块的 magic 写 0，4 字节）+ fsync
```

**三条不变量**（任一条被破坏都是静默丢数据，评审时逐条核对）：

1. **staging 的 fsync 严格早于原位写**——否则撕裂发生时 staging 也不完整，
   等于没做。`sync()` 是唯一写盘入口，顺序写死在这一个函数里。
2. **staging 里的镜像永不旧于原位已持久内容**——每次写页都先过 staging，
   且 staging 落盘在原位写之前。所以「用 staging 覆盖原位」只会前滚到本批
   要写的版本，不可能把页回退。作废只在本批原位 fsync 之后（第 5 步），
   因此任何**仍然有效**的槽都属于一次未完成的批次。
3. **作废阶段崩溃无害**——此时原位页已持久，留下的镜像与它内容相同，
   再修一次是幂等的。

**修复时机：打开页文件时，而不是读路径上。** 撕裂只可能由断电产生，而断电
必然终结进程——「撕裂页」只存在于上一个进程留下的文件里。构造器扫一遍
staging（先读 32 字节槽尾块，校验通过才读 4 KB 数据），把有效镜像写回原位、
计数，然后全部作废并 fsync。这比「每次 read 都可能触发修复」确定性高得多，
也避免把「这份备份还算不算数」变成跨批次的时序问题。`read` 里仍保留一次
兜底扫描（`repair_from_dwb_locked`），覆盖真实磁盘上 pwrite 中途 I/O 失败
这种「没断电也撕裂」的形态。

**结果**（2026-11-21，Release，故障注入 ON）：

| 项 | 数值 |
|---|---|
| torn 全量（seed 8280593） | **473 点通过**，显式损坏 **0**，页不可读 **0**，核验 3208 页 |
| staging 修复 | **633 页**（另有「staged 但原位未写」的前滚形态） |
| torn 全量（seed 20261121） | **471 点通过**，显式损坏 0，修复 638 页 |
| A/B：`WAL_NO_DOUBLEWRITE=1` | 389 点里 **28 点页撕裂拒绝恢复**，测试失败 |
| powercut 全量 | 294 点通过，显式损坏 0，修复 379 页 |
| meta 全量 | 369 点通过，显式损坏 0，修复 362 页（目录项丢失 + doublewrite 同时生效） |
| 2.3 之后复跑（同一二进制） | torn 469 点 / 修复 640 页、powercut 288 点 / 修复 368 页、meta 365 点 / 修复 382 页——显式损坏一律 0；点数浮动的原因见 §12.4 的说明 |
| 2026-12-10 复跑 B（§7.6.4 清单边界修复**之后**，同一二进制） | torn 470 点 / 核验 3160 页 / staging 修复 602 页（open 显式拒绝 1）、powercut 287 点 / 1880 页 / 362 页、meta 366 点 / 2472 页 / 383 页；三者**静默损坏 0、页不可读 0**。点数与 A 行的差异属 §12.4 的浮动（287 vs 290 是后台刷盘与写线程交错不同），判据「显式损坏 = 0 且修复计数 > 0」全部满足——尤其 meta 的点数与核验页数与 A 行逐项相同 |
| 2026-12-10 复跑（备份 / 归档 / PITR / 在线 / 增量五个里程碑落地之后） | torn 469 点 / 核验 3152 页 / staging 修复 627 页（**open 显式拒绝 1 次**——段头或清单被撕裂后拒绝启动，属设计内行为并单独计数）、powercut 290 点 / 1904 页 / 387 页、meta 366 点 / 2472 页 / 363 页；三者**静默损坏 0、页不可读 0**。全量 44–74 分钟/套，超时预算见 §10.3 |
| buffer_pool_test | 新增 `doublewrite_repair`：手工摆出「staging 已落盘 + 原位撕裂」现场，断言打开时修好、且抹掉整个 staging 后原位页仍自足 |

**写入放大（实测，按字节）**：一次完整工作负载里页文件共写
`32×4128`（staging）+ `32×4112`（原位）+ `32×4`（作废）+ 4096（头部）
= 263,808 字节，其中原位数据 131,584 字节 → **2.0049×**。即页数据严格 2×
（尾块写了两次），作废 4 字节/页占 0.1%。roadmap 的验收线是 ≤ 2×，
按页负载算正好 2.0×，按槽位字节算超出 0.005×。

**代价**：每批 3 次 fsync（原来 1 次），页写字节 2×。`bench throughput`
里受影响的是 `cold` 组（页真的要刷盘）：`cold 16` 3 轮中位数
322/300 → 241/243 txn/s（约 −20%）；`hot` 组几乎不刷页，两版差异落在
测量噪声内（本机 spread 最高 ±123%，单轮数字不可比，roadmap 2.1 的
「极差/中位数」口径在这里必须一起读）。

**边界**：

- **槽数 = 单批上限**：一批超过 64 页就分批（每批各自 3 次 fsync）。整批
  staging 必须全部落盘才能开始原位写，所以不能像日志那样流水。
- **单实例假设**：同一进程只应有一个 `FilePageStore` 指向同一个文件
  （引擎本来就是单写者）。两个实例各自维护 pending/作废进度，会互相
  覆盖 staging。
- **`write()` 变成登记**：真正的写盘在 `sync()`。语义仍是「sync 成功 =
  已持久化」，但「write 之后析构」不再把数据留在 OS 页缓存里——那本来也
  不是持久化承诺。
- **格式 v3 不兼容 v2**，且没有迁移工具（见 §7.8.1）。
- **与 1.2 的关系**：doublewrite 不改变目录项语义；两者叠加时（meta 用例
  就是这样跑的）各自守一条防线，不会互相掩盖——meta 的 369 点全绿是在
  doublewrite 开启下取得的。
