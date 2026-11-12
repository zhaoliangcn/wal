# d:\share\wal WAL 引擎正确性审查报告

审查范围：`src/`、`include/wal/`、`tests/`、`docs/design.md`、`docs/design-c++17.md`、`docs/plan-bufferpool-page-race.md`。
约束遵守：未修改 `src/`、`include/wal/`、`tests/`；未改动 `build/`、`build_fi/`；运行时验证全部在独立目录 `build_review/verify/` 内完成。

---

## 一、总体结论

**可以信任到什么程度**

- **单进程、单写者、事务串行提交、工作集不超过 BufferPool 容量、不并发执行检查点/truncate/recover 的场景**：核心机制是自洽的。组提交的「连续 LSN 前缀」协议、torn tail 截断、记录 CRC、`page_lsn` 幂等判据、`apply_bytes` 池锁内整页写入，这几处实现质量明显高于一般教学实现。
- **一旦引入并发检查点或维护窗口**：正确性不成立，且失败方式是**静默丢失已提交数据**或**假持久化**，而不是报错。
- **崩溃恢复**：有三处已运行证实的硬缺陷（半截段头二次打开失败、`truncate(0)` 清空整份 WAL、redo 工作集超过池容量必定失败），加上一处 manifest 失败路径会拒绝启动。

**结论：目前不适合生产使用；可作为设计验证/内测实现。** 设计文档（尤其 `design-c++17.md` §13.2）把若干风险描述为「已由 `finished()` 过滤解决」「结构上互斥」，代码并未兑现这些承诺——这比「已知未实现」更危险，因为调用方会据此放松防护。

**最危险的薄弱点（按危害排序）**

1. 检查点 ATT 永远不含终态事务 → 恢复期 Undo **已提交事务**（静默数据丢失）。
2. 检查点 DPT 采样与 `update` 的 `append→apply` 非原子 → redo 起点偏晚，**漏掉已提交的页改动**。
3. 维护窗口（`truncate`/`recover`/`discard`）内 `append` 仍返回 OK，随后记录被丢弃、LSN 被复用 → **假持久化**。
4. `compute_truncate_lsn` 在空 DPT 时返回 `0`，`truncate(0)` 会清空 WAL（含检查点本身）。

---

## 二、验证方法与已运行结果

独立工程：`d:\share\wal\build_review\verify\`（`CMakeLists.txt` + `verify.cpp`，`file(GLOB)` 编译 `src/*.cpp`），未触碰既有 `build/`、`build_fi/`。

| 用例 | 目的 | 实测输出 | 判定 |
|---|---|---|---|
| T1 | 4 字节半截段头后首次 open、再 open | 第一次 `first open: OK`；第二次 `segment_no in header (1) does not match filename (0)` | **缺陷证实** |
| T2 | 空闲库建检查点后 `compute_truncate_lsn` + `truncate(0)` | `compute_truncate_lsn = ok (0)`；`truncate(0): OK`；`records after truncate = 0` | **缺陷证实** |
| T3 | capacity=4 的池做 10 个不同页的 redo | `redo: buffer pool exhausted: all 4 frames are pinned or dirty (capacity=4)` | **缺陷证实** |

进程退出码 1（两个断言失败；T2 中「truncate 前记录数」断言写错为 3、实际 4，不影响主结论）。

---

## 三、严重问题（会导致静默数据丢失、假持久化或恢复不可用）

### S1【代码级证实】检查点 ATT 不含终态，恢复会把已提交事务 Undo 掉

- **位置**：[txn_registry.cpp#L6-L13](file:///d:/share/wal/src/txn_registry.cpp#L6-L13)（`add` 恒写 `kActive`）、[#L24-L27](file:///d:/share/wal/src/txn_registry.cpp#L24-L27)（`remove`）、[#L44-L50](file:///d:/share/wal/src/txn_registry.cpp#L44-L50)（`snapshot`）；[transaction.cpp#L176-L203](file:///d:/share/wal/src/transaction.cpp#L176-L203)（`commit`）；[analysis.cpp#L36-L46](file:///d:/share/wal/src/analysis.cpp#L36-L46)（`finished()` 过滤）。
- **触发条件**：
  1. 事务 T 的 `COMMIT` 记录已追加、但尚未从注册表 `remove`；
  2. 检查点在 `commit` 的 `wal.flush()`（真实 fsync，毫秒级）期间拿到 ATT 快照；
  3. `COMMIT` 的 LSN 小于 `CHECKPOINT_BEGIN` 的 LSN（因为 BEGIN 是在快照之后才追加的，这恒成立）。
- **机制**：`TxnRegistry` 只有 `kActive` 一个状态，`commit/abort` 的终态记录与 `remove` 都不在 `append_gate` 内，所以快照必然看到「status=kActive、last_lsn=最后一条 UPDATE」的 T（`commit` 不对 COMMIT 调 `touch`）。恢复时 `analyze_seeded` 的 `if (kv.second.finished()) continue;` 是死代码；增量区间 `[BEGIN+1, end)` 又扫描不到更早的 COMMIT。
- **后果**：`undo()` 从 T 的最后一条 UPDATE 起沿 `prev_lsn` 链回滚，把已提交的改动写回旧值，再追加 ABORT。调用方此前已收到 `commit()` 成功。**静默丢失已提交数据**。
- **建议修复方向**：让「COMMIT/ABORT append → flush → 从 ATT 摘除」与检查点快照互斥（例如 `commit()` 全程持 `append_gate` 共享锁，`snapshot()` 独占；代价是快照要等在途 commit 的 fsync，可以接受）。仅在 append 时把 status 改成 `kCommitted` 不够——flush 失败时会把未持久化的提交当成已提交。
- **证据等级**：代码路径确定，窗口被 fsync 拉长；尚未运行复现（T4 未执行）。

### S2【代码级证实】检查点 DPT 与 `append→apply` 非原子，redo 起点漏页

- **位置**：[transaction.cpp#L154-L169](file:///d:/share/wal/src/transaction.cpp#L154-L169)（`append_gate` 只覆盖 `append+touch`，`apply_change` 在闸门外）；[checkpoint.cpp#L156-L192（`create_checkpoint`）]（ATT/DPT 采集）；[buffer_pool.cpp#L310-L326](file:///d:/share/wal/src/buffer_pool.cpp#L310-L326)（`snapshot_dpt` 只读池锁）。
- **触发条件**：`UPDATE` 记录 LSN `L` 已 append（`L < K = CHECKPOINT_BEGIN`），但其 `apply_change` 发生在 `collect_dpt()` **之后**；随后崩溃在检查点最终的 `pool.flush_dirty()` 之前。
- **机制**：DPT 采样时该页还不变脏，所以页不在检查点 DPT；但页最终带上了 `rec_lsn = L`。恢复的 `redo_start = begin_lsn`（空/不含该页的 DPT），重放区间 `[K, end)` 不含 `L`。若该页属于一个随后提交的事务，COMMIT 会被重放跳过，而页改动永远缺失。
- **后果**：**已提交的页改动静默丢失**。`checkpoint.h` 只推导了 ATT 的因果，完全没分析 `apply` 的时序，这是设计文档未覆盖的真实缺口。
- **建议修复方向**：把 `apply_change` 纳入 `update` 的 `append_gate` 共享区（闸门覆盖 `append → touch → apply`）；并让 ATT+DPT 采集在同一个 `append_gate` 独占区内完成（`collect_dpt` 目前无闸门）。锁序需保持 `gate → pool`，与 `flush_dirty` 的 `pool → coordinator` 不冲突。
- **证据等级**：静态时序可构造，未运行复现。

### S3【代码级证实】维护窗口内仍可 append：LSN 复用与假持久化

- **位置**：[wal_engine.cpp#L98-L113](file:///d:/share/wal/src/wal_engine.cpp#L98-L113)（只有 `try_push` 失败才检查 `running()`）；[#L135-L169](file:///d:/share/wal/src/wal_engine.cpp#L135-L169)（`truncate` 的 stop→truncate→reset→start）；[#L203-L221](file:///d:/share/wal/src/wal_engine.cpp#L203-L221)（低层 `recover()` 未调用 `begin_recovery()`）；[flush_coordinator.cpp#L23-L54](file:///d:/share/wal/src/flush_coordinator.cpp#L23-L54)（`start()` 的 `drain_all` 丢弃残留并重置水位）。
- **触发条件**：某线程在 `stop_and_join()` **之前**把记录 push 进 stripe ring（`try_push` 成功，`append` 返回 `Ok(lsn)`，因为 push 成功就不检查 `running()`）；随后维护流程丢弃该条目、`allocator_.reset(file_end+1)` 复用同一 LSN；另一条记录占用该 LSN 并成功刷盘。
- **后果**：
  - 原调用方后续 `flush(lsn)` 可能返回 OK——**它的数据从未持久化**（假持久化）；
  - 或者写线程永远等一个被复用/丢失的 LSN，`flush()` 永久阻塞。
  - `truncate` 失败时引擎还会停在「写线程已停、`fd_` 已关」的状态，而 `append` 仍返回 OK，进一步放大该问题。
- **与设计不一致**：`wal_engine.h` 声称维护操作与 append「结构上互斥」，实际不互斥；低层 `recover()` 连恢复标志都不设。
- **建议修复方向**：引入 `accepting_` 状态并在分配 LSN 前检查；维护操作持 `append_gate` 独占锁跨越 stop→改状态→reset→start；`recover()` 也必须 `begin_recovery()`，否则恢复期写入会与 Undo 竞态。
- **证据等级**：代码路径确定，未运行复现。

### S4【已运行证实】半截段头按 EOF 偏移重写，段永久损坏（T1）

- **位置**：[segment_manager.cpp#L403-L406](file:///d:/share/wal/src/segment_manager.cpp#L403-L406)（`io::file_size(fd_)`）、[#L452-L461](file:///d:/share/wal/src/segment_manager.cpp#L452-L461)（`::write(fd_, &hdr, ...)` 无 `lseek`/`truncate`）；[wal_io.h#L66-L70](file:///d:/share/wal/include/wal/wal_io.h#L66-L70)（`file_size` 把文件偏移留在 EOF）。
- **触发条件**：段滚动在「创建文件」与「写段头」之间崩溃，留下 `< kSegHdrSize` 的残段；`open()` 识别为 `new_file` 后重建段头。
- **实测**：写 4 字节 `kSegmentMagic` 后第一次 `open()` 成功；进程销毁后再次 `open()` 报 `segment_no in header (1) does not match filename (0)`。段头被写在偏移 4，0 处残留的 4 字节 magic 骗过了头部校验，两次打开结果不一致。
- **后果**：该段永久不可用，WAL 无法打开（可用性故障），且首次 open 期间的写入落在错误布局上。
- **建议修复方向**：重建段头用 `io::pwrite(fd_, &hdr, sizeof(hdr), 0)`，并先 `io::truncate(fd_, kSegHdrSize)`；同时修正 `io::file_size` 保存/恢复原偏移（POSIX 与 Win32 两条实现都要改）。

### S5【已运行证实】`compute_truncate_lsn` 返回 0 → `truncate(0)` 清空整个 WAL（T2）

- **位置**：[checkpoint.cpp#L527-L555](file:///d:/share/wal/src/checkpoint.cpp#L527-L555)。
- **触发条件**：存在检查点，但检查点 DPT 为空（检查点末尾 `flush_dirty` 已清空 `rec_lsn`，这是正常状态），且没有活跃事务。
- **机制**：`relax(compute_redo_start(dpt))` 收到 `kNullLsn` 时直接忽略，而**没有像 `recover()` 那样把 `begin_lsn` 当下界**（对比 [checkpoint.cpp#L473-L478](file:///d:/share/wal/src/checkpoint.cpp#L473-L478)）。另外 `find_last_checkpoint` 失败时结果被当成「无检查点」，`limit` 保持 0。
- **实测**：`compute_truncate_lsn = ok (0)` → `truncate(0)` 成功 → 记录数 0（检查点自身也被删）。
- **后果**：调用方按接口语义「截断到安全水位」，实际**清空整份 WAL 与唯一可用的检查点**，下次恢复无从起步。
- **建议修复方向**：至少取 `min(begin_lsn, DPT min)`；`find_last_checkpoint` 返回错误时必须向上传播；无检查点时返回 Err 或 `kNullLsn`；`SegmentManager::truncate` 对 `kNullLsn` 显式拒绝。

### S6【代码级证实】manifest 重写失败被忽略后仍删段 → 重启拒绝打开

- **位置**：[segment_manager.cpp#L904](file:///d:/share/wal/src/segment_manager.cpp#L904)（`discard_before`）、[#L972](file:///d:/share/wal/src/segment_manager.cpp#L972)（`truncate`）；[#L251-L266](file:///d:/share/wal/src/segment_manager.cpp#L251-L266)（失败只置内存标志 `manifest_broken_`）；[#L169-L182](file:///d:/share/wal/src/segment_manager.cpp#L169-L182)（open 对「清单有、文件无」直接报错）。
- **触发条件**：重写 manifest 失败（磁盘满、权限、杀毒软件占用），随后段文件被删除。
- **后果**：进程内 `manifest_broken_` 掩盖了问题；重启后该标志为 false，旧清单仍列出已删除段，`open()` 返回 `segment listed in manifest is missing on disk`。一次合法的 truncate/discard 把 WAL **永久锁死**。
- **建议修复方向**：`rewrite_manifest_locked` 返回 `Status`；失败即中止删除并返回错误；`truncate`/`discard_before` 在删除前把失败视为致命。

### S7【已运行证实】redo 工作集超过池容量必定失败；运行期同源

- **位置**：[redo.cpp#L36-L81](file:///d:/share/wal/src/redo.cpp#L36-L81)（一次性 `scan` 全量物化 + 循环内从不刷页）；[buffer_pool.cpp#L82-L117](file:///d:/share/wal/src/buffer_pool.cpp#L82-L117)（脏页不可驱逐）。
- **实测**：capacity=4、10 个不同页 → `buffer pool exhausted: all 4 frames are pinned or dirty`。
- **后果**：恢复在 Analysis 之后、Undo 之前失败，引擎无法 open。默认 capacity=256，真实库的一次检查点区间涉及 >256 个不同页并不罕见。运行期同样：超过容量的不同页更新会让 `apply_change` 失败，而此时 UPDATE 已落日志，事务进入「日志有、内存页没改」的不一致态。
- **建议修复方向**：redo 分批处理并在批次间 `pool.flush_dirty(wal)`（WAL 已持久化，满足 WAL-before-page），或恢复专用池允许「先刷脏页再驱逐」；同时把「脏页不可驱逐」作为容量设计的一部分，而不是仅在错误信息里暴露。
- **补充**：`find_last_checkpoint` 也把整份日志 `scan` 进内存，大 WAL 下有 OOM 风险。

---

## 四、中等问题（在特定条件下破坏语义或让引擎不可用）

### M1【代码级证实】`commit` flush 失败后 `abort()` 永久卡死，锁与注册表项泄漏

- **位置**：[transaction.cpp#L188-L194](file:///d:/share/wal/src/transaction.cpp#L188-L194)、[#L205-L237](file:///d:/share/wal/src/transaction.cpp#L205-L237)；[redo.cpp#L117-L121](file:///d:/share/wal/src/redo.cpp#L117-L121)。
- **触发**：`COMMIT` 已 append，`flush` 失败（磁盘错误/写线程 fail-stop）。调用方随后 `abort()`。
- **后果**：`last_lsn_` 已是 COMMIT 的 LSN；`undo_transaction` 一遇到 COMMIT 就返回 `reached COMMIT/ABORT`，`abort` 失败且不释放锁、不 `remove`。事务永久不可结束，占用的行锁永久阻塞其他事务；该僵尸还会进入后续检查点的 ATT（叠加 S1）。
- **方向**：记录「COMMIT 待定」状态；abort 遇到 COMMIT 时跳过它继续回滚后续；或明确 fail-stop 并要求 reopen。

### M2【存疑】commit/abort 重试会追加重复终态记录

- **位置**：[transaction.cpp#L176-L203](file:///d:/share/wal/src/transaction.cpp#L176-L203)、[#L241-L254](file:///d:/share/wal/src/transaction.cpp#L241-L254)。
- **触发**：flush 失败后调用方重试 `commit()`/`abort()`。
- **后果**：同事务出现两条 COMMIT/ABORT，第二条的 `prev_lsn` 指向前一条终态记录。`analyze_seeded` 对「已注销事务的后续记录」可能记 `broken_chains`，`recover()` 会拒绝恢复。需运行确认 analysis 的具体分支。
- **方向**：`commit`/`abort` 做成幂等状态机，重试只重 flush、不重 append。

### M3【代码级证实，与设计文档矛盾】`find_last_checkpoint` 首个损坏检查点即失败

- **位置**：[checkpoint.cpp#L206-L235](file:///d:/share/wal/src/checkpoint.cpp#L206-L235)（注释说「早于此的完整检查点仍是合法候选，故不直接终止」，代码 `[224-228]` 直接 `return Err`）。
- **后果**：尾部有一条损坏/半写 CHECKPOINT_END 时，即使前面有完整检查点，恢复也整体失败；配合 S5 则 `compute_truncate_lsn` 吞掉该错误并返回 0 → 清库。
- **方向**：按 LSN 顺序保留「最后一条完整检查点」，只在完全没有可用检查点时失败。

### M4【代码级证实】`read_range` 错误路径泄漏 `rfd`，Windows 上阻断删除

- **位置**：[segment_manager.cpp#L686-L767](file:///d:/share/wal/src/segment_manager.cpp#L686-L767)，早退分支约 `689`、`728-729`、`733-736`、`741-743`、`754-757`、`763-766` 均未 `io::close(rfd)`。
- **后果**：Windows 不允许删除仍被打开的文件，泄漏句柄会让后续 `truncate`/`discard_before`/`reclaim` 的 `fs::remove` 失败；按那些函数的错误语义，引擎会被置为不可用。
- **方向**：RAII fd 守卫或统一 `goto cleanup`。

### M5【代码级证实】INSERT/DELETE 语义链不闭合

- **位置**：[data_record.cpp#L64-L73](file:///d:/share/wal/src/data_record.cpp#L64-L73)（强制新旧等长）；[redo.cpp#L22-L27](file:///d:/share/wal/src/redo.cpp#L22-L27)（after-image 空 → `mark_dirty`）；[buffer_pool.cpp#L158-L163](file:///d:/share/wal/src/buffer_pool.cpp#L158-L163)（`mark_dirty` 要求页已在池中）；undo INSERT 为空操作。
- **后果**：DELETE 记录（old>0、new=0）在 redo 的解码校验处就直接失败；即使绕过校验，`mark_dirty` 对未缓存页也会失败。`Transaction` 目前只写 UPDATE，故这是「格式/接口承诺了但实现不成立」的路径。
- **方向**：要么移除 INSERT/DELETE 的记录类型与注释承诺，要么实现真正的行级变长语义与页存在性处理。

### M6【代码级证实】`error_lsn_` 毒化所有等待者；失败 LSN 归因错误

- **位置**：[flush_coordinator.cpp#L82-L84](file:///d:/share/wal/src/flush_coordinator.cpp#L82-L84)（任一错误先于目标判定）、[#L261-L269](file:///d:/share/wal/src/flush_coordinator.cpp#L261-L269)（`append_failed` 时 `first_failed = written_max`）、[#L289-L298](file:///d:/share/wal/src/flush_coordinator.cpp#L289-L298)。
- **后果**：一次瞬时 fsync 失败会让「目标 LSN 早已 durable」的 `flush()` 也返回 Err，直到下一批写入成功才清除；错误信息把失败归因到已成功写入的最大 LSN。属于 API 语义错误，不是数据丢失。
- **方向**：`wait_durable` 先判断 `durable_lsn >= target` 再判断错误；`append_failed` 用 `pending_[appended].lsn`。

### M7【条件性风险】恢复期 Undo 不是全局 LSN 序

- **位置**：[redo.cpp#L166-L205](file:///d:/share/wal/src/redo.cpp#L166-L205)。
- **机制**：按事务逐个完整回滚（victim 按 `last_lsn` 降序），而不是所有事务按全局 LSN 降序交错。
- **后果**：在严格 2PL 且所有事务都经 `LockManager` 时安全；但 `Transaction` 允许不传 `locks_`，此时两个事务对同一字节的写入会让晚提交者的值被早事务的 before-image 覆盖。
- **方向**：实现全局 LSN 序的 Undo 队列，或在文档/接口层强制「无锁事务不得共享行」。

### M8【存疑，需 OS 级验证】创建段文件/重命名 manifest 后无目录 fsync

- **位置**：[manifest.cpp#L181-L186](file:///d:/share/wal/src/manifest.cpp#L181-L186)；新段创建见 [segment_manager.cpp#L393-L397](file:///d:/share/wal/src/segment_manager.cpp#L393-L397)。
- **后果**：`flush()` 返回 OK 只保证文件内容落盘，目录项（新文件名）在断电后可能不存在，导致「已提交记录所在的段消失」。NTFS 的元数据日志可能掩盖，需真实断电或故障注入验证。
- **方向**：创建文件后对父目录 fsync（Windows 上对应 `FlushFileBuffers` 目录句柄的等价手段），或在设计上明确依赖文件系统保证。

### M9【代码级证实】`open()` 把任意 20 字符 `.wal` 文件当成段 0

- **位置**：[segment_manager.cpp#L120-L123](file:///d:/share/wal/src/segment_manager.cpp#L120-L123)（`strtoull` 不校验全数字，非数字前缀得 0）。
- **后果**：目录里混入 `abcdefghijklmnop.wal` 会产生幻影段 0，触发段号重复/序列缺口或段头不匹配，导致打开失败；也可能与真实 0 号段共存造成目录污染。
- **方向**：用 `std::from_chars` 校验整串 16 位十进制数字。

### M10【存疑，需构造段验证】历史稀疏索引起点的记录对齐

- **位置**：[segment_manager.cpp#L693-L717](file:///d:/share/wal/src/segment_manager.cpp#L693-L717)（历史索引起点只按 `hist_start_off < fsize` 夹取）。
- **疑问**：索引项本身指向记录起始偏移，正常路径是对齐的；但索引文件损坏/陈旧（段被重写后索引未同步）时，起点可能落在记录中间，`pread` 读出的 magic 不匹配会走「历史段真实损坏」分支并报错。当前删除路径会同步删索引，触发面较窄，需构造陈旧索引复现。
- **方向**：读取索引项后若 `off < kSegHdrSize` 或记录头无效，回退为 `kSegHdrSize` 全段扫。

---

## 五、轻级问题与格式兼容性

- **L1 CRC 双重折叠（非标准 CRC32C，但自洽）**：[format.cpp#L24-L28](file:///d:/share/wal/src/format.cpp#L24-L28)、[#L37-L41](file:///d:/share/wal/src/format.cpp#L37-L41)、[crc32c.h#L85-L126](file:///d:/share/wal/include/wal/crc32c.h#L85-L126)。`crc32c()` 返回**已折叠**值，`Make/verify_record` 把它当作未折叠的中间状态传给 `crc32c_extend`，最后再 `^0xFFFFFFFF`。Make 与 verify 完全对称，故校验有效、检错能力不受实质影响；但它不是标准 CRC32C，`header.crc32c` 与外部工具不兼容。若要对外承诺「标准 CRC32C」，需改用 `crc32c_extend` 的未折叠初值。
- **L2 MSVC 下 `has_sse42()` 恒 true**：[crc32c.h#L66-L80](file:///d:/share/wal/include/wal/crc32c.h#L66-L80)。在不支持 SSE4.2 的 CPU（老服务器/部分屏蔽特性的虚拟机）上会执行 `_mm_crc32_*` → SIGILL。注释「MSVC 始终提供 CRC32 指令」是错的（编译器只是允许生成，CPU 未必支持）。建议改用 `__cpuid` 检测。属**存疑，需目标硬件验证**。
- **L3 段头不校验 `version`**：[segment_manager.cpp#L303-L316](file:///d:/share/wal/src/segment_manager.cpp#L303-L316) 只查 magic/CRC/segment_no。未来版本的段文件会被按当前布局解析；记录头的 `verify_record` 有版本上限检查，段头没有。
- **L4 32 位截断**：[wal_io.h#L62-L64](file:///d:/share/wal/include/wal/wal_io.h#L62-L64) `_chsize` 用 `long`（32 位）；[#L44-L52](file:///d:/share/wal/include/wal/wal_io.h#L44-L52) `_read/_write` 把 `size_t` 转 `unsigned`；[segment_manager.cpp#L578-L579](file:///d:/share/wal/src/segment_manager.cpp#L578-L579) 同样。段容量 64MB 内安全，但接口允许 >2GB 偏移/记录时会静默截断。
- **L5 共享锁重入被误报为「升级不支持」**：[lock_manager.cpp#L29-L42](file:///d:/share/wal/src/lock_manager.cpp#L29-L42)。已持 shared 再请 shared 会返回 Err，文案称 shared→exclusive。调用方若按错误重试会空转。
- **L6 检查点编码缺 `commit_lsn`**：[checkpoint.cpp#L48-L62（ATT 每条 25 字节）] 与 [checkpoint.h 的注释字段表] 不一致；`TxnState::commit_lsn` 未进入落盘/恢复。当前 `finished()` 过滤是死代码（见 S1），所以不影响；但一旦修 S1，这个字段必须一起补。
- **L7 `manifest_append` 在撕裂尾部之后按字节追加**：[manifest.cpp#L99-L133](file:///d:/share/wal/src/manifest.cpp#L99-L133)。若上次崩溃留下半个条目，新条目会写在不齐的字节偏移上，`manifest_load` 从头读时会 CRC 失败丢掉后续条目 → 回退全量扫描。安全，但缓存永久失效。
- **L8 页级撕裂无法检测**：[buffer_pool.cpp#L37-L50](file:///d:/share/wal/src/buffer_pool.cpp#L37-L50) 短读补零，`page_lsn` 不持久化、页无校验和。文档已列为后续加固；崩溃在 4KB 页写中途会得到静默的半新半旧页。
- **L9 `truncate` 后未 fsync 就宣称「截断已落盘」**：[segment_manager.cpp#L930 起的截断尾部]。`io::truncate` 只改文件长度，断电后旧尾部可能复活。属**存疑，需断电验证**；文档已部分承认。
- **L10 恢复必须有检查点**：[checkpoint.cpp#L466-L472](file:///d:/share/wal/src/checkpoint.cpp#L466-L472) 显式报错，与 [checkpoint.h 中「没有则从 1」] 的注释矛盾。行为更安全，但文档需改。
- **L11 `is_data_change` 只看 body 长度**：[data_record.cpp#L60-L62](file:///d:/share/wal/src/data_record.cpp#L60-L62)（≥24 字节即视为数据记录），对空 body 的 UPDATE/其他类型会误判。当前调用点有限，风险低。

---

## 六、与设计基准的偏差（承诺未兑现清单）

| 设计承诺 | 实现现状 | 评价 |
|---|---|---|
| `design-c++17.md` §13.2：检查点 ATT 的已结束事务由 `finished()` 过滤 | `TxnRegistry` 恒 `kActive`，`commit/abort` 的 `remove` 不在闸门内；`finished()` 过滤为死代码；测试靠手工注入 `kCommitted` 才覆盖 | **未兑现，且是 S1 静默丢数据的根因** |
| §3.2：`append_gate` 保证 UPDATE 的 `append→touch` 原子 | 只覆盖 `append→touch`，`apply_change` 在闸门外；DPT 采集无闸门 | **部分兑现，漏掉 apply，导致 S2** |
| `checkpoint.h`：DPT 必须在任何刷盘前采集，顺序保证 redo 起点正确 | 采集顺序本身正确，但未考虑并发 `apply` 的可见性 | **推导不完整** |
| `wal_engine.h`：维护操作（truncate/recover/discard）与 append 结构上互斥 | 仅靠 `running()` 且只在 push 失败时检查；低层 `recover()` 不设恢复标志 | **未兑现，导致 S3** |
| `crc32c.h`：MSVC 运行时检测 + 软件回退 | MSVC 分支无条件 `true` | **未兑现（L2）** |
| `checkpoint.h`：`compute_truncate_lsn` 以检查点 LSN 为下界 | 只用 DPT min，空 DPT 得 0；`find_last_checkpoint` 错误被吞 | **未兑现，导致 S5** |
| `truncate` 注释：清单先重写、失败不会让 WAL 打不开 | 重写失败被忽略，随后删段 | **未兑现，导致 S6** |
| `redo.h`：redo 幂等、CLR 重放 before-image | 单页幂等正确；但工作集受池容量硬限制 | **语义正确，可用性未达成（S7）** |
| `checkpoint.h`：没有检查点时「从 1」扫 | 实现直接报错 | **文档/实现不一致（L10，行为更安全）** |

---

## 七、问题汇总与修复优先级

| 优先级 | 问题 | 类型 | 证据等级 |
|---|---|---|---|
| P0 | S1 ATT 无终态 → Undo 已提交事务 | 静默丢已提交数据 | 代码级证实 |
| P0 | S2 DPT 采样与 apply 非原子 → redo 漏页 | 静默丢已提交数据 | 代码级证实 |
| P0 | S3 维护窗口假持久化 / LSN 复用 | 假持久化、永久阻塞 | 代码级证实 |
| P0 | S5 `truncate(0)` 清空 WAL | 全量数据丢失 | **运行证实** |
| P1 | S4 半截段头重写错位 | 段损坏、无法打开 | **运行证实** |
| P1 | S7 redo 工作集超容量 | 恢复不可用 | **运行证实** |
| P1 | S6 manifest 失败后删段 | 重启拒绝打开 | 代码级证实 |
| P1 | M1 commit flush 失败后 abort 卡死 | 锁泄漏、引擎退化 | 代码级证实 |
| P2 | M2、M3、M4、M5、M6、M7 | 语义/资源/可用性 | 代码级/条件性 |
| P3 | M8、M10、L1–L11 | 格式/兼容/环境相关 | 存疑或轻 |

**建议先做的六件事**：S1（闸门覆盖 commit/abort 的 append→flush→remove）→ S2（闸门覆盖 apply + ATT/DPT 同区采集）→ S3（append 显式 accepting 状态 + 维护闸门）→ S5（`compute_truncate_lsn` 纳入 `begin_lsn`、错误传播、拒绝 `kNullLsn`）→ S4（`pwrite`+`truncate` 重建段头、修 `file_size`）→ S6/S7（manifest 失败中止、redo 分批刷页）。

在 S1/S2 修复前，**任何「并发检查点 + 并发提交」的压测都不能作为正确性证据**；现有测试（如 `checkpoint_test.cpp` 手工注入 `kCommitted`）绕开了 S1 的真实路径。

---

## 八、审查边界说明

- 本次为只读审查；除 `build_review/verify/` 外未创建/修改任何源码或构建产物。
- 「已运行证实」仅指 T1/T2/T3 三个用例的可观察输出；其余为代码级推理。
- 未执行 T4（commit 与检查点竞态的端到端复现）。若需要把 S1 升级为运行证实，可在 `build_review/verify/verify.cpp` 中新增：`append(COMMIT)` → `registry.snapshot()` → `create_checkpoint(att)` → `registry.remove()` → 重启 `recover`，断言该事务的 UPDATE 是否被 Undo。
