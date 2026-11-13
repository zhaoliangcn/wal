# d:\share\wal WAL 引擎重新分析报告（第二轮）

日期：2026-11-12
范围：对照 [review-correctness.md](review-correctness.md)（第一轮审查）逐项核实工作区约 968 行未提交修复的效果；审查修复代码本身引入的新问题；Debug/Release 双配置重建跑完全部测试（**15/15 通过**）。

---

## 一、总体结论

**第一轮报告的全部 P0 问题（S1–S5）已系统性修复，S4/S6/S7 及 M 系列大部分也已修复。** 修复质量很高：锁序全局一致（`append_gate → maintenance_gate_ → pool/coordinator`）、失败路径保守取舍、注释里的不变量论证达到生产存储引擎水准。但发现 **1 个新的 P1 缺陷（abort 幂等缺口）**、**1 个需要决策的格式兼容性问题（CRC 口径更换未升版本号）**，以及一批测试覆盖缺口。

结论从第一轮的「不适合生产使用」下调为：**单写者主路径的正确性已基本闭环，距离可信主要差 abort 幂等修复、格式版本决策和回归测试固化三步。**

## 二、运行时验证

- `cmake --build build_verify --config Debug` / `Release`：均成功
- `ctest -C Debug`：15/15 通过（190s）；`ctest -C Release`：15/15 通过（90s）

## 三、第一轮问题状态

| 旧编号 | 问题 | 状态 | 说明 |
|---|---|---|---|
| S1 | ATT 无终态 → Undo 已提交事务 | ✅ 已修 | `kCommitted` 三态注册表（txn_registry.cpp:24-34）+ commit 全程持闸门（transaction.cpp:230-271）+ ATT v2 持久化 `commit_lsn`，编解码双端校验矛盾条目 |
| S2 | DPT 采样与 apply 非原子 → redo 漏页 | ✅ 已修 | `apply_change` 纳入闸门（transaction.cpp:174-211）；ATT+DPT+CHECKPOINT_BEGIN 在同一独占临界区采集（checkpoint.cpp:200-212） |
| S3 | 维护窗口假持久化 / LSN 复用 | ✅ 已修 | `accepting_` 在分配 LSN 前检查（wal_engine.cpp:92-98）；truncate/recover 持独占闸门跨全窗口；恢复期结构性拒绝写入（thread_local 凭据） |
| S4 | 半截段头按 EOF 偏移重写 | ✅ 已修 | `truncate`+`pwrite@0` 重建段头（segment_manager.cpp:506-513）；POSIX/Win32 双路径正确；确定性测试 fault_test:486、recovery_test:1108 |
| S5 | `truncate(0)` 清空整份 WAL | ✅ 已修 | 空 DPT 退到 `begin_lsn`（checkpoint.cpp:587-640）；错误传播；`WalEngine::truncate` 显式拒绝 `kNullLsn` |
| S6 | manifest 重写失败仍删段 | ✅ 已修（无测试） | 失败即中止删除（segment_manager.cpp:972-981、1059-1066）；`manifest_broken_` 降级为安全的 open 变慢 |
| S7 | redo 工作集超池容量必失败 | ⚠️ 部分修复 | 池耗尽已消除（`flush_every=capacity` 分批刷页，redo.cpp:54-96）；redo/analysis/find_last_checkpoint 仍一次性全量物化，超大 WAL 内存峰值 O(日志长度) |
| M1 | commit flush 失败后 abort 永久卡死 | ✅ 已修 | `kCommitPending` 状态机：重试只重 flush；abort 显式拒绝并指路；锁/注册表保留是文档化 fail-stop |
| M2 | 终态记录重试重复追加 | ⚠️ 部分修复 | commit 侧已修（`commit_appended_`）；**abort 侧未修（本轮新 P1）** |
| M3 | find_last_checkpoint 首个损坏检查点即失败 | ✅ 已修 | 按 LSN 序保留最后一条完整检查点（checkpoint.cpp:271-295） |
| M4 | read_range 错误路径泄漏 rfd | ✅ 已修 | FdGuard RAII（segment_manager.cpp:757-763） |
| M5 | INSERT/DELETE 语义链不闭合 | ⚠️ 半修 | `mark_dirty` 可按需载页（buffer_pool.cpp:158-167）；但等长 update 仍强制、无 INSERT/DELETE API、undo INSERT 仍 no-op、头文件仍宣传字段约定 |
| M6 | error_lsn_ 毒化所有等待者 | ✅ 已修 | 先判 durable 再判错；失败归因到 `pending_.front().lsn`（flush_coordinator.cpp:82-92、270-276） |
| M7 | 恢复期 Undo 非全局 LSN 序 | ❌ 仍在 | 仅严格 2PL 下安全；接口/文档未强制约束 |
| M8 | 无目录 fsync | ✅ 已修 | 新段/manifest rename/删段后均刷目录；Windows 返回 kUnsupported 不伪造成功（wal_io.cpp:37-63） |
| M9 | 任意 .wal 文件当成段 0 | ✅ 已修 | 逐字符校验 16 位全数字（segment_manager.cpp:120-131） |
| M10 | 历史索引起点不对齐 | ✅ 已修 | probe 记录头校验，不符回退全段扫（segment_manager.cpp:784-797） |
| L1 | CRC 双重折叠非标准 | ✅ 已修（引入兼容性问题，见 P1-2） | 标准 CRC-32C（format.cpp:8-21） |
| L2 | MSVC has_sse42 恒 true | ✅ 已修 | `__cpuid` 检测 SSE4.2（crc32c.h:95-105） |
| L3 | 段头不校验 version | ✅ 已修 | 拒绝更高版本（segment_manager.cpp:347-354） |
| L4 | 32 位截断 | ✅ 已修 | 1GB 分段读写、`_chsize_s`、file_size 恢复原偏移（wal_io.h:46-104） |
| L5 | 共享锁重入误报 | ✅ 已修 | 重入放行，仅共享→独占报不支持（lock_manager.cpp:32-47） |
| L6 | 检查点缺 commit_lsn | ✅ 已修 | ATT 25→33 字节、version=2 |
| L7 | manifest 撕裂尾部对齐 | ✅ 已修 | 追加前检测并 truncate 对齐（manifest.cpp:146-162） |
| L8 | 页级撕裂无法检测 | ❌ 仍在 | 写入端撕裂已消除（9f266ac）；短读补零、page_lsn 不持久化、页无校验和三项检测未加 |
| L9 | truncate 后未 fsync | ✅ 已修 | segment_manager.cpp:1133-1137 |
| L10 | 恢复必须有检查点，注释矛盾 | ❌ 仍在 | 实现报错（checkpoint.cpp:526-531），checkpoint.h:234 注释仍写「没有则从 1」 |
| L11 | is_data_change 只看长度 | ❌ 仍在 | 已无生产调用方，降为 API 陷阱 |

## 四、本轮新发现（按优先级）

### P1-1 abort 重试不幂等 → 可让整份 WAL 拒绝恢复
`src/transaction.cpp:342-350`：ABORT 已落盘但后续 `flush_dirty` 失败时状态仍是 `kRunning`；重试 `abort()`（含析构自动触发，transaction.cpp:56-57）会重新回滚全链并追加第二条 ABORT。恢复端把已注销事务的后续记录计入 `broken_chains`（analysis.cpp:114-123），`recover()` 只要 `broken_chains != 0` 就拒绝启动（checkpoint.cpp:491-501）。

### P1-2 磁盘格式变更未升版本号
`src/format.cpp:8-17` 把记录 CRC 换成标准 CRC-32C，但 `kFormatVersion` 仍为 1。修复前构建写出的所有记录在新代码上 `verify_record` 全部失败（torn-tail 逻辑可能静默截尾丢数据）；检查点同时 v1→v2 硬断裂。与 diff 自己新增的「版本守卫」注释自相矛盾。

### P2-1 上层恢复入口不进任何闸门
低层 `WalEngine::recover()` 已持闸门（wal_engine.cpp:250-270），但实际入口 `recover(wal, pool)`（checkpoint.cpp:437）只靠 `begin_recovery()` 拒新写入——在途 update/commit 与恢复扫描仍可并发；且 wal_engine.cpp:253-255 注释描述了不存在的调用关系。

### P2-2 核心新行为零已提交测试覆盖
kCommitPending 幂等 commit、abort 拒绝路径、`truncate(kNullLsn)` 拒绝、维护窗口 append 拒绝、manifest 失败中止删段、find_last_checkpoint 跳坏检查点、redo 工作集>容量——tests/ 无回归用例；负向用例躺在未跟踪的 tests_verify/ 目录。

### P3
- `checkpoint.cpp:602` 注释称 `SegmentManager::truncate` 拒绝 kNullLsn，实际该层无此检查。
- `AttProvider` 必须传 `snapshot_locked()` 否则同线程重入死锁——约束未写在 `checkpoint.h:138` 声明处。
- `flush_dirty` 失败时丢弃已成功轮次的 `rec_lsns`（buffer_pool.cpp:233），破坏 FlushResult 增量上报语义。
- docs/design-c++17.md 完全未同步。

## 五、修复执行记录（2026-11-13 完成）

全部修复已落地并通过 Debug/Release 全量测试（15/15 × 2，含故障注入）。要点：

| 项 | 实现 |
|---|---|
| P1-1 abort 幂等 | `kAbortPending` 状态机（transaction.h/cpp）：ABORT 只追加一次，失败后重试只重 flush + flush_dirty + 注销；commit 对 kAbortPending 显式拒绝；析构函数对 kAbortPending 尽力收尾、失败则保守保留 |
| P1-2 版本决策 | `kFormatVersion = 2`（format.h），注释写明与 v1 折叠 CRC 的硬断裂及不迁移的理由 |
| P2-1 恢复闸门 | 上层 `recover(wal,pool)` 持 `append_gate` 独占全程；取 end 快照前先排空 ring（flush next_lsn-1）；修正 wal_engine.cpp 的误导注释 |
| L8 页级撕裂检测 | `PageTrailer`（magic + 页 CRC + reserved，16 字节）+ `kPageSlotSize` 槽位布局；损坏页显式报错。**page_lsn 持久化经推演后撤销**：truncate 回绕 LSN 空间后盘上旧值会让 redo 幂等判据撒谎（静默丢页更新）——改为 `handle_lsn_rewind()` + `truncate_wal(wal,pool,lsn)` 包装（先刷脏页 → 截断 → 清理旧纪元元数据） |
| M7 全局 Undo | `undo()` 收集所有 loser 的链记录后按全局 LSN 降序交错回滚；无锁事务与已提交事务共享字节的残余约束写入 transaction.h / redo.h |
| 流式扫描 | `SegmentManager::read_range_stream` / `WalEngine::scan_stream`；analysis、redo、find_last_checkpoint、verify_txn_chains 全部改流式 |
| P3 | `SegmentManager::truncate` 拒 kNullLsn（真·最低层防线）；checkpoint.cpp 注释随之成立；AttProvider 死锁警示写入 checkpoint.h；FlushResult 部分结果语义写入 buffer_pool.h；flush_syncs 注入基建 |
| L10/L11/M5 | checkpoint.h 恢复语义注释改与实现一致；`is_data_change` 标注为启发式仅诊断用；data_record.h 明确 INSERT/DELETE 为未实现保留项 |
| P2-2 测试 | 新增：commit/abort pending 重试幂等（注入式闭环）、kCommitPending 时 abort 拒绝、truncate(0) 双层拒绝、坏检查点跳过、超池容量 redo、全局 LSN 序 Undo、页 CRC 损坏检测、页内容跨重开、流式扫描等价性、LSN 回绕（truncate_wal）回归；非致命 sync 失败注入（`FaultInjector::fail_syncs`） |
| docs | design-c++17.md 增加变更记录章节，更新 §4.1/§4.4/§5.2/§7.8.1/§7.9 与实现同步 |

**实施中发现并修复的额外问题**：

1. **FilePageStore::read 堆越界（本轮新引入，已修）**：pread 以 `kPageSlotSize`
   为长度读进只有 `kPageSize` 的缓冲，每次读已有页越界 16 字节——MSVC Debug
   CRT 在随后的 free 弹断言对话框，表现为测试「随机挂死」（cdb 抓栈定位）。
2. **稀疏洞误判损坏（本轮新引入，已修）**：pwrite 把文件稀疏扩展到所写槽位
   末尾，中间从未写过的槽位整槽为零——文件内洞不满足「尾部短读」判定，被误
   报 corrupt。修复：全零槽位按新页处理（真实页尾块必带非零 magic）。
3. **fault_test 宏守卫缺失（第一轮遗留，已修）**：`if (hung)` 路径的
   `FaultInjector::disarm_all()` 不在 `#ifdef FAULT_INJECTOR` 内，而无注入
   构建连头文件都不 include——新构建目录默认 OFF 时编译必失败。
4. **compute_truncate_lsn 的语义边界**：其返回值是「头部回收」水位（配
   discard_before），照传给 truncate 会把检查点自身删光——已在 checkpoint.h
   写明警示；truncate_wal 的回绕测试改用合法的尾部截断场景。

**遗留观瞻**（后续）：复制侧水位（shipper 集成 truncate 水位）、
redo/undo 的流式 prev_lsn 链遍历优化、torn-write 与元数据丢失注入。

**断电级验证（M8，2026-11-13 已完成）**：见 review-round2.md 附录与
docs/design-c++17.md §12——影子页缓存模拟 + 两进程逐事件断电，两轮共
251 个断电点全部通过（零已提交数据丢失、零泄漏、零恢复失败）；验证过程
中修复了模拟层自身的两个语义缺陷（ftruncate 扩展需走影子、稀疏洞全零
槽位按新页处理）与测试的一处无锁误用。M8 的「目录项持久性」部分受平台
限制（Windows 无 dir fsync），模型无法覆盖，已在文档中如实标注。

## 六、原始修复计划（存档）

1. P1-1：abort 补 `kAbortPending` + 幂等闸门（照抄 commit 侧模式）
2. P1-2：升级 `kFormatVersion = 2`，写明「旧数据不兼容」
3. P2-1：恢复入口与在途写入结构性互斥
4. P2-2：把 tests_verify/ 有价值用例搬进 tests/，补齐新防线回归
5. P3 + L10/L11/M5：注释与接口收口
6. 遗留设计项（用户确认一并修）：M7 全局 LSN 序 Undo、L8 page_lsn 持久化 + 页校验和、redo 流式扫描
7. docs/design-c++17.md 同步
