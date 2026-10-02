---
name: wal-dev
description: WAL 引擎开发规范。在编写或修改 WAL 引擎相关代码（日志、LSN、恢复、检查点、段管理、并发路径）时使用，强制遵守 design-c++17.md 中的核心不变量。
user_invocable: false
---

# WAL 引擎开发规范

编写任何 WAL 引擎代码前，先阅读 `docs/design-c++17.md`（`docs/design.md` 已废弃）。
该文档逐节标注了 `[已实现]` 与 `[未实现]`——**不要假定未实现的功能可用**：
事务层 / buffer pool、ARIES Redo/Undo、DPT、检查点、复制、归档、监控指标
均不存在（Analysis 已实现，见 `src/analysis.cpp`）。

语言标准为 **C++17**（不要使用 C++20 特性：`std::span`、指定初始化器 `.field=`、concepts、ranges 等）。

## 核心不变量（违反即 bug）

1. 事务提交返回前，commit record 必须已持久化（fsync 完成）。
2. WAL-before-page：数据页刷盘前，对应 WAL 必须已持久化 —— `page.pageLSN ≤ wal.durable_lsn`。
3. LSN 全局单调递增，段文件内记录必须严格按 LSN 递增排列。**排序只保证批次内有序** —— `drain()` 遇未发布槽位即 break，会在 stripe 内留下空洞（LSN 6 已发布而 LSN 5 未发布）。写线程必须维护 `next_expected_lsn_`，**只写从它开始的连续前缀**，其余留在 `pending_` 中等待空洞填平。
   这一条同时保证了 `durable_lsn_` 恒为连续已落盘前缀的末尾——LSN 6 能落盘就意味着 LSN 5 已落盘，因此 `flush(较小LSN)` 不可能误报成功。改动此处必须让 `test_durable_lsn_has_no_gaps` 与 `test_lsn_monotonic_in_file` 同时通过。
4. 恢复必须幂等，可重复执行；Redo 前检查 `page->page_lsn() < rec.lsn`。
5. WAL 截断必须取四者最小值：checkpoint redo_lsn、min active txn first_lsn、min replication confirmed_lsn、backup required_lsn。
6. 中间 CRC 损坏视为硬件故障拒绝启动；仅尾部损坏可截断到最后有效 LSN。段文件缺失必须报错，**不得静默跳过返回残缺结果**。
7. 段目录一致性：段号连续、段间 LSN 范围不交叠、段头 `segment_no` 与文件名一致——任一不符即拒绝启动。段边界由**字节容量**决定，与 LSN 无关（LSN 是记录序号，不能反推文件偏移）。
8. 段目录条目必须按 `seg_no` 定位（`index_of_segment_locked`），**不能**用 `current_index_locked()`——后者按 `current_seg_` 查找，而切换完成前它仍是「上一段」，`open()` 首次进入时是默认值 0，会写错条目。
9. 段目录清单（`wal_manifest.bin`）是**缓存不是真相**：损坏/缺失/与目录不符时静默回退全量扫描；但「清单说有、文件却不在」是数据缺失，必须拒绝启动。追加顺序必须是 fsync(段) → 追加清单 → fsync(清单) → 建新段。
10. `open()` 与 `recover()` **都必须**从 `file_end_lsn_ + 1` 重置 LSN 分配器。写线程的 `next_expected_lsn_` 取自 `file_end_lsn_`，若分配器仍从 1 开始，写线程会死等一个永不出现的 LSN，ring 填满后 `append()` 永久挂起。
11. `truncate()` 保留的是**边界段**（第一个 `last_lsn >= lsn` 的段），不是当前段。保留当前段会在它与边界段之间留下无法填补的段号缺口，`open()` 的连续性校验随即失败，引擎永久拒绝启动。
12. 读路径（`read_range`）遇到校验失败必须报错，不得 `break` 后返回残缺结果。只有**当前段**的尾部允许 torn write；历史段已 fsync，任何一条读不出来都是真实损坏。
13. **同一时刻只能有一个 `WalEngine` 指向同一目录**。该约束由 `DirLock`（进程内注册表 + OS advisory lock）在 `SegmentManager::open()` 时强制，第二个引擎会被明确拒绝。两层缺一不可：POSIX 记录锁按进程而非 fd 生效，同进程内两个 fd 各自都能「加锁成功」。
    Windows 实现注意：`_open()` 返回的是 CRT fd，不是 Win32 `HANDLE`，必须用 `_get_osfhandle` 转换，否则 `LockFileEx` 拿到无效句柄、表现为「永远加锁失败」。
14. **恢复不得臆造状态**：事务的第一条可见记录不是 BEGIN 时（Analysis 从检查点 LSN 起扫），必须计入 `broken_chains` 并跳过。**绝不能**用 `operator[]` 凭空造出 `first_lsn = kNullLsn` 的事务——Undo 会从 0 起步，等于什么都不回滚。这是静默丢未提交数据。
15. **DPT 不可近似替代**：脏页表的 `rec_lsn` 必须来自 buffer pool 刷页时写回的 needs-redo 标记（`begin_checkpoint` 与 `end_checkpoint` 之间）。用「页首次被修改的 LSN」之类的近似会让 `redo_start_lsn` 偏小（浪费 I/O）或偏大（漏 redo 直接丢数据）。宁可显式留空。
16. **Undo 起点取 max-recLSN**：是所有活跃事务 `last_lsn` 的**最大值**，不是最小值。
17. **WAL-before-page 靠结构强制，不靠约定**：`BufferPool::flush_dirty` 在写任何页之前先 `wal.flush(max page_lsn)`，失败则零页写入。调用方因此**必须先写日志再 `mark_dirty`**——若 `page_lsn` 指向不存在的日志记录，`flush` 会永久等待。这是规则的正确推论，不是缺陷。
18. **recLSN 必须在首次变脏时捕获**，不能等到刷盘前。否则 DPT 漏掉该页，恢复会跳过它。`page_lsn` 则取单调最大值。
19. **驱逐只允许干净的未 pin 页**：驱逐脏页 = 丢数据，驱逐被 pin 的页 = 破坏调用方持有的指针。两者都不满足时返回错误，**不要等待**——等待会把容量问题变成难以诊断的挂起。
20. **公开访问器在未 `open()` 时也必须安全**：`durable_lsn()` 曾直接解引用空 `coordinator_` 导致段错误。
21. **CLR 重放必须用 before-image**：CLR 记录的是「已完成的回滚动作」，重放它等于执行那个回滚。写成 after-image 会把已撤销的修改重新应用回去。
22. **Undo 时 `page_lsn` 必须是 CLR 的 LSN，不是原记录的 LSN**：设成原记录 LSN 会让后续 Redo 重放到那条 CLR 时因 `page_lsn < clr.lsn` 而把刚撤销的改动又应用一遍——undo 被静默反转。
23. **CLR 必须先写日志、再改页**：于是 `page_lsn == clr_lsn`，`flush_dirty` 会把 WAL 刷到 CLR 位置才写页，CLR 的持久化由此被 WAL-before-page 自动保证。顺序反了会给 CLR 造出一个它本不该有的漏洞。
24. **`write()` 返回 ≠ 已持久化**：`PageStore` 必须有独立的 `sync()`。flush_dirty 要「写全部页 → sync → 才统一标干净」；sync 失败则全部保持脏页。没有 sync 就标干净，会把「干净」退化成「已交给内核」，恢复时当成无需 redo，静默丢数据。
25. **flush_dirty 释放锁后必须复核**：采集脏页后释放锁去刷 WAL，期间别的线程可能把 `page_lsn` 推高。重新加锁后要逐页复核 `page_lsn <= durable_lsn`，否则 WAL-before-page 恰好在「结构性强制」的函数内部被违反——比不做强制更糟。
26. **UPDATE 的 before/after-image 必须等长**：Undo 是字节区间拷贝，无法缩短区间。实测 `old="keep"(4) → new="dirty"(5)` 回滚得到 `keepy`。格式允许长度不同，但必须在 redo/undo 入口显式拒绝，不留到恢复时产生残留字节。
27. **链上的非数据记录（BEGIN / CHECKPOINT）body 为空**：Undo 遍历 `prev_lsn` 链时不能无差别 `decode_data_change`——那会把正常记录误判为损坏记录而报错。
28. **页越界必须先 unpin 再返回错误**：漏掉会永久占住页帧，最终表现为莫名其妙的「buffer pool exhausted」。
29. **`scan()` 只看得到已持久化的记录**：它读段文件，而 `append()` 只推进 ring buffer。沿 `prev_lsn` 链遍历前必须先 `flush` 到链尾，否则会得到 `record missing at lsn N`——一条刚写下的记录对自己的遍历不可见。
30. **commit 返回前 COMMIT 必须已 fsync**：少这一行，「提交成功」就是谎言。调用方拿到成功就必须能在崩溃后看到这次提交。
31. **ABORT 必须显式 flush**：`flush_dirty` 只保证 WAL 刷到 `max page_lsn`（各 CLR 的 LSN），而 ABORT 追加在所有 CLR 之后，LSN 更大，**不会被覆盖**。同理，析构未提交事务必须回滚——否则残留改动会被某个无关的 `flush_dirty` 刷盘，把「放弃」变成「提交」。
32. **链校验必须把 CLR 排除在外**：CLR 的 `prev_lsn` 复用为 `undo_next_lsn`，不是「上一条日志的 LSN」。曾因漏掉这一豁免导致 CLR 被判链断裂 → `chain_broken` 置位 → 紧随的 ABORT 被跳过 → 事务永远留在 ATT → 恢复时反复回滚。ABORT 的 `prev_lsn` 也必须指向最后一条 CLR，而非回滚前的 `last_lsn`。
33. **运行时 abort 与恢复期 Undo 必须是同一份实现**，但要显式区分 `skip_past_clr`：恢复期 `true`（可能有半截回滚要接着做），运行时 `false`（链上 CLR 都是本次写的，跳转会把正确旧值覆盖成更旧的旧值）。写成两份实现迟早各自漂移。
34. **「没有 X」不是错误**：不要用 `Err("")` 表示「找不到检查点」——`Result::ok()` 的实现是 `error_.empty()`，所以 `Err("")` 与 `Ok(...)` 无法区分（本项目已踩过）。用独立的 `bool* found` 输出参数。真正该报错的情况（检查点**损坏**）必须 error 非空：把它当「没有检查点」会让调用方以为恢复是干净的。
35. **检查点顺序不可调换**：先采集 DPT → 写 `CHECKPOINT_END` → **持久化它** → 最后才刷页。`flush_dirty` 会清掉 `rec_lsn`，所以采集必须早于刷盘；`END` 未持久化就刷页，重启后 redo 起点会算错。
36. **检查点编码必须确定性**：ATT 按 `txn_id`、DPT 按 `page_id` 排序。否则同一状态会因 `unordered_map` 遍历顺序编码出不同字节，「同一个检查点」失去唯一定义。
37. **链断裂时拒绝恢复，不猜测**：日志不完整时不知道该从哪条记录开始回滚，Undo 会漏掉或错回滚。继续恢复等于在猜测状态——宁可失败，让调用方决定。
38. **恢复起点是 `begin_lsn + 1`，不是 `END + 1`**：`create_checkpoint` 返回 `END` 的 LSN，但 Analysis 从 `CHECKPOINT_BEGIN` 之后开始，两者差 1。断言不能拿 `END` 的 LSN 推算起点。
39. **锁是正确性前提，不是性能优化**：无锁时事务 A 的 abort 会把它的 before-image 写回，**覆盖掉事务 B 已提交的改动**。静默数据损坏，无错误信号，redo/undo 的幂等性也救不了。防线在**冲突的 update 当场被拒**，不在 abort 时补救。
40. **取锁必须在写日志之前**：日志已写而取锁失败，会留下「以为自己改过某页」的日志，Undo 据此覆盖别人的数据——一次失败的 update 变成数据损坏。取锁失败必须完全不做任何更新。
41. **锁持有到事务结束（严格 2PL）**：abort 之前释放会让别的事务看到正在被回滚的中间状态；commit 之前释放更糟——commit 的 fsync 可能失败，此时事务状态不确定。
42. **锁的判定顺序有意义**：重入 → 冲突 → 定序。重入请求天然「排在自己后面」，放在定序之后会被误报成死锁风险。冲突优先上报是因为它可操作，定序只是预防性提示。
43. **半支持比不支持更危险**：共享→独占锁升级若做一半，调用方会以为升级成功。显式拒绝。
44. **缓存类结构坏了只能回退，绝不能报错**：段清单与稀疏索引都能从段文件重建，所以它们的任何问题（缺失 / 损坏 / 版本不符 / 越界）都只许退化为全扫描。一个可重建的缓存损坏就让恢复直接不可用，是本末倒置。
45. **索引偏移只属于它所在的那一段**：跨段范围读时只有第一个相交的历史段能用索引前移起点，后面的段必须各自从段首开始。把一段的偏移套用到别的段文件上，会 seek 到记录中间，报出 `record magic mismatch` 这种看似数据损坏、实为用错索引的错误。
46. **truncate 必须让索引失效**：截断改变了边界段内后续记录的偏移，边车随即指向已删除的区域。
47. **性能优化必须可观测**：索引是性能改进，禁用它不改变任何返回值，正确性测试全都发现不了。必须有读放大之类的统计；而统计必须打在「**真正使用**索引偏移」的位置，不是「找到索引」的位置——后者会把「算出偏移但没用它」也算作命中。这个错误连续踩了两次。
48. **性能测试的参数必须让优化有意义**：用 16KB 段 + 256 条 stride 时每段只有 1 条索引项，索引等于不存在，测了也白测。段容量必须远大于 stride × 单条记录大小。
49. **redo 起点必须以检查点为下界**：`redo_start = (DPT 为空) ? CHECKPOINT_BEGIN : min(DPT, CHECKPOINT_BEGIN)`。只写 `min(DPT)` 时，空 DPT 得到 `kNullLsn`，`redo()` 变 no-op，「检查点之后提交但页未刷盘」的事务被**静默丢弃**——已提交数据丢失。
50. **但不能写成 `std::min(begin_lsn, min(DPT))`**：`kNullLsn == 0` 是最小值，空 DPT 时该式仍得 0。空 DPT 必须**单独**取检查点自身的 LSN（这个错误真的发生过一次）。
51. **CV worker 回环时 `lk` 必须仍持有 mutex**：`while` 循环末尾不要再 `lock.unlock()`。否则下一轮 `cv_.wait_for(lock, ...)` 必须**重新加锁**——这个「解锁后由 wait_for 重新加锁」的组合在本机 MSVC STL 上稳定 `0xC0000409`。实测 cl 14.38 `/O2 /MD`、`/Od /MD`、`/Od /MT`、clang++ 22.1.0（同一 STL 与 CRT）表现一致 ⇒ 与编译器无关，是标准库实现的问题。四形状二分见 `tests/cvworker_probe.cpp`（`all` 复现缺陷），回归测试在 `tests/bgthread_test.cpp`。
52. **非确定性崩溃的定位顺序**：先写最小复现，再逐形状二分，最后才是多工具链交叉验证。本轮的教训是——「崩溃出现在 join 附近」误导了多轮定位（真正死掉的是 worker，`join` 只是等着它）；加 `fprintf` 会改变时序并**掩盖**崩溃，出现「加了打印反而通过」时不要相信它。
53. **崩溃点不等于根因**：`0xC0000409` 是 fastfail，只说明线程异常终止，不说明崩在源码哪一行。必须用「哪个阶段能跑完」来二分，而不是用「最后一行打印」来推断。
54. **后台线程可以碰 WAL**：本项目一度怀疑「非事务线程 append 会破坏 FlushCoordinator」，用 5 个用例证伪（后台 append / append+flush / 反复 append+flush / 4 线程并发 append / 后台 flush_dirty 与主线程 update 并发，全部干净）。**不要因为一次崩溃就升级成对整个模块的怀疑**——先证伪再下结论。
55. **未知 ≠ 无需求**：外部消费者（复制/备份）未注册或未报水位时，需求是**未知**而非 0。当成 0 会在「复制刚接上、还没确认任何 LSN」的窗口里删掉日志，从库永久缺日志且**无任何报错**。默认必须拒绝回收。
56. **水位只应单调不减**：`advance()` 拒绝倒退（倒退几乎总是消费者侧出问题）。`register_consumer()` **不得继承旧水位**——否则刚重启的复制端看起来「已经追上了」，允许提前删日志。
57. **保留策略必须同时保护检查点自己**：检查点记录就在 WAL 里，删掉它 `recover()` 直接失败。「redo 起点之前的都能删」是错的——`CHECKPOINT_BEGIN` 的 LSN 是独立下界。
58. **保留窗口必须在删除之前收紧**：先算「最多能删几段」再定水位，然后才删。事后再检查窗口毫无意义，段已经删了。
59. **测试守卫时必须确保其它条件都满足**：断言「未注册消费者时不回收」的用例，若同时没有检查点，会因为「没有检查点」而自然通过——删掉守卫也测不出来。必须先把检查点建好，让守卫成为唯一的阻断原因。
60. **`truncate` 删尾部，`discard_before` 删头部**：方向相反的两个操作。只有 `truncate` 时 WAL 目录只能单调增长。`discard_before(X)` 删 `last_lsn < X` 的整段，故 X 必须是**第一个要保留的段**的 `first_lsn`——写成被删段的起点会导致一个都删不掉。
61. **回收后段号不再从 0 开始**（但保持相对连续）。`open()` 的段号连续性校验必须是相对的；误要求从 0 开始会让「回收一次就再也打不开 WAL」。
62. **检查点的 ATT 必须完整记录活跃事务**：漏记一个事务 → 它的 BEGIN 早于检查点、增量 Analysis 看不到它、ATT 里也没有它 → 恢复不 Undo → **未提交改动留在页上变成可见数据**。没有报错、没有告警。这不是「多扫点日志」的效率问题，是未提交数据泄漏。ATT 由 `Transaction` 自动维护（begin→add、每次 append→touch、commit/abort/析构→remove、引擎析构→clear），不要交给调用方自己维护：漏登记的路径不会有任何编译期或运行期信号。
63. **每引擎一份事务表，不要用进程全局单例**：同进程可能开着多个 WAL（多库/多租户）。检查点 A 记下引擎 B 的事务，恢复 A 就会去回滚 B 的日志，而那些 LSN 在 A 里根本存在不了。全局表还跨实例泄漏——上一个引擎 close() 后的僵尸事务会让下一个检查点记下一个「永远活跃」的事务，拉住保留水位。实现上 `wal_engine.h` 只前置声明 + `unique_ptr`，避免 `wal_engine.h → txn_registry.h → analysis.h → wal_engine.h` 循环包含。
64. **事务表的 `last_lsn` 必须单调**：`touch()` 忽略更小的值。日志只追加；一次迟到的 `touch` 把值改小，会把 Undo 起点往回拉，**漏掉该事务后续的记录**。
65. **Analysis 必须从检查点的 ATT 种子开始**（ARIES 的规定），用 `analyze_seeded()` 而非 `analyze()`：检查点经常在有事务正在运行时产生，那些事务的 BEGIN 落在扫描区间之前。无种子时它们被判成「BEGIN 不在区间内」→ `broken_chains++` → `recover()` 直接拒绝 —— 于是「在有活跃事务时做检查点」变成一件**让下次恢复彻底失败**的操作。种子同时初始化 `expected_prev[txn] = seed.last_lsn`，链校验依然成立。
66. **种子里已结束的事务必须剔除**（`if (finished()) continue;`）：`commit()` 先 append COMMIT 再从注册表摘除，检查点若插在两步之间，快照里就是「已提交但仍在表里」的事务。Undo 侧跳过已结束事务只是纵深防御，ATT 的语义就是「仅活跃」，在 Analysis 里剔除才是正确位置。
67. **崩溃模拟必须真的崩溃**：栈上 `Transaction` 离开作用域会析构 → abort → 回滚 + 写 CLR + 写 ABORT。那样测到的是「运行时正常回滚」，日志里已有 ABORT，恢复时本就无事可做，断言会**假通过**。要么 `new` 之后故意不 delete（连带锁一起消失），要么手工 append 日志模拟崩溃现场。
68. **新测试必须确认真的注册到 runner 里**：写完测试函数但忘了加进 `cases` 数组，测试二进制照样全绿。变异测试是唯一能暴露这种问题的手段——本轮的空 ATT 变异一度「通过」，正是因为 C13 没被调用。养成习惯：每个新用例都做一次变异，确认它会失败。
69. **ATT 的采集点必须晚于 `CHECKPOINT_BEGIN` 的 LSN**。设 `K` 为 `CHECKPOINT_BEGIN` 的 LSN，恢复的 Analysis 从 `K+1` 起扫。若在 append 它**之前**采集 ATT，则「采集后、BEGIN 落盘前」开始的事务，其 BEGIN 的 LSN `< K` → Analysis 扫不到、ATT 里也没有 → 恢复漏掉它 → **未提交改动留在页上变成可见数据**。这个窗口隔着 `collect_dpt()` 与编码，不是几条指令的窄缝。
    - 因此 ATT 参数必须是**回调**（`AttProvider`），由 `create_checkpoint` 在 BEGIN 落盘之后调用。传一个已经算好的 map 无法保证——调用点必然在函数调用之前。
    - 用「provider 里追加一条标记记录」可以**确定性地**钉住这个顺序：标记 LSN 必须 > `begin_lsn`。这是 C15 的做法，比靠并发撞窗口可靠得多。
70. **「append 日志」与「更新事务表」必须相对于快照原子**：单把 mutex 只保证单次操作原子。`append(UPDATE)` 成功但 `touch` 未执行时被快照看到 → ATT 的 `last_lsn` 过时 → 若该记录 LSN `< K` 则 Analysis 扫不到 → Undo 从过时处起步，**漏掉这条改动**。用 `std::shared_mutex` 闸门：事务侧持**共享**锁（保住并发 append），`snapshot()` 持**独占**锁。
71. **测试用例必须有鉴别力，否则等于没写**：并发/恢复类用例若让所有事务都正常结束，崩溃时就没有活跃事务，ATT 写错也检测不出来——空 ATT 变异照样通过。要留事务**在崩溃瞬间仍未提交**（`new` 之后不 delete，栈上/unique_ptr 持有的 `Transaction` 析构会 abort，那测到的是运行时正常回滚）。本轮 C16 第一版正是因为「所有事务都正常结束」而毫无鉴别力，改成 1/4 事务泄漏后才抓得住。
72. **一条事务一页，让期望内容可判定**：并发测试里多个事务写同一页时，before-image 互相覆盖，恢复后的内容无法断言。独占一页后，已提交 = after-image、已回滚 = before-image，任何第三种值就是未提交数据泄漏。给不同结局的 after-image 取可区分的标记值（`CCCC` / `AAAA` / `ZZZZ`），泄漏就一眼可见。
73. **写入流程的正常中间态不是磁盘损坏**：段滚动会先 `open_rw` 建出新段文件，之后才写段头。崩在这中间，磁盘上就多出一个**比段头还短**的段文件。把它判成「段头损坏」会让一次滚动中的崩溃永久锁死 WAL——而崩溃最容易聚集在这种低频事件上。判据是「记录只能在段头写完之后才追加」，所以短文件必然不含记录。当成空段，并重建段头；少了重建，下一条记录会写到 offset 0 **把段头覆盖掉**，下次 open 才会暴露。
74. **「当前段为空」时末尾 LSN 不能是 0**：`file_end_lsn_` 同时承担「当前段的末条 LSN」与「日志的末尾 LSN」两个职责。当前段为空时它是 `kNullLsn`，若直接当作末尾，`recover()` 返回 0 → 分配器从 1 重来 → 新记录与旧记录撞号。LSN 撞号会让 `prev_lsn` 链、Redo 幂等判定、Undo 起点同时失效，**且无任何报错**。取上一段的 `last_lsn` 即可。
75. **恢复类测试要断言「重开并追加」而不只是「能打开」**：能打开不代表 LSN 连续性正确。必须追加一条并断言新 LSN 大于崩溃前的末条 LSN——本轮的空段残留用例第一版就漏了这条断言，因此漏掉了 LSN 复用缺陷。
76. **`BufferPool` 只接受独占所有权的 `unique_ptr<PageStore>`**：把栈对象或需要跨作用域复用的存储塞进去，池析构时会 `delete` 它 —— 对栈对象 delete 直接堆损坏。需要共用时用一层不拥有的转发代理，让池拥有代理、真实对象留在栈上（这样还能保持第二次是**冷缓存**，符合重启语义）。
77. **保留策略必须与恢复联测**：`test_reopen_after_reclaim` 只验证「回收后能重开、能继续追加」，**没有跑 ARIES 恢复**。而恢复才是保留策略最危险的交互面：`find_last_checkpoint` 从 LSN 1 扫会不会踩到缺失的头部段、Analysis 起点会不会落进已回收的段、崩溃时未提交事务的日志还在不在。最后一条最要命：日志随头部段一起被回收时，Undo 会静默什么都不做，未提交数据留在页上，而恢复报告一切正常。
78. **改尾部/截断类操作要问「谁还持有旧状态」**：`truncate` 砍文件尾的同时改变了「下一条记录该是谁」。上层 LSN 分配器与写线程的 `next_expected_lsn_` **各自独立地**记着这件事，只通知其中一个必然出事：分配器不回退 → 日志中间留永久空洞 → `durable_lsn`（连续前缀）到不了 → 之后每次 `flush()` 永久挂起；写线程不回退 → 它等一个永远不会来的 LSN，连 `stop_and_join()` 都收不回来，后续 `open()`/`recover()` 全部卡死。正确做法是走 `recover()` 那套 stop → 改状态 → start 生命周期。
79. **挂起不是可用的失败信号**：测试挂起 = 整个进程卡死 = CI 只看到一个超时 job。必须先用**不需要等待**的断言把根因钉住（如「truncate(cut) 后下一条 LSN 必须等于 cut」），挂起检测放有界等待里。
80. **检测到挂起后要泄漏那个对象再返回**：挂起线程持有的锁/等待会让析构也卡死（`stop_and_join` 等一个永远等不到的线程）。不泄漏的话，「报告失败」这一步本身就会卡住，失败信息永远打不出来。
81. **Windows 上先关引擎再删目录**：`remove_all` 遇到仍有打开句柄的文件会抛 `filesystem_error`，测试里没人接 → `terminate` → `0xC0000409`。症状是「用例全部跑完却在最后一行崩」，与真实缺陷极难区分。`unique_ptr` 若声明在块外，`remove_all` 之前必须 `reset()`。
82. **写线程里的注入异常不会传播给你**：滚动发生在写线程上，`FlushCoordinator` 就地捕获 `FaultTriggered` 并转成 flush 错误。判定「是否触发」要用 `FaultInjector::is_armed()`（命中后自我解除武装），靠 `try/catch` 会误判成「注入点不存在」而去改本来正确的代码。
83. **同一现象的不同成因要分别钉住**：本轮「短段文件」有两处修复——`scan_segment` 容忍短文件（守无清单时的全量扫描）与 `roll_to_locked` 重建段头（守有清单时的直入路径）。只留前者时，有清单的路径上 `write_off_` 停在 0，`patch_segment_start_lsn` 对 0 字节文件读段头失败，写线程报错、记录被吞、`durable_lsn` 不再前进。写文档时要写清各自守哪条路径、以及去掉后被哪个用例抓到，否则下一个人只会看到「已经有测试了」。
84. **有界等待必须 join 正常路径，只 detach 超时路径**：标志位是在线程**返回之前**置位的。只等标志位就 detach，那个线程可能仍在运行、而它持有 `WalEngine&`；调用方随后销毁引擎，线程收尾就访问已释放对象。症状极其难定位：崩在毫不相干的地方、时机飘忽（实测崩在下一阶段、所有打印都已输出之后）。`th.join()` / `th.detach()` 按是否超时二选一。
85. **引擎卡死或写线程报错后不可安全析构**：`stop_and_join()` 会等一个 `durable_lsn` 永远不再前进的线程。三条收尾路径实测：①泄漏引擎再返回 → 进程退出时那个 detached 线程仍在跑，CRT 退出路径与它并发 → `0xC0000409`，且 stdout 缓冲区全丢、失败信息一条都看不到；②正常析构 → 卡死；③**先把信息写 stderr 并 flush，再 `_Exit(1)`** → 可行。写线程**报错**（不只是挂起）时同样要走 ③。
86. **别在 Windows 上对仍打开的目录做 `remove_all`**：`unique_ptr<WalEngine>` 若声明在块外，必须在 `remove_all` 之前 `reset()`，否则 `filesystem_error` 抛出无人接管 → `terminate` → `0xC0000409`。症状是「用例全部跑完却在最后一行崩」，与真实缺陷极难区分（本轮在写新用例时又踩了一次，正是上一轮才写进本文件的规则）。

## 并发路径约定

- 已从 ring 取出但未写入的条目必须由**成员变量**持有（`drain()` 会释放槽位），不能是循环内的局部变量。
- 写线程等待空洞被填平时**不能持有 `mutex_`**，否则生产者无法推进 `try_push`。用「生产者置位 atomic 标志 + 写线程短睡复查」握手。
- `condition_variable` 的等待谓词必须覆盖所有「需要被唤醒」的状态。漏掉任一条件（如 `!retry_batch_.empty()`）会导致所有 `flush()` 永久阻塞。
- 错误状态发布顺序：先在锁内写好错误消息，再 `release`-store 错误标志。反序会让等待者读到空消息。
- 背压自旋循环必须检查写线程是否仍在运行，否则写线程一旦停止就永久挂死。

## 强制约定

- 所有共享状态使用明确的内存序：发布持久化进度用 `memory_order_release`，读取用 `memory_order_acquire`，纯计数用 `relaxed`。
- RAII 管理所有资源；禁止裸 new/delete。
- 只读缓冲区视图用 `const std::byte* + size_t`（或项目内自定义轻量 Span）。
- 关键写入路径必须插入 `FAULT_POINT(name)` 故障注入点（需 `#ifdef FAULT_INJECTOR` 包裹）。
- 新增记录类型 / 头字段必须同步更新 CRC 覆盖范围与 `static_assert(sizeof(...))`。
- 依赖 x86 指令（如 `_mm_crc32_*`）必须做运行时特性检测并提供软件回退，否则老 CPU / 屏蔽特性的虚拟机上 SIGILL。
- 无返回值用 `Status`，不要用 `Result<void>`（`T value_{}` 对 `void` 非良构）。

## 崩溃测试要求

任何写入路径改动必须考虑测试矩阵中的崩溃点：写入前、写入后 fsync 前、fsync 后、恢复截断前、截断后、页刷盘中、CHECKPOINT_BEGIN 后。

`FAULT_POINT` 通过抛异常实现，**写线程必须捕获** —— 异常逃出线程函数会触发 `std::terminate`，那是真崩溃而非模拟崩溃，测试无法检查磁盘状态。捕获后需置 `running_=false` 并设置错误标志，让 `flush()` 明确报错而非误报成功。

**恢复路径的改动必须跑模糊测试**（`wal_fuzz_test`）。它发现的三个缺陷
（`open()` 不重置分配器导致的死锁、`truncate` 目录残留已删段、读路径静默
返回残缺结果）全部是定向测试没覆盖到的——因为它们都出现在
「多段 + 重启 + 破坏」的组合里。

模糊测试的核心不变量是**前缀语义**：存活集合可以是期望集合的前缀
（尾部丢失合法），但绝不能有内部空洞。

## 测试有效性要求

**断言必须能失败。** 两个实测踩过的坑：

- **时序断言无效**：只在 `flush_dirty` 返回后查 `wal.durable_lsn()` 是
  没用的——写线程可能恰好已自行推进水位线，违反规则的实现照样蒙混过关。
  必须在**动作发生的那一瞬间**取样（如 `PageStore::write` 里记录
  `durable_at_write`），或构造一条确定无法同步的路径（未 open 的引擎）。
- **变异必须真的改变行为**：把 `if (cond) { A }` 改成 `if (false) { } else
  if (cond) { A }` 是空改动。回退变异时也要确认没有留下 `if (false)` 残骸。
- **变异必须落在控制流上**：本轮又一次踩到——把「CLR 豁免块之后」的代码
  改成链校验，期望让 CLR 被校验，但 CLR 早就在那个 `continue` 处就跳走了，
  改动是死的。删除整块才真正生效。判断方法：变异后测试**必须失败**；
  没失败就说明变异没生效，不要去改测试迁就它。
- **先确认测试真的覆盖了那条路径**：加锁后做变异（让 `update` 不取锁），
  我为「abort 覆盖已提交改动」写的测试**通过了**——因为它让 T1 完整跑完
  （含析构 abort）才启动 T2，根本没有并发。改成 T1 保持 running、T2 中途
  插入，才真正测到。见 7.11.1。

## 平台约束

- Windows 上带打开句柄的文件**无法删除**。`FilePageStore` / `.wal.lock`
  都受影响：先析构再 `remove`，且 `fs::remove` 必须带 `error_code`（否则抛异常）。
- Windows 的 `_open()` 返回 CRT fd，不是 Win32 `HANDLE`；需 `_get_osfhandle` 转换。

## 构建与验证

```bash
cmake -S . -B build -DENABLE_FAULT_INJECTOR=ON   # 故障注入默认关闭
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

新增并发或恢复相关改动时，以下用例是防线：
`test_lsn_monotonic_in_file`（LSN 顺序）、`test_durable_lsn_has_no_gaps`
（持久化水位线）、`test_missing_begin_not_fabricated`（Analysis 不臆造状态）、
`wal_fuzz_test`（组合场景）。**改动它们覆盖的代码前，先确认用例真的能失败**
——把修复临时回退，看用例是否报错。
