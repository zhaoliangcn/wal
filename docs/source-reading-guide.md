# WAL 源码阅读分析指南

> 本文是**阅读路线图**，不是设计文档的复述。权威设计见 [`design-c++17.md`](design-c++17.md)，
> 本文告诉你按什么顺序读代码、每个阶段带着什么问题、读到哪里去验证。
> [`design.md`](design.md) 已废弃，请勿参考。

## 0. 这份指南怎么用

面向三类读者：第一次接触本仓库的工程师、做正确性评审的审查者、隔了半年回来重读代码的维护者。

两条阅读原则，全仓库通用：

1. **头文件先行**。本项目的头文件注释是设计决策库：不变量、失败场景、反例都写在注释里，
   `.cpp` 往往只是把注释里的决策落实。先读 `.h` 的注释，再读 `.cpp` 的实现，效率高得多。
2. **测试即规格**。测试代码规模约为实现代码的 1.7 倍，每个测试文件都对应一块行为契约。
   读不懂某个函数的语义时，去 `tests/` 里找它的用例——用例里的注释通常解释了「为什么必须是这个行为」。

每阶段给出：目标 → 读什么 → 带着什么问题 → 到哪里验证。时间估算按「每天专注 3–4 小时」。

## 1. 阅读前的准备

### 1.1 背景知识

| 主题 | 需要掌握到什么程度 |
|------|------|
| ARIES 恢复 | 理解 Analysis / Redo / Undo 三段式、ATT 与 DPT 两张表、CLR 补偿日志、page_lsn / recLSN 的作用 |
| WAL 基本原理 | WAL-before-page 不变量、组提交、持久点（fsync 返回 = 之前的数据都在） |
| 严格 2PL | 知道锁持有到事务结束意味着什么（本项目 `LockManager` 的前提） |
| C++17 约束 | 无 designated initializers（见 `WalRecord::Make` 工厂）、无 `std::span`（用 `ByteView`/`std::byte`） |

不需要事先读过 ARIES 论文原文——`design-c++17.md` §7.7–7.9 把三段式的每一步都写得很具体。

### 1.2 先把构建和测试跑通

```bash
cmake -S . -B build -DENABLE_FAULT_INJECTOR=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

故障注入默认关闭；覆盖故障路径的用例必须在注入开启的构建下跑。本地全矩阵见 `ci/run_checks.sh`
（Debug/Release × 注入 ON/OFF + ASan）。TSAN 仅 Linux；断电模拟由 Windows 与 ASan 作业覆盖。

### 1.3 文档阅读顺序

1. `README.md` —— 项目定位（单写者、串行提交、设计验证实现）与当前状态表
2. `design-c++17.md` **§二 总体架构**——重点 §2.1 数据通路与 §2.3「当前实现真正保证的不变量」
3. `roadmap.md` —— 知道哪些是已了结的、哪些是进行中的（§13「设计与实现的差异记录」也值得先扫一眼）

## 2. 项目全景

### 2.1 分层结构

```text
┌─ 门面层   WalEngine        append / flush / scan / truncate / discard_before / 恢复互斥
├─ 并发层   LsnAllocator     LSN 原子分配
│           WalRingBuffer×4   无锁 stripe ring（生产者推入）
│           FlushCoordinator  组提交写线程：收集 → 排序 → 只写连续前缀 → fsync → 唤醒
├─ 存储层   SegmentManager   段滚动 / 扫描 / 截断 / recover
│           Manifest          段目录清单（落盘元数据）
│           SegIndex          稀疏 LSN 索引（恢复读放大优化）
│           DirLock           目录独占锁（第二实例显式拒绝）
│           wal_io            平台 I/O 垫片（POSIX/Win32）+ 断电模拟层
├─ 事务与页 Transaction         先日志后页的结构化强制（运行时）
│           BufferPool        页缓存 / WAL-before-page / recLSN 捕获
│           LockManager       严格 2PL 行锁
│           DataRecord        页级变更编码（body 格式）
│           TxnRegistry       每引擎一份的活跃事务表（ATT 的运行期来源）
├─ 恢复层   analysis          ATT 重建 + prev_lsn 链校验
│           redo              Redo（幂等）/ Undo（全局 LSN 降序 + CLR）
│           checkpoint        ATT/DPT 落盘与恢复起点
├─ 维护层   retention         保留策略与四维截断
│           wal_shipper       复制消费者（水位登记）
└─ 验证层   fault_injector    故障注入 / 断电模拟挂点
            tests, tests_verify
```

### 2.2 一次 append 的数据通路

```mermaid
flowchart LR
    A["调用方<br/>append(type, txn, prev_lsn, body)"] --> B["LsnAllocator<br/>fetch_add 分配 LSN"]
    B --> C["序列化<br/>48B 记录头 + body + CRC32C"]
    C --> D["WalRingBuffer<br/>按线程选 stripe，无锁推入"]
    D --> E["FlushCoordinator 写线程<br/>drain 各 stripe → 按 LSN 排序<br/>只写连续前缀"]
    E --> F["SegmentManager<br/>段滚动 + pwrite 段文件"]
    F --> G["fsync → durable_lsn 推进<br/>唤醒 flush(lsn) 等待者"]
    G --> H["返回 OK = 持久点<br/>scan 可见、崩溃可恢复"]
```

关键点：`append` 返回的 LSN **不代表已持久化**；只有 `flush(lsn)` 返回 OK 才是持久点。
`scan` 读段文件，天然只能看到已持久化的记录。

### 2.3 模块一览（含规模）

| 文件 | 角色 | 行数 | 设计章节 | 主要测试 |
|------|------|-----:|------|------|
| `include/wal/wal_engine.h` + `src/wal_engine.cpp` | 门面 / 恢复互斥 / 维护闸门 | 126+277 | §5.1 | `smoke.cpp` |
| `wal_ring_buffer.h` | 无锁 stripe ring | 89 | §6.1–6.2 | `bgthread_test.cpp` |
| `flush_coordinator.h/.cpp` | 组提交写线程 | 94+328 | §5.3, §6.3 | `bgthread_test.cpp` |
| `lsn.h` / `lsn_allocator.h` | LSN 类型与分配 | 23+28 | §3.3–3.4 | `meta_test.cpp` |
| `format.h/.cpp` + `crc32c.h` | 磁盘格式 / CRC32C | 90+49+149 | §4 | `meta_test.cpp` |
| `segment_manager.h/.cpp` | 段管理（最大单文件） | 145+1109 | §7.1–7.6 | `seg_index_test.cpp`, `recovery_test.cpp` |
| `manifest.h/.cpp` | 段目录清单 | 57+233 | §7.1.1 | `meta_test.cpp` |
| `seg_index.h/.cpp` | 稀疏 LSN 索引 | 65+172 | §7.4 | `seg_index_test.cpp` |
| `wal_io.h/.cpp` | 平台 I/O + 断电模拟 | 860+135 | §12.1(断电) | `fault_test.cpp`, `powercut_test.cpp` |
| `dir_lock.h/.cpp` | 目录独占锁 | 33+145 | §12.1.1 | `meta_test.cpp` |
| `transaction.h/.cpp` | 事务（先日志后页） | 93+360 | §5.2, §7.10 | `transaction_test.cpp` |
| `buffer_pool.h/.cpp` | 页缓存 / WAL-before-page | 243+734 | §7.8 | `buffer_pool_test.cpp` |
| `lock_manager.h/.cpp` | 严格 2PL | 86+131 | §7.11 | `lock_test.cpp` |
| `data_record.h/.cpp` | 页变更编码 | 64+75 | §5.2 | `transaction_test.cpp` |
| `txn_registry.h/.cpp` | 运行期活跃事务表 | 83+62 | §7.10.8 | `checkpoint_test.cpp` |
| `analysis.h/.cpp` | ARIES Analysis | 68+241 | §7.7 | `analysis_test.cpp` |
| `redo.h/.cpp` | Redo / Undo / CLR | 104+451 | §7.9 | `redo_test.cpp`, `recovery_test.cpp` |
| `checkpoint.h/.cpp` | ATT/DPT 落盘 | 206+620 | §8.1 | `checkpoint_test.cpp` |
| `retention.h/.cpp` | 保留策略 | 97+236 | §8.2–8.3 | `retention_test.cpp` |
| `wal_shipper.h/.cpp` | 复制消费者 | 70+139 | §8.4 | `shipper_test.cpp` |
| `fault_injector.h/.cpp` | 故障注入挂点 | 45+56 | §10.2 | `fault_test.cpp` |
| `torn_test.cpp` / `powercut_test.cpp` / `soak_test.cpp` | 撕裂 / 断电 / 长稳 | — | §10.7, §12 | 各自 |

## 3. 六阶段阅读路径

### 阶段 0：约定与错误模型（约半天）

**读**：`result.h`、`lsn.h`、`byte_view.h`、`dir_lock.h`。

**问题**：
- `Status` / `Result<T>` 如何区分「失败但可继续」与「失败必须中止」？
- LSN 与文件偏移是什么关系？（注意 `lsn.h` 的注释：**LSN 是记录序号，不能反推文件偏移**；
  `segment_no()` 只是粗略辅助估算，真正的段边界来自 `SegmentManager` 的段目录）
- 为什么同一目录第二个 `WalEngine` 必须被显式拒绝而不是共享？

**验证**：`design-c++17.md` §三（基础类型）、§12.1.1（目录独占锁）。

### 阶段 1：磁盘格式（约半天）

**读**：`format.h` / `format.cpp`、`crc32c.h`。

**问题**：
- 48 字节记录头每个字段的作用？CRC 覆盖范围为什么是 `offsetof(crc32c) == 40`
  之前的字节 + body（排除 crc32c 自身与 padding，避免自指）？
- `kFormatVersion = 2` 为什么对 v1 **有意硬断裂**？答案在注释里：放松读路径去「兼容」两种
  CRC 口径会让真正的位翻转损坏漏检。类似地，读路径拒绝**更高**版本，防旧二进制误读未来格式。
- `BlockHeader` 存在于格式定义但标记 [未实现]（§4.3）——别把它当成已生效的机制。

**验证**：`meta_test.cpp`；设计 §4。

### 阶段 2：写入路径（约 1–2 天，本项目并发的核心）

**读**：`wal_engine.h/.cpp` → `lsn_allocator.h` → `wal_ring_buffer.h` → `flush_coordinator.h/.cpp`。

**问题**（按数据流顺序）：
1. `append()` 里「分配 LSN → 序列化 → 推入 stripe」为什么持 `maintenance_gate_` 共享锁？
   看 `wal_engine.h` 中假持久化的注释：没有它时，维护窗口会把已 push 的 ring 残留丢弃并
   `allocator_.reset(file_end+1)` **复用同一个 LSN**，调用方 `flush` 可能误报 OK。
2. stripe 如何按线程选择？为什么是 4 个 stripe × 1024 槽？
3. 写线程为什么**只能写连续前缀**？（`flush_coordinator.h` 中 `next_expected_lsn_` 的注释：
   drain 遇未发布槽位即 break，会留下空洞——LSN 6 已发布而 5 未发布——所以只能写连续前缀，
   剩余留在 `pending_` 等空洞填平；空洞等待有自旋上限，超限显式报错而不是让 flush 永久挂死。）
4. `durable_lsn` 什么时候推进？`flush(lsn)` 的等待者如何被唤醒、写失败如何上报？
5. 恢复模式互斥（`begin_recovery` / `RecoveryWriterScope`）：`wal_engine.h` 里那条「恢复把
   已提交事务改回去」的静默损坏推演，值得逐句读懂——这是本仓库防御哲学的代表性样本。
   注意 `RecoveryWriterScope` 为什么必须是**线程局部**而不是计数器。

**验证**：`bgthread_test.cpp`；设计 §5.1、§5.3、§6、§7.10.9（append_gate 临界区边界：锁内不做 I/O）。

### 阶段 3：段管理与 I/O（约 2 天）

**读**：`segment_manager.h/.cpp`（最大的单文件，1109 行）→ `manifest.h/.cpp` → `seg_index.h/.cpp` → `wal_io.h`（860 行，header-only）。

**问题**：
- 段按**字节容量**滚动，段头记录 `start_lsn`——为什么段边界与 LSN 无关？
- 段目录清单（manifest）落盘了什么？段滚动中途崩溃留下的**空段**如何处理（§7.6.1）？
- 扫描时如何区分 **torn write**（段尾半条记录，可截断）与**真实损坏**（中部坏记录，必须报错）？（§7.2）
- `read_range` 为什么段缺失与损坏都必须报错、绝不返回残缺结果？（§7.3）
- 稀疏 LSN 索引解决什么问题？（恢复的读放大；README 提到 Undo 链窗口预读把 1024 条链的
  pread 从 2064 降到 5）
- `truncate`（删尾部，LSN 空间回绕）与 `discard_before`（删头部整段）方向相反——
  为什么 truncate 必须停写线程并回退分配器？（§7.6.3）
- `wal_io.h` 三层结构：平台原语（`*_raw`）→ 断电模拟层（仅 FAULT_INJECTOR 构建）→ 公共入口。
  注意 MSVC 无 `pread/pwrite` 的模拟实现，以及 `_read` 长度参数 32 位截断的防御。

**验证**：`seg_index_test.cpp`、`recovery_test.cpp`、`meta_test.cpp`；设计 §7.1–7.6、§12（断电）。

### 阶段 4：事务与页（约 2 天）

**读**：`data_record.h` → `buffer_pool.h/.cpp` → `lock_manager.h/.cpp` → `txn_registry.h/.cpp` → `transaction.h/.cpp`。

**问题**：
- `Transaction` 的存在理由是什么？（`transaction.h` 开头注释：把 WAL-before-page 从
  「约定」变成「结构」——所有更新必须经 `update()`，调用方没有别的路径能先改页后写日志。）
- `update()` 为什么要求 old/new **等长**？（Undo 是字节区间拷贝；变长需要额外的区间截断元数据。）
- `TxnRunState` 的 `kCommitPending` / `kAbortPending` 为什么**不能重走回滚**？
  （COMMIT 已 append 后再写 CLR，Analysis 会看到「已注销事务的后续记录」而拒绝恢复；
  唯一安全动作是重试 flush 或按 fail-stop 处理。commit 的幂等重试靠 `commit_appended_`。）
- 无锁事务（不传 `LockManager`）在并发下会发生什么？为什么这是**无法自动修复**的
  （恢复期 Undo 按全局降序只能一致地减掉 loser 之间的重叠，救不了 loser 覆盖 winner）？
- `BufferPool` 的锁纪律不变量：`Page::data` 与 `page_lsn` 的所有访问必须在 `mutex_` 内，
  `fetch_page` 返回的指针**只读**。违反的后果是「半新半旧的撕裂页写进磁盘」，且恢复修不回来。
- `flush_dirty` 如何**结构性强制** WAL-before-page？`rec_lsn` 在哪里捕获、供谁使用？
- 事务内多次 `update` 为什么必须按 `(page, offset)` 升序？

**验证**：`transaction_test.cpp`、`buffer_pool_test.cpp`、`lock_test.cpp`；设计 §5.2、§7.8、§7.10、§7.11。

### 阶段 5：恢复链（约 2–3 天，重头戏）

**读**（严格按此顺序）：`analysis.h/.cpp` → `redo.h/.cpp` → `checkpoint.h/.cpp`。

**Analysis**：
- ATT 如何从日志增量重建？`analyze_seeded` 的种子来自检查点——为什么「BEGIN 不在扫描区间内」
  在**有种子**时是正常情况、无种子时才计 `broken_chains`？
- `AnalysisResult.scan_error` 为什么必须显式检查？（scan 失败时返回的 ATT 只有种子缺增量，
  不检查就拿残缺 ATT 继续 Undo，会把检查点之后才提交的事务也回滚掉。）
- 恢复路径为什么必须用 `scan_stream` 而不是 `scan`？（全量物化是 OOM 风险。）

**Redo / Undo**：
- Redo 幂等性靠什么保证？（`page_lsn >= rec.lsn` 即跳过。）
- CLR 重放的是 **before-image**（回滚动作本身），不是 after-image——ARIES 最易错的一处。
- 回滚时推进 page_lsn 用的是**新写 CLR 的 LSN**，不是原记录 LSN——用错了会发生什么？
  （`redo.h` `apply_change` 注释：后续 Redo 重放到该 CLR 时会因 `page_lsn < clr.lsn`
  把已回滚的改动再应用一遍。）
- `undo_change` 为什么必须「校验 → 写 CLR → 应用 before-image」这个顺序？
  校验在 CLR 前：先写 CLR 再发现不符，这条 CLR 会永久留在日志里，下次恢复无条件重放
  （redo 不校验，它假设日志是历史事实）——「报了错却照样损坏」。应用在 CLR 后：
  page_lsn = CLR 的 LSN，flush_dirty 会先把 CLR 刷持久再写页。
- Undo 前置校验的判据为什么是「页当前值 == 原记录 **after-image**」，而不是 before-image？
  （同一事务两次改同一段 X→Y→Z，降序回滚 Z 时页上是 Z 而 before-image 是 Y——
  拿 before-image 判会把正确的回滚判成损坏。）
- `undo_transaction` 的 `skip_past_clr` 两种取值对应哪两个调用场景，为什么这个区别
  「不是可选优化」？（恢复期要接着崩溃前半截回滚做完；运行时 abort 跳转会重复回滚。）

**Checkpoint**：
- 检查点解决什么恢复正确性问题？（DPT 只在内存，跨重启无法重建 redo 起点。）
- CHECKPOINT_END body 的布局（'CKP1' / version 2 / ATT 条目 33 字节含 commit_lsn / DPT 16 字节）。
- ATT 按 `txn_id`、DPT 按 `page_id` 排序序列化——为什么确定性序列化是硬要求？
  （同样的状态必须序列化成同样的字节，否则 CRC 与幂等性无从谈起。）
- 「active 却带非空 commit_lsn」的条目为什么自相矛盾、必须拒绝恢复？
- `truncate_wal(wal, pool, lsn)`（截断后清理页元数据）为什么必须先刷脏页？

**验证**：`analysis_test.cpp`、`redo_test.cpp`、`recovery_test.cpp`、`checkpoint_test.cpp`；
设计 §7.7–7.9、§8.1。

### 阶段 6：检查点之后的维护与验证体系（约 2 天）

**读**：`retention.h/.cpp` → `wal_shipper.h/.cpp` → 快速过 `fault_injector.h/.cpp` 与 `wal_io.h` 断电模拟层 → 测试全景。

- 四维截断是哪四个维度？（§8.2）
- shipper 目前提供到什么程度？（README：备份侧只有水位登记接口；归档工具未实现。）
- 断电模拟的模型与边界（§12.1–12.3：两进程逐事件断电、三种注入模式；解读结论必须知道模型边界）。
- doublewrite 页级自愈如何根治页撕裂？（§12.6；`WAL_NO_DOUBLEWRITE` 开关用于对比。）
- 长稳压测的判据是什么？（§10.7：4 写线程 + 周期检查点 + 周期回收 + shipper。）
- §13「设计与实现的差异记录」通读一遍——13.1 待办、13.2 未根治的风险、13.3 有意偏离、
  13.4 已修复缺陷归档，这四小节合起来就是「当前代码的真实边界」。

**验证**：`retention_test.cpp`、`shipper_test.cpp`、`fault_test.cpp`、`torn_test.cpp`、
`powercut_test.cpp`、`soak_test.cpp`；`tests_verify/` 的定向取证程序。

## 4. 四条贯穿主线

读任何文件时都带着这四条，代码里几乎每个「奇怪」的设计都能落到其中一条上：

1. **显式失败哲学**。损坏、缺失、链断裂一律显式失败，绝不返回残缺结果或静默补零
   （撕裂页补零 = 把撕裂页当新页，已提交数据从此不可见）。读代码时问：这条失败路径
   失败之后，系统处于什么状态？还能安全 open 吗？
2. **持久点语义**。`append` 成功 ≠ 持久化；`flush(lsn)` OK = 持久点；`scan` 只见已持久化记录；
   页刷盘必须 `page_lsn <= durable_lsn`（WAL-before-page）。
3. **LSN 的语义纪律**。LSN 是记录序号不是偏移；page_lsn 推进用的 LSN 必须是「将写入日志的
   那条动作」的 LSN（正向 = 原记录，回滚 = CLR）；恢复判定活跃性的窗口与写入互斥
   （否则假持久化 / 把已提交事务改回去）。
4. **并发与锁序**。锁序 `append_gate` → `maintenance_gate_`；append_gate 临界区内不做 I/O
   （在锁内 fsync 会饿死检查点，长稳压测实测 13.5 秒）；页内容变更只走 `apply_bytes`；
   恢复期写入结构性拒绝。

## 5. 高频易误解点

| 易误解 | 实际情况 | 出处 |
|------|------|------|
| `append` 返回 OK = 数据已持久 | 只是推入 ring；`flush(lsn)` OK 才是持久点 | `wal_engine.h` |
| `scan` 能看到刚 append 的记录 | scan 读段文件，只见已持久化记录；遍历 prev_lsn 链前必须先 flush 到链尾 | `redo.h` 开头 |
| `TxnRunState` 与 `TxnStatus` 是一回事 | 前者是运行时事务对象生命周期，后者是恢复期从日志推导的状态，刻意分开 | `transaction.h` / `analysis.h` |
| Undo 校验判据是 before-image | 是 **after-image**（页当前值应等于待回滚记录写入后的值） | `redo.h` UndoVerify 注释 |
| CLR 重放 after-image | 重放 **before-image**（回滚动作本身） | `redo.h` `redo()` 注释 |
| 崩溃后所有活跃事务都要 Undo | kCommitted 的 loser（COMMIT 已持久）只 Redo 不 Undo | ARIES 语义 + `analysis.h` |
| `kCommitPending` 可以 abort 兜底 | 绝不能重走回滚（再写 CLR 会让 Analysis 拒绝恢复）；只能重试 flush | `transaction.h` |
| v1 格式可以兼容读 | 有意硬断裂；兼容两种 CRC 口径会让位翻转漏检 | `format.h` |
| `BlockHeader` 已生效 | [未实现]，仅格式定义占位 | `format.h` + §4.3 |
| `TxnRegistry` 是进程全局 | 每引擎一份；全局表会把引擎 B 的事务写进 A 的 ATT，还会泄漏僵尸事务 | `wal_engine.h` |
| 检查点 ATT 记录所有事务 | 只记**快照时刻仍未结束**的事务；active 带非空 commit_lsn 即自相矛盾、拒绝恢复 | `checkpoint.h` |
| Undo 是逐个事务回滚完再下一个 | 所有 loser 按全局 LSN 降序**交错**回滚，否则时序被压扁留下中间值 | `redo.h` `undo()` 注释 |
| 段边界可以由 LSN 算出 | LSN 是记录序号；段边界由累计字节数决定，查段目录 | `lsn.h` |

## 6. 实验与取证手段

- **构建矩阵**：`ci/run_checks.sh`（全矩阵）/ `ci/run_checks.sh fast`（Debug × 注入 ON + ASan）。
- **故障注入**：`-DENABLE_FAULT_INJECTOR=ON`，挂点在 `wal_io` 断电模拟层；
  `powercut_test.cpp` 是两进程逐事件断电（注入点统计见 README / §12）。
- **行为开关**（环境变量，均为取证 / 测量用途，不是运行时可随意翻转的配置）：
  - `WAL_UNDO_VERIFY=strict|warn|off` —— Undo 前置校验策略（默认 strict）
  - `WAL_NO_DOUBLEWRITE` —— 关闭 doublewrite 对比基线
  - `WAL_DIAG_NO_MAINT_GATE=1` —— 量化 append 热路径锁开销（仅单线程测量场景安全，§11.4）
- **定向取证**：`tests_verify/verify_round1.cpp`、`verify_extra.cpp` 是针对修复的独立取证程序，
  评审修复时先看这里。
- **读测试的建议**：每个测试文件开头通常说明它守的是哪条不变量；`powercut_common.h`、
  `soak_verdict.h` 是两个大型测试的判据定义，先读判据再读用例。

## 7. 读完之后

- 把 §2.3 的表当 checklist 回头核对：每个模块你是否能说出「它防住的是哪一类静默损坏」？
- 对照 §13.2「未根治的正确性风险」与 §10.6「未覆盖」，明确当前实现的真实边界——
  这也决定了改动代码时哪些地方必须保持显式失败、哪些地方尚有缺口。
- 动手改代码前，重读对应模块的**头文件注释**与设计章节；本仓库的惯例是：行为变化先更新
  `design-c++17.md` 变更记录，再改代码与测试。
