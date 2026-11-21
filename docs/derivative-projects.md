# 基于 `wal` 实际能力边界的衍生项目规划（重写版）

> 本文是对一份外部建议清单（11 项）的重写。原清单的技术栈描述（崩溃一致性、
> ARIES 恢复、显式失败、C++17 无锁/低延迟）取自本项目 README，但它把**已经实现**
> 的组件当成待建工作、把**与核心哲学冲突**的做法当成创新方向，并把「设计验证实现」
> 拔高成生产级关键系统。本文以源码与权威设计文档为准重新裁决，给出可落地的分层规划。
>
> 证据基线（本文每条结论均可回溯到这些文件）：
> `README.md`、`docs/design-c++17.md`（权威实现状态）、`docs/roadmap.md`、
> `include/wal/*` 与 `src/*`、`tests/retention_test.cpp` 等用例。
> ⚠️ 基线日期 2026-11-21，注意 roadmap / design doc 有滞后，见 §1.3。
>
> 同日后续修订：初稿写作后 roadmap 1.1（torn-write 注入）、1.2（元数据丢失注入）、
> 1.3（doublewrite 页级撕裂修复，页文件升 v3）、1.4（Undo 前置校验）陆续落地，
> 因此 §1.2 的空白清单与 §三.A 的 A2/A3 已按落地结果回填，见各节括注。

---

## 一、边界：衍生项目能站在什么之上

### 1.1 已实现的能力（不要重复造）

| 能力 | 真实 API / 位置 | 关键不变量 |
|------|----------------|-----------|
| 日志门面 | `WalEngine::append / flush / scan / scan_stream / truncate / discard_before / recover`（`include/wal/wal_engine.h:32-73`） | `flush(lsn)` 返回 OK 即持久点；`scan` 只读段文件、flush 前不可见（design doc §2.3 #1/#9） |
| 二进制格式 | `format.h:10-42`：记录头 48B、段头 32B、magic `WAL!`/`SEGM`、`kFormatVersion=2` | 读路径拒绝更高版本；v1 双重折叠 CRC 是硬断裂，`verify_record` 必然失败（format.h:33-42） |
| 无锁写入 | `WalRingBuffer`（Vyukov MPSC，单消费者）`wal_ring_buffer.h:18-89`、stripe + 只写连续前缀 | 每 stripe 一个 ring，生产者无锁、满则 false；消费者单线程 drain |
| LSN | `using Lsn = uint64_t`，`kNullLsn=0`，段按**字节**容量 64MB 滚动（`lsn.h:8-20`） | 全局单调不复用；LSN 不能反推文件偏移（design doc §2.3 #3/#20） |
| 事务 | `Transaction::update / commit / abort`，先日志后页、commit 持久化、析构即回滚 | 取锁在写日志之前、锁持有到事务结束（design doc §2.3 #14/#15） |
| 页缓存 | `BufferPool`：WAL-before-page、recLSN 首次变脏捕获、页 CRC 撕裂检测、池锁内改页；`FilePageStore` 页文件 v3 + doublewrite staging 槽（打开时自愈） | 调用方无法绕过 WAL-before-page（design doc §2.3 #7）；写入放大 2.005×（design doc §12.6） |
| 行锁 | `LockManager`：严格 2PL、全局定序、共享→独占升级**显式拒绝** | 锁是正确性前提，冲突当场拒绝（design doc §2.3 #13/#14） |
| 检查点 | `create_checkpoint` / `CheckpointManager` / `find_last_checkpoint` / `recover(wal,pool)`（`checkpoint.h:147-258`） | BEGIN→采 ATT/DPT→END→flush→刷页，顺序不可换；无检查点时 `recover` 显式失败（checkpoint.h:245-248） |
| 恢复 | ARIES Analysis（ATT + 链校验）、Redo / Undo（CLR、DPT）；Undo 前校验 after-image | 链断裂拒绝恢复、不臆造状态（design doc §2.3 #6/#8/#10）；无锁误用在写 CLR 之前被拒（§7.9.8） |
| 四维截断 | `RetentionRegistry::register_consumer / advance`、`compute_reclaim_lsn`、`reclaim_segments`（`retention.h:53-133`） | 未知 ≠ 无需求；水位单调不减；保护检查点自身（design doc §2.3 #30-#32） |
| 复制消费者 | `WalShipper::start / pump / pump_until / confirmed_lsn`（`wal_shipper.h:50-87`） | 上界 `durable_lsn()`、`scan`→`sink` 逐条确认、卡住显式 `stalled()` |
| 故障注入 | `FaultInjector::arm / FAULT_POINT / fail_syncs / is_armed`（`fault_injector.h:10-52`） | 两进程逐事件断电模拟；三种注入模式 294 / 473 / 369 个断电点（README:21） |
| 验证矩阵 | 18 个 ctest 目标；Windows/Linux CI、ASan/UBSan/TSAN（`ci/run_checks.sh`、`.github/workflows/ci.yml`） | Debug/Release × 注入 ON/OFF 全绿 |

### 1.2 尚未覆盖（真正的空白）

来自 README:22 与 design doc §2.3 末段：性能基准与指标、真实断电验证、
归档与备份工具、生产监控、变长更新与行级 INSERT/DELETE。

（初稿写作时这里的空白还包括 torn-write 注入与元数据丢失注入；两者已于
2026-11-21 作为 roadmap 1.1 / 1.2 落地，页级撕裂更由 1.3 的 doublewrite
从「检测后拒绝」升级为「打开时自愈」，因此从本文的待办里移除。）

其中 `INSERT`/`DELETE` 是**保留但未实现**的记录类型：`format.h:47-48` 有枚举值，
但引擎没有任何 API 产生它们，`redo/undo` 会在 `validate_update_lengths` 处拒绝
（`data_record.h:23-31`）。此外 `UPDATE` 强制 `old_len == new_len`（`data_record.h:18-21`）。
任何上层建模都必须遵守这两条约束。

### 1.3 文档滞后（已用代码取证，勿被带偏）

初稿写作时（2026-11-21 上午）两处文档与实际代码不符，当日已一并修订，记录如下
以免后续读者按旧说法做规划：

| 文档原说法 | 代码事实 | 现状 |
|---------|---------|------|
| `docs/roadmap.md` 曾把「Shipper 水位接入保留策略」列为 `P0` 未完成 | 已实现：`retention.cpp:124-148` 把复制/备份水位纳入 `min_dimensions`；`wal_shipper.cpp:97-102` 在 `pump()` 中 `registry_.advance()`；`tests/retention_test.cpp` 有注册/倒退拒绝/未注册阻断/重开等全套用例。提交 `86a6b75` | roadmap §3.1 已标「已完成」 |
| `docs/design-c++17.md` 曾称「复制/备份侧的截断水位」尚未保证 | 同上，已保证 | design 现表述为「复制侧水位已落地，备份侧仍只有水位登记接口、没有真实归档工具」 |

结论：规划里**不再**把"水位接入"当作待办。当前真正的空白是备份侧的**归档工具**
（有水位登记接口，无实现），归入 §1.2 的「归档与备份工具」。

### 1.4 不可逾越的设计哲学（裁决准绳）

1. **显式失败优先**：损坏、缺失、链断裂一律报错，绝不返回残缺结果（design doc §2.3 #6/#10）。
2. **定位诚实**：单写者、事务串行提交、单进程多库隔离的**设计验证实现**；
   README:10 明确"不要把不可再生数据交给它"。衍生项目不得把它包装成生产关键存储。
3. **不碰活跃段布局**：格式 v2、LSN 索引、torn-tail 截断、页 CRC 都依赖现有字节布局。

---

## 二、对原 11 项建议的裁决

图例：**保留**＝方向可行且边界清楚；**重定义**＝方向可取但原描述有错，按下文收窄；
**剔除**＝与核心哲学冲突或概念不成立。

| # | 原建议 | 裁决 | 依据 |
|---|--------|------|------|
| 1 | 轻量级 KV Store | **重定义** | `LockManager`/`BufferPool`/`flush` 都已存在（§1.1）；真正工作是页内槽位建模，受等长 UPDATE 与 INSERT/DELETE 未实现约束（§1.2） |
| 2 | 分布式日志复制框架 | **重定义** | LWW/向量时钟与单写者串行提交模型冲突；`WalShipper` 已实现，水位接入也已落地（§1.3） |
| 3 | 可观测性日志收集器（金融/医疗审计） | **重定义** | "生产关键审计"与 README:10 定位冲突；按 LSN 精确读取有 `scan_stream`/`scan`，完整性有四维截断，可做调试器而非日志管道 |
| 4 | 故障注入测试平台 | **重定义** | `FaultInjector` 已存在（§1.1）；增量在场景编排与自动判据，不在"封装故障类型" |
| 5 | Torn-Write 修复引擎（新 RecordType + 智能拼接） | **重定义** | "智能拼接半写记录"与显式失败哲学直接冲突；torn-tail 的既有语义是**截断 + 报错**。torn-write 方向本身是 roadmap 1.1 P0，按该路径做注入验证 |
| 6 | 基于 WAL 的区块链轻量节点 | **剔除** | append-only + `flush` 是本地崩溃一致性，不等于"不可篡改"；无共识不构成去中心化账本。单写者模型上概念不成立 |
| 7 | AI/ML 训练数据校验器 | **合并** | "显式拦截损坏数据流"与项目哲学吻合，但"确保训练完整性"拔高到生产关键；并入 C2 作为应用场景示例，不单独立项 |
| 8 | 时间序列数据库压缩引擎 | **剔除（当前阶段）** | ring buffer 是 append 暂存而非存储层；压缩会破坏 LSN→偏移映射、段 CRC 与 torn-tail 截断。见 D2 的前置条件 |
| 9 | WAL 可视化分析工具 | **保留并升级** | 全部依赖为只读 API：`segment_list()`/`read_stats()`（`wal_engine.h:67-70`）、`scan_stream`、`find_last_checkpoint`、`RetentionRegistry::get`、shipper 水位。升级为"内省工具" |
| 10 | C++17 内存模型学习示例 | **保留** | `wal_ring_buffer.h` 是现成的 acquire/release + 槽位 seq 教材；须说明它是 MPSC 单消费者，不是通用 SPSC/MPMC |
| 11 | WAL 格式通用解析器 | **重定义** | 只对 wal 自有 v2 格式成立（`format.h:10-42`）；"任意实现通用标准"无标准可依。定位为离线审计/取证工具 |

---

## 三、重写后的分层规划

### A 层 · 地基（其他项目的前置，优先级最高）

#### A1 性能基准与指标 —— 原 roadmap 2.1（P1）

- **目标**：建立可复现的数字基线。没有基线，任何衍生工具的"性能"描述都是空话。
- **依赖**：`WalEngine::append/flush`、`read_stats()`（读放大）、`scan_stream`。
- **交付**：独立 `bench/` 目标（不进 ctest）；吞吐（txn/s）、`flush` 延迟 P50/P99、
  恢复时间随日志长度/检查点频率的曲线、LSN 索引命中率。
- **不做**：不测未落地的能力（如变长更新、真实断电）。
- **验收**：一键运行，基线数字写入 design doc。量级 2–3 人日（roadmap 2.1）。

#### A2 torn-write 注入验证 —— 原 roadmap 1.1（P0）· 已完成 2026-11-21

- **目标**：补齐断电模拟"无 torn write"的已知边界（design doc §12.3）。
- **依赖**：扩展 `wal_io` 影子层；复用 `powercut_test` 工作负载与意图日志判据。
- **交付**：torn 模式下把在途写按逐字节前缀落盘；新增判据——页 CRC 失败显式报错、
  WAL 尾撕裂后 torn-tail 截断且截断点前提交全保留、manifest 撕裂由对齐逻辑兜底。
- **不做**：不做"智能拼接"（原 #5 的错误路径）。撕裂一律检测 + 截断 + 报错。
- **验收**：≥200 个断电点、固定种子可复现、不出现"恢复成功但已提交数据丢失"。
- **落地结果**：`wal_torn_test` 473 个断电点，页级撕裂由 1.3 的 doublewrite 修复
  （判据已收紧为"页撕裂不再豁免"），显式损坏 0。design doc §12.3–§12.6。

#### A3 元数据丢失注入 —— 原 roadmap 1.2（P1）· 已完成 2026-11-21

- **目标**：验证目录项持久性（当前模型把 rename/unlink/fsync_dir 视为立即持久，零覆盖）。
- **依赖**：模拟层按 rename/unlink/fsync_dir 独立记账并在断电时单独回退。
- **验收**：每个相关事件后断电，open 要么一致成功、要么显式失败，绝无"清单说有、
  文件没有"的静默组合；Windows 上如实标注 `kUnsupported` 边界。
- **落地结果**：`wal_meta_test` 369 个断电点，recover / open 的显式失败为 0、
  "清单说有但文件没有"的静默组合为 0。

### B 层 · 可直接做（依赖已实现 API）

#### B1 WAL 内省 / 可视化 CLI —— 原 #9（推荐首个动手）

- **目标**：把引擎内部状态变成可读、可审计的视图，服务调试与教学。
- **依赖（全部只读）**：`segment_list()`、`read_stats()`、`scan_stream()`、
  `find_last_checkpoint()`、`RetentionRegistry::get()`、`WalShipper::confirmed_lsn()`。
- **交付**：CLI/TUI 子命令——段清单与 LSN 范围、稀疏索引命中/未命中、最后检查点 ATT/DPT
  快照、四维截断水位与 `ReclaimReport`（含 dry-run）、shipper 已确认水位与 stalled 状态、
  按 LSN 重放指定区间。
- **不做**：不做"实时写入速度/P99"（基准 A1 未落地前无数据）；不做"模拟断电按钮"——
  断电模拟是两进程测试框架，不是在线开关。
- **验收**：对测试库的只读检查不改变任何字节；输出可直接作为 bug 报告的附件。

#### B2 C++17 并发教学示例 —— 原 #10

- **目标**：用真实代码讲清原子、memory_order、数据竞争。
- **依赖**：`wal_ring_buffer.h:18-89`（Vyukov 槽位 seq、acquire/release、满/空判定）、
  `flush_coordinator.h`（组提交 + 条件变量）、`lock_manager.h`（严格 2PL 与全局定序）。
- **交付**：渐进式示例 + 单测：① 裸竞争的反例；② 加 mutex 的正确版；
  ③ ring buffer 的发布/回收协议（含 `slot.seq.store(pos+1, release)` 与 `
  load(acquire)` 的配对）；④ 有锁 vs 无锁吞吐对比（依赖 A1）。
- **必须说明**：该 ring buffer 是 **MPSC、单消费者**；不要抽象成通用并发容器。

#### B3 离线格式解析 / 审计工具 —— 原 #11（收窄）

- **目标**：在不打开引擎、不依赖运行时的情况下审计目录一致性。
- **依赖**：`format.h`（48B 记录头、32B 段头、magic、`kFormatVersion=2`）、
  `verify_record`/`record_crc`/`segment_header_crc`（format.h:93-102）、
  `checkpoint.h:40-76`（CKP1 v2 的 ATT 33B / DPT 16B 编码）、
  `seg_index.h`、`manifest.h`。
- **交付**：只读扫描目录，报告：段号连续性与 LSN 范围不交叠、每条记录 CRC、
  prev_lsn 链断裂、检查点 ATT 是否有 active 却带 commit_lsn 的自相矛盾条目。
- **不做**：不兼容 v1（format.h:35-39 明确硬断裂）；不读高于 v2 的版本（format.h:41）；
  不声称"通用 WAL 标准"——本项目格式是自定义的。
- **验收**：对损坏样本的每个断言都能定位到段号 + LSN，输出与引擎拒绝启动的原因一致。

#### B4 主从追赶验证器 —— 原 #2（收窄）

- **目标**：验证"主库回收不越过从库未确认点"这一条，而非造一个新复制协议。
- **依赖**：`WalShipper`（上界 durable_lsn、逐条确认、stalled）+
  `RetentionRegistry`（水位单调、未注册阻断）+ `reclaim_segments(..., dry_run=true)`。
- **交付**：双目录端到端测试：注入 sink 延迟/拒绝/断线重连；断言主库 `discard_before`
  永不越过从库 confirmed LSN；断线期间停止回收；重连后从保留边界继续。
- **不做**：不做多主、LWW、向量时钟（与单写者串行提交模型冲突）。
- **验收**：覆盖 `retention_test.cpp` 已有的注册/倒退拒绝/未注册阻断场景，并新增
  shipper 断线重连场景。

#### B5 故障场景编排 —— 原 #4（收窄）

- **目标**：把散落的注入点编排成可复现的场景，用统一判据自动判定。
- **依赖**：`FaultInjector::arm/disarm/fail_syncs/is_armed`（`fault_injector.h:10-42`）、
  断电模拟框架、powercut 的意图日志判据。
- **交付**：场景描述（DSL 或配置）+ 运行器，封装"在哪个 LSN 触发 sync 失败 / 断电 /
  段滚动崩溃"，输出统一判据：恢复成功则已提交数据完整，否则显式错误且原因可定位。
- **不做**：不把注入点包装成"通用混沌工程平台"——它只服务本引擎的正确性验证。
- **验收**：用 B5 重跑 A2/A3 的注入点，场景可复现（固定种子）、判据无人工解读。

### C 层 · 需先做产品决策

#### C1 嵌入式 KV Store —— 原 #1（收窄）

- **前置决策**（roadmap 3.2 的 A/B 选择）：等长 UPDATE 是硬约束。推荐**路线 A**——
  上层用「页内槽位 + 空闲表」建模变长，引擎保持字节区间语义，复杂度不进引擎；
  若坚持实现真正的行级变长，须先立独立设计文档（页格式 v3）。
- **依赖**：`Transaction::update/commit`、`LockManager`、`BufferPool`、`flush(lsn)`。
- **交付**：PUT/GET/DELETE 上层语义映射到 `page_id + offset_in_page + old/new`
  （`data_record.h:47-64`）；用 `flush(commit_lsn)` 保证持久性。
- **不做**：不在引擎里新增 INSERT/DELETE 记录类型；不引入 LSM/B-tree 等存储结构。
- **验收**：崩溃后 `recover(wal,pool)` 一致；并发冲突被 LockManager 当场拒绝。

#### C2 WAL 重放调试器（合并原 #3 与 #7）

- **目标**：给定 LSN 区间或事务 ID，重放/检视日志事件，用于定位"数据怎么变成这样"。
- **依赖**：`scan_stream`（不物化整段）、`find_last_checkpoint`、B3 的一致性报告、
  `RecordType` 全部类型。
- **交付**：按时间/LSN/事务过滤、链断裂与 CLR 标注、异常样本隔离导出。
- **不做**：不做"生产日志收集/审计系统"。金融/医疗审计需要的是不可篡改存储与
  合规链路，本引擎明确不提供（README:10）。AI 训练数据校验可作为其中一个
  离线示例，不构成独立产品定位。

### D 层 · 明确不做（附前置条件）

- **D1 区块链轻量节点（原 #6）**：崩溃一致性 ≠ 不可篡改，无共识 ≠ 去中心化。
  若未来真的需要"本地可信追加日志"，正确形态是 B3 审计工具 + 外部签名/锚定，
  而不是把 WAL 称作链。
- **D2 活跃段压缩（原 #8）**：压缩破坏 LSN→偏移映射（`lsn.h:16-23`）、段头 CRC 与
  torn-tail 截断。前置条件：A1 基准证明空间瓶颈真实存在，且方案限定为"冷段离线
  归档压缩 + 不改活跃段格式"，并立独立设计文档。当前不立项。
- **D3 智能拼接 torn-write（原 #5 的路径）**：与显式失败哲学冲突。正确路径是 A2
  （注入验证 + 截断/报错），根治方案是 roadmap 1.3 doublewrite（页级撕裂，已落地，
  见 design §12.6），不是在记录类型里加"部分写入"状态。

---

## 四、执行顺序

```
地基（先做）     A1 基准
                 （A2/A3 已于 2026-11-21 作为 roadmap 1.1/1.2 落地；地基层只剩 A1，
                   即 roadmap 2.1 —— 它同时是 B2 吞吐对比、C1 容量论证的前提）

可直接做         B1 内省 CLI（起步最快、依赖全只读）→ B3 离线审计 → B2 教学示例
                 → B4 主从追赶 → B5 故障编排（B5 复用 A2/A3 的注入点，放最后）

需决策           C1 KV Store（先做 roadmap 3.2 的 A/B 决策）→ C2 重放调试器

不做             D1 / D2 / D3（前置条件见 §三.D）
```

排序理由：A2/A3 补的是 README:22 明确列出的验证空洞，已于 2026-11-21 完成，
是全部衍生工作的前置——没有可信的崩溃一致性，上层工具都建在沙上；A1 是剩下
唯一的地基项，也是所有"性能"说法的度量基础；B1 只读、风险最低，适合作为
第一个对外展示的衍生工具；B5 放在最后，因为它要把 A2/A3 的注入点收编进统一判据。

---

## 五、与原清单的差异摘要

| 维度 | 原清单 | 本文 |
|------|--------|------|
| 已实现组件 | 当作待建工作（LockManager/BufferPool/fault injector/shipper） | 列为地基，明确不重造（§1.1） |
| 水位接入 | 列为分布式复制的核心工作 | 已落地，从待办中移除（§1.3） |
| torn-write | "新 RecordType + 智能拼接" | 注入验证 + 截断/报错（A2 / D3） |
| 生产定位 | 金融审计、医疗、AI 训练完整性 | 设计验证实现，工具定位为内省/审计/教学（§1.4） |
| 区块链/压缩 | 列为创新方向 | 概念不成立 / 前置条件不足，明确不做（D1/D2） |
| 交付形态 | 11 个并列项目 | A/B/C/D 四层 + 明确执行顺序（§四） |
