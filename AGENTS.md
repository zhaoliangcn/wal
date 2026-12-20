---
AIGC:
  Label: "1"
  ContentProducer: 001191340100MA8QP9WJ5400000
  ProduceID: 19dc356b-5b16-4282-b014-e6c44b541ac9:f97282fd-c9e3-4db4-8626-3ec4df5d82cd
  ReservedCode1: ""
  ContentPropagator: 001191340100MA8QP9WJ5400000
  PropagateID: 19dc356b-5b16-4282-b014-e6c44b541ac9:f97282fd-c9e3-4db4-8626-3ec4df5d82cd
  ReservedCode2: ""
---
# AGENTS.md

本文件为在本仓库中工作的编码代理提供指引。

## Overview / 概述

`wal` 是一个以**崩溃一致性**为核心的 C++17 WAL（Write-Ahead Log）引擎设计验证实现。它围绕 ARIES 的 Analysis / Redo / Undo 链路，实现了段管理、组提交、事务层、行锁、页缓存、检查点、保留策略、归档 / 备份 / PITR 与复制消费者。

定位是**单写者、事务串行提交、单进程多库隔离的设计验证实现**，核心崩溃一致性已闭环，但不是生产级存储引擎。

首要设计对手是**静默数据损坏**：段损坏、段缺失、链断裂、写入失败、状态不明，一律显式失败，绝不返回残缺结果或替调用方猜测。这条红线高于一切「让用例变绿」的便利。

权威文档（按可信度排序）：

1. [`docs/design-c++17.md`](docs/design-c++17.md) — 权威设计与实现状态，逐节标注 `[已实现]` / `[未实现]` / `[部分实现]`；§2.3 有一份完整的不变量清单。
2. [`docs/roadmap.md`](docs/roadmap.md) — 已知缺口、优先级与验收标准。
3. [`review-correctness.md`](review-correctness.md) 与 [`review-round2.md`](review-round2.md) — 已修复缺陷的根因与判定依据，改代码前先读，避免重复踩坑。
4. [`docs/source-reading-guide.md`](docs/source-reading-guide.md) — 模块地图与六阶段源码阅读路径。
5. [`docs/design.md`](docs/design.md) **已废弃**，不要作为依据。

## Build Commands / 构建命令

### 基本构建

```bash
cmake -S . -B build -DENABLE_FAULT_INJECTOR=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

需要 CMake 3.15+ 与 C++17 编译器（开发主力平台是 Windows / MSVC 2022，CI 也覆盖 Linux / GCC / Clang）。

CMake 选项：

| 选项 | 默认 | 说明 |
|------|------|------|
| `ENABLE_FAULT_INJECTOR` | `OFF` | 打开 `FAULT_POINT` 故障注入与 `wal_io` 断电模拟层；以 `PUBLIC` 定义 `FAULT_INJECTOR`，测试才能调用 `FaultInjector::arm()`。**覆盖故障 / 断电路径必须打开** |
| `ENABLE_ASAN` | `OFF` | AddressSanitizer；MSVC 走 `/fsanitize=address`（并禁用增量链接），GCC/Clang 走 `-fsanitize=address` |
| `ENABLE_TSAN` | `OFF` | ThreadSanitizer；**只支持 Linux**（Windows CI 没有 TSAN 作业） |
| `ENABLE_BENCH` | `ON` | 构建 `wal_bench`；它**不在 ctest 里**，CI 只构建不运行 |

### 本地 CI 矩阵

```bash
ci/run_checks.sh          # 全矩阵：{Debug,Release}×{注入 ON,OFF} + ASan（Windows Git Bash / Linux）
ci/run_checks.sh fast     # 快跑：Debug × 注入 ON + ASan
```

`.github/workflows/ci.yml` 的等价覆盖：Windows/MSVC 的 Debug/Release × 注入 ON/OFF 矩阵、Ubuntu 的 ASan+UBSan、Ubuntu 的 TSAN（TSAN 作业排除 `powercut`，因为断电模拟的 `_exit` 子进程模型在 TSAN 下过慢）。

### 工具链注意事项

- **严格 C++17**：`CMAKE_CXX_STANDARD 17` + `REQUIRED ON` + `EXTENSIONS OFF`。不要使用 C++20 特性，替代方案见 design §1（`ByteView` 代 `std::span`、`condition_variable` 代 `atomic::wait`、`memcpy` 代 `bit_cast`、`WalRecord::Make()` 代 designated initializers）。
- 源文件与注释为 UTF-8 中文，MSVC 必须 `/utf-8`（CMake 已加），并开 `/W4`；非 MSVC 为 `-Wall -Wextra -Wpedantic -msse4.2`。新代码应在这些告警级别下零告警。
- 故障注入默认关闭：不打开 `ENABLE_FAULT_INJECTOR` 时 `fault_test` 退化为轻量检查，`powercut` / `torn` / `metadata` 没有真实覆盖。
- 测试的数据目录是相对**当前工作目录**的 `*_data`（已在 `.gitignore`，ctest 在构建目录里跑）。从仓库根直接运行二进制时，数据目录会落在仓库根，同样被忽略；重跑前清理残留目录。

## Testing / 测试

### 运行测试

```bash
# 全量（注意 powercut/torn/metadata 是小时级，见下）
ctest --test-dir build -C Release --output-on-failure

# 只跑 / 只跳过某几个目标
ctest --test-dir build -C Release -R '^recovery$' --output-on-failure
ctest --test-dir build -C Release -E '^(powercut|torn|metadata)$' --output-on-failure

# 直接运行测试二进制（多配置生成器在 build/Release 或 build/Debug）
build/Release/wal_recovery_test.exe
```

共 26 个 ctest 目标：

| 组 | 目标 | 侧重 |
|----|------|------|
| 基础 | `smoke`、`recovery`、`fault`、`analysis`、`redo`、`ckpt`、`txn`、`lock` | 主链路与各模块正确性 |
| 并发 / 页 | `bufferpool`、`bgthread`、`cvprobe`、`segindex`、`soakverdict`、`soak` | 并发、WAL-before-page、长稳判据 |
| 保留 / 复制 | `retention`、`shipper` | 四维截断与水位 |
| 备份 / 归档 | `backup`、`archive`、`pitr`、`online_backup`、`incremental_backup`、`manifest_boundary` | 备份集、归档、PITR、增量、清单边界 |
| 注入 | `fuzz`、`powercut`、`torn`、`metadata` | 模糊测试与三种断电注入 |

### 耗时与参数

- **`powercut` / `torn` / `metadata` 是小时级**：它们对**每一个**断电点重启一次子进程、重跑完整工作负载，点数是实测出来的（2026-12-10 Release：290 / 469 / 366 点），全量约 44–74 分钟（三套件并行时的墙钟）。CMake 给了 `TIMEOUT 10800`——ctest 默认 1500 s 会把「慢」判成 `Timeout`（语义是失败）。不要调低这个超时，不要把慢当缺陷。
- 复现单个断电点：`WAL_SWEEP_IDS="12,47"`（`powercut_common.h` 共用）。`torn` 另有 `WAL_TORN_SEED`。
- 模糊测试：`wal_fuzz_test <base_seed> <rounds> <ops>`；失败时用打印出的 seed 重放：`wal_fuzz_test <seed> 0 <ops>`（`rounds=0` 表示直接使用该 seed）。CI 固定 `20240617 120 24`。`WAL_FUZZ_TRACE` 可按轮打印 seed。核心断言是**前缀语义**：破坏后存活的 LSN 必须是期望集合的前缀，危险的是内部空洞。
- 长稳压测：ctest 注册的是 20 秒短跑 `wal_soak_test soak_data 20 ckpt_ms=1500 reclaim_ms=700`；24h 验收用同一命令行加长并限速：`wal_soak_test soak_data 86400 rate=50 ckpt_ms=5000 reclaim_ms=2000`。判据归因逻辑抽在 `tests/soak_verdict.h` 的纯函数里，由 `soakverdict` 单独覆盖——改判据先改纯函数并补它的用例。
- 基准：`wal_bench [all|throughput|latency|concurrency|recovery|append]`。它需要真实 fsync 与真实页文件，一次是分钟级、数字依赖机器，故不进 ctest。
- `tests_verify/` 是历史定向取证小程序（独立 CMakeLists，不在主构建与 ctest 中），不是常规验证入口。

### 测试写法与有效性

- 每个测试是独立可执行文件，不引外部测试框架：各文件自带 `CHECK` / `CHECK_MSG` 宏与 `failures` 计数，`main` 在失败时返回非零。`REQUIRE_*` 这类软前置条件失败直接退出当前用例。
- 新增目标：在 `CMakeLists.txt` 里 `add_executable` + `target_link_libraries(... wal)` + `add_test`（需要参数就写在 `COMMAND` 后面）；ASan 的 MSVC DLL 复制列表 `_wal_test_targets` 也要补上新目标名。
- **新断言必须能失败**：临时回退修复或做一次变异，确认用例确实报错；没失败就说明断言没有鉴别力。历史教训：只在函数返回后查水位线的时序断言让错误实现蒙混过关了两轮。
- **时序采样在动作发生的那一刻**（例如在 store 的 `write` 里记录当时的 `durable_lsn`），不要在函数返回后看「事后」状态。
- **挂起不是可接受的失败信号**：用有界等待与即时断言定位根因；检测到挂起或写线程报错时，先把信息写 stderr 并 flush，再 `_Exit(1)`。不要析构已卡死的引擎——`stop_and_join()` 会等一个永不前进的 `durable_lsn`，失败信息永远打不出来。
- **故意泄漏要点名放过**：崩溃恢复类测试常在事务 / 引擎仍活跃时结束，故意泄漏的对象用 `WAL_TEST_ALLOW_LEAK(ptr)`（`tests/intentional_leak.h`）。禁止用 `ASAN_OPTIONS=detect_leaks=0` 一刀切。
- **清理错误不可吞**：测试目录必须由用例自己删干净，`remove_all` 的 `error_code` 要检查 / 硬断言。Windows 上带打开句柄的文件删不掉：先析构引擎、`PageStore`、`DirLock` 等再删，`fs::remove` 带 `error_code`（否则抛异常）。`.wal.lock` 同理。
- 平台相关：测试同时跑 Windows 与 Linux；Windows 上 `std::getenv` 会触发 MSVC 弃用告警，仓库统一用 `getenv_s` 分支（见 `src/wal_engine.cpp`、`include/wal/wal_io.h`）。

### 故障注入测试

`FAULT_POINT(name)` 命中已预埋点时抛 `FaultInjector::FaultTriggered`（仅 `FAULT_INJECTOR` 构建有效，否则为空操作）。

- `FaultInjector::arm(name)` / `disarm` / `disarm_all` 预埋与解除；**判定是否触发用 `FaultInjector::is_armed()`**，不要靠 `try/catch`：写在写线程里的注入点会被 `FlushCoordinator` 就地捕获并转成 flush 错误，异常未必传播到调用方。
- 写线程必须捕获该异常并置错误标志、停止写线程，让 `flush()` 明确报错；异常逃出线程函数会触发 `std::terminate`（`0xC0000409`），那是真崩溃、测不到磁盘状态。
- 与 fail-stop 语义相对的**非致命 sync 失败**用 `FaultInjector::fail_syncs()` / `disarm_syncs()`：`SegmentManager::sync` 返回错误但不杀写线程，用来验证「flush 失败 → 事务停在 pending → 重试只重 flush 不重 append」。
- 已插入的注入点（`src/segment_manager.cpp`）：`wal_before_write`、`wal_after_write_before_fsync`、`wal_after_fsync`、`wal_open_before_truncate_tail`、`wal_after_truncate`；归档侧还有 `archive_after_rename`。新增注入点要同时更新 design §10.2 的表与对应测试。
- 断电模拟层在 `include/wal/wal_io.h`（`FAULT_INJECTOR` 构建生效，否则零开销直通平台原语）；`powercut` / `torn` / `meta` 共用 `tests/powercut_common.h` 的工作负载与判据。

### 按改动范围追加验证

| 改动 | 必须覆盖 |
|------|----------|
| 写入路径 / 段管理 | `wal_fault_test`、`recovery` 里的 `test_lsn_monotonic_in_file` / `test_durable_lsn_has_no_gaps`，并检查所有故障注入点 |
| 恢复 / 检查点 / Undo | `fuzz`、`analysis`、`ckpt`；新增用例需确认能抓到对应变异 |
| 持久化协议（fsync 顺序、manifest、页刷盘） | `powercut`（需 `ENABLE_FAULT_INJECTOR=ON`） |
| BufferPool / 并发 | `bufferpool`、`bgthread`；能用 TSAN 时跑 Linux CI 作业 |
| 保留策略 / shipper / 备份 / 归档 | `retention`、`shipper`、`backup`、`archive`、`pitr`、`online_backup`、`incremental_backup` |
| 公开 API 或行为变更 | 更新 `README.md`、`README_EN.md` 与 `docs/design-c++17.md` 对应章节 |

提交前至少跑一次 `ci/run_checks.sh`（或 `fast`）。

## Code Formatting / 代码格式

仓库**没有** clang-format 配置或 `format-fix` 目标，也不要在无关代码上做格式化。遵循所在文件的既有风格：

- 4 空格缩进，左花括号同行（`if (cond) {`），`switch` 的 `case` 缩进 4 格。
- 行宽尽量不超过 ~100 列，注释较多时也尽量收住。
- 行注释统一 `//`（中文），常以 `——` 引出说明；文件首行注释形如 `// xxx.cpp —— 职责概述`，头文件以 `// xxx.h —— ...` 开头。
- 不要批量转换文件行尾（CRLF / LF），保持与仓库现有文件一致；diff 只包含本次改动。

## Architecture / 架构

### 写入通路

```
append(type, txn_id, prev_lsn, body)
  → LsnAllocator 分配 LSN
  → 序列化（48B 记录头 + body + CRC32C）
  → WalRingBuffer（按线程哈希选 stripe，MPSC 无锁推入；append 返回不代表已持久化）
  → FlushCoordinator 写线程（drain → 按 LSN 排序 → 只写连续前缀 → fsync → 推进 durable_lsn）
  → SegmentManager（按字节容量滚动 + pwrite 段文件）
  → flush(lsn) 返回 OK 才是持久点；scan() / 恢复只读段文件，只能看到已持久化的记录
```

### 恢复通路

```
open() → recover(wal, pool)：
  进入恢复模式（append / truncate / discard_before 被结构性拒绝）
  → 持 append_gate 独占，先 flush 排空 ring，再取 end = next_lsn() 快照
  → find_last_checkpoint → 以检查点的 ATT/DPT 为种子
  → Analysis（analyze_seeded：ATT 增量 + prev_lsn 链校验；链断裂即拒绝恢复）
  → Redo（幂等，DPT 的 recLSN 决定起点，下界为检查点 LSN）
  → Undo（全局 LSN 降序 + CLR；每条回滚前校验「页当前值 == after-image」）
  → 恢复期写 ABORT 清理活跃事务表
```

### 核心组件

| 模块 | 位置 | 职责 |
|------|------|------|
| 门面 / 恢复互斥 | `include/wal/wal_engine.h`、`src/wal_engine.cpp` | `append` / `flush` / `scan` / `scan_stream` / `truncate` / `discard_before` / `recover`；恢复模式、`append_gate`、每引擎一份 `TxnRegistry` |
| 并发层 | `wal_ring_buffer.h`、`flush_coordinator.h/.cpp`、`lsn_allocator.h` | stripe 无锁环、组提交写线程（只写连续前缀）、LSN 原子分配 |
| 段管理 | `segment_manager.h/.cpp`、`manifest.h/.cpp`、`seg_index.h/.cpp`、`dir_lock.h/.cpp`、`segment_reader.h`、`wal_io.h/.cpp` | 段滚动、清单（append-only 元数据）、稀疏 LSN 索引、目录独占锁、torn-tail 截断、跨段 `truncate`；`wal_io` 是 POSIX/Win32 I/O 垫片兼断电模拟层；`segment_reader` 是备份/归档共用的只读段判据 |
| 格式与 CRC | `format.h/.cpp`、`crc32c.h` | 记录头 48B、段头 32B、块头 16B（`static_assert` 锁死布局）；标准 CRC-32C（SSE4.2 硬件 + 表驱动软件回退）；`kFormatVersion = 2` 与 v1 有意硬断裂 |
| 事务与页 | `transaction.h/.cpp`、`buffer_pool.h/.cpp`、`lock_manager.h/.cpp`、`data_record.h/.cpp`、`txn_registry.h/.cpp` | `Transaction` 强制「先日志后页」、commit 持久化、abort 复用 `undo_transaction()`；`BufferPool` 强制 WAL-before-page 与 recLSN；`LockManager` 严格 2PL；`TxnRegistry` 是 ATT 的运行期来源 |
| 恢复层 | `analysis.h/.cpp`、`redo.h/.cpp`、`checkpoint.h/.cpp` | ATT 重建与链校验、Redo / Undo / CLR、ATT+DPT 落盘、`recover()` 编排、`truncate_wal()` 联合清理页缓存 |
| 维护层 | `retention.h/.cpp`、`wal_shipper.h/.cpp`、`backup.h/.cpp`、`archive.h/.cpp` | 保留策略与四维截断、复制消费者水位、离线/增量/在线备份、按段归档与 `kBackup` 水位、PITR |
| 验证与工具 | `fault_injector.h/.cpp`、`tests/`、`tests_verify/`、`tools/wal_admin.cpp`、`bench/` | 故障注入挂点、ctest 用例、定向取证、`wal_admin` 命令行（backup/verify/restore/recover/incremental/archive/archive-verify）、基准 |

### 目录结构

```text
/ (F:/wal)
├── include/wal/      公开头文件（格式、各模块接口与关键不变量说明）
├── src/              引擎实现（segment_manager.cpp 最大，redo/checkpoint/buffer_pool 次之）
├── tests/            ctest 用例（各模块 *_test.cpp + 断电注入共用 powercut_common.h + soak_verdict.h）
├── tests_verify/     定向取证程序（独立小工程，不在主构建内）
├── tools/            wal_admin 命令行入口
├── bench/            wal_bench 基准（不进 ctest）
├── ci/run_checks.sh  本地 CI 检查矩阵
├── docs/             design-c++17.md（权威）、roadmap.md、source-reading-guide.md、专项方案
├── .github/          CI 工作流与协作模板
├── review-correctness.md / review-round2.md   两轮正确性审查记录（根因与取证）
└── build*/           本地构建目录（.gitignore 排除，不纳入版本管理）
```

### 关键不变量（完整清单见 design §2.3）

改动触碰以下任一条时，必须在 PR 中逐条说明如何保持；无法证明时直接标为待讨论：

1. **提交持久化**：`flush(lsn)` 返回 OK ⇒ `lsn` 及之前所有记录已 fsync；`Transaction::commit()` 只在 COMMIT 已持久化后返回。`append` 返回的 LSN 不代表持久化。
2. **LSN 单调且不复用**：段文件内严格递增；`open()` / `recover()` 从 `file_end_lsn_ + 1` 继续；`truncate()` 同步停写线程并回退分配器。
3. **静默失败禁令**：段损坏、段缺失、链断裂、写入失败都必须显式报错，不得返回残缺结果。
4. **恢复不得臆造状态**：BEGIN 不在扫描区间内必须计入 `broken_chains` 并跳过，绝不能凭空创建 `first_lsn = kNullLsn` 的事务；有检查点种子时必须走 `analyze_seeded`；链断裂直接拒绝恢复。
5. **WAL-before-page**：`flush_dirty` 在写任何页之前先把 WAL 刷到覆盖该页的 LSN，调用方无法绕过；`recLSN` 取首次变脏的 LSN，`page_lsn` 取最大值；脏页的 `page_lsn` 越过 WAL 末尾时显式报错（不得永久等待）。
6. **检查点顺序不可调换**：先采集 DPT/ATT，后持久化 END，最后刷页；ATT 由 `Transaction` 自动维护，编码确定性（ATT 按 `txn_id`、DPT 按 `page_id` 排序）；恢复后必须清理活跃事务表。
7. **锁是正确性前提**：冲突当场拒绝；取锁在写日志之前；锁持有到事务结束；严格全局定序（按 `(page, offset)` 升序）；`undo_change` 在写 CLR 前校验「页当前值 == 待回滚记录的 after-image」，不符即拒绝。
8. **缓存类结构坏了只能回退，绝不报错**：段清单与稀疏索引都可从段文件重建，任何问题（缺失/损坏/版本不符/越界）都退化为全扫描。
9. **未知 ≠ 无需求**：未注册或未报水位的消费者按「未知」处理，默认拒绝回收；保留策略必须保护检查点自己（redo 起点之前的并非都能删）；保留窗口必须在删除之前收紧。
10. **`truncate` 删尾部，`discard_before` 删头部**：方向相反的两个操作。
11. **恢复与写入互斥**：恢复期 `append` / `truncate` / `discard_before` 被拒；恢复内部写 CLR/ABORT 只能经线程局部的 `RecoveryWriterScope`。
12. **同目录同时只有一个 `WalEngine`**：由 `DirLock` 强制，第二个实例被明确拒绝。
13. **格式版本**：`kFormatVersion = 2` 与 v1 不兼容是有意硬断裂，不要放松读路径去兼容旧 CRC 口径；读路径拒绝更高版本的载体。
14. **Windows 句柄**：先关引擎 / 页存储 / 目录锁再删目录；测试清理必须检查错误。
15. **索引偏移只属于它所在的那一段**：跨段范围读只有第一个相交的历史段能用索引前移起点。

### C++17 兼容性约束（design §1）

| C++20 特性 | 本项目做法 |
|-----------|-----------|
| `std::span` | `include/wal/byte_view.h` 的 `ByteView`（已定义，`append` 仍收 `std::vector<std::byte>`） |
| designated initializers | 聚合初始化 / 普通构造函数；`WalRecord::Make()` 工厂 |
| `std::atomic::wait/notify` | `std::condition_variable`（`FlushCoordinator` 全部等待路径） |
| `std::bit_cast` | `std::memcpy` |
| Concepts | SFINAE / `static_assert` |
| `std::source_location` | `__FILE__` / `__LINE__`（`FAULT_POINT` 宏） |

## Key Development Patterns / 关键开发模式

### 错误处理

- 可恢复错误用 `Result<T>` / `Status`（`include/wal/result.h`）：`ok()` / `error()` / `value()`；`Status::Err("...")` 携带上下文（路径、偏移、LSN、页号）。
- 错误信息是**可观测行为**：测试会匹配错误信息的稳定子串。改文案前先搜 `tests/` 里的匹配。
- 异常只用于故障注入的 `FaultInjector::FaultTriggered`（以及标准库可能抛出的异常）；不要用异常做常规错误传播。
- 固定磁盘布局用 `static_assert(sizeof(...) == ...)` 与 `offsetof` 锁死；缺字段导致与实现不一致时编译期就失败。
- 禁止静默吞错：写路径任何失败都要置错误标志并让 `flush()` 明确报错。

### 持久化协议

- 写入序的正确性先于性能：归档的 `copy → fsync(file) → rename → fsync(dir) → index append → fsync(index) → advance` 只允许留下良性孤儿（文件多、索引少），绝不允许「索引有、文件没有」。
- 页文件是 v3（自带头部 + doublewrite staging 区）；v2 页文件被显式拒绝，无迁移工具。
- 恢复期 Undo 的 I/O 是 32 KiB 块读 + Undo 链窗口预读；`scan_stream()` 是恢复路径的读法（不物化整个区间）。
- `WAL_UNDO_VERIFY=strict|warn|off` 是进程级策略，默认 `strict`。

### 并发与生命周期

- 门闸锁序：`append_gate`（事务性写入共享、`recover()` / `truncate()` 等维护操作独占）→ `maintenance_gate` → pool/coordinator；锁内不做 I/O（检查点曾被独占闸门里的 fsync 饿死，长稳压测 13.5 秒暴露）。
- `lock_manager.h` 与 `buffer_pool.h` 头部的锁纪律是模块不变量，改并发代码前先读头注释。
- 每引擎一份 `TxnRegistry`，刻意不是进程全局单例（同进程多引擎互不干扰）。
- RAII 管理资源：`RecoveryWriterScope`、`RecoveryModeGuard`、目录锁、页存储句柄；持有资源的类删除拷贝构造/赋值。
- 并发场景必须传 `LockManager`；无锁模式只适用于单线程且区间不相交，现在由 Undo 前置校验显式拒绝误用（不再是静默损坏）。

### 诊断环境变量

| 变量 | 作用 |
|------|------|
| `WAL_UNDO_VERIFY` | Undo 前置校验策略 `strict`（默认）/ `warn` / `off` |
| `WAL_DIAG_CKPT` | 检查点分段耗时诊断输出 |
| `WAL_DIAG_NO_MAINT_GATE` | 仅测量用：append 跳过 `maintenance_gate` 共享锁（会打印告警） |
| `WAL_NO_DOUBLEWRITE` | 仅量化用：关闭 doublewrite staging，撕裂不再可修复 |
| `WAL_READ_UNBUFFERED` | 仅 A/B 用：关闭顺序读缓冲 |
| `WAL_POWER_TRACE` | 断电模拟层追踪 |
| `WAL_FUZZ_TRACE` | 模糊测试逐轮打印 seed |
| `WAL_TORN_SEED` | `torn` 测试扰动种子 |
| `WAL_SWEEP_IDS` | 只跑列出的断电点（`"12,47"`） |
| `WAL_META_IGNORE_DIR_SYNC` | `meta` 最坏情况模式：`fsync_dir` 视为空操作 |

诊断开关只用于测量 / 取证，不得作为默认路径或「优化选项」。

## Coding Guidelines / 编码规范

### C++ 风格

- 4 空格缩进；左花括号同行；单语句 `if` / 循环也写花括号（跟随所在文件；新代码统一写花括号）。
- 定宽整数：`uint8_t` / `uint32_t` / `uint64_t` / `int64_t` 等；`Lsn`、`PageId` 是 `uint64_t` 的类型别名，新接口用别名。
- 只读借用用 `const T&`；所有权用 RAII / `std::unique_ptr`。持有 fd / 锁 / 线程的类禁用拷贝。
- 命名：
  - 文件：`snake_case`（`segment_manager.cpp`、`wal_engine.h`）
  - 类型：`PascalCase`（`WalEngine`、`FlushCoordinator`、`LockManager`）
  - 函数 / 方法：`snake_case`（`append`、`flush_dirty`、`record_crc`）；静态工厂用 `PascalCase`（`WalRecord::Make`）
  - 常量：`k` 前缀驼峰（`kNullLsn`、`kFormatVersion`、`kDefaultSegmentCapacity`）
  - 私有成员：尾下划线（`coordinator_`、`segments_`、`registry_`）
  - 枚举值跟随所在文件的局部惯例（`RecordType::BEGIN` 大写、`TxnRunState::kRunning` 与 `WalConsumer::kBackup` 带 `k` 前缀）
- 类布局：`public` 接口在前（构造/析构、公开成员、公开方法），`private` 实现在后，成员变量集中在最后；每段 `public:` / `private:` 单独起段。

### 注释约定

- 注释是中文，`//` 单行或块，重点解释**为什么**与不变量，不复述代码。
- 文件头注释说明该文件的职责；重要约束写进对应头文件的头部（`transaction.h`、`lock_manager.h`、`buffer_pool.h`、`wal_engine.h` 是范例）。
- 不要写与具体改动相关的叙事注释（如「把它改成 +1 修 off-by-one」）——那属于提交信息 / PR 描述。
- 改动代码时同步更新相邻注释与 design 文档；失效注释比没有注释更糟。

### 新增功能清单

1. 先在 `docs/design-c++17.md` 找到对应章节（或新增一节），明确不变量与失败语义；未实现的能力保持 `[未实现]`，不要默认它可用。
2. 实现放 `src/`，公开接口放 `include/wal/`；格式字段配 `static_assert`；新增注入点配 `FAULT_POINT` 与 design §10.2 表。
3. 在 `tests/` 加独立目标并注册进 CMakeLists（含 ASan DLL 列表），新断言先做变异确认能失败。
4. 更新 `docs/design-c++17.md` 的状态标注、`docs/roadmap.md` 对应条目，以及 `README.md` / `README_EN.md`（公开行为或限制变化时）。
5. 跑 `ci/run_checks.sh`（至少 `fast` + 改动对应套件）。

## Navigation Tips / 导航提示

- **入口**：`include/wal/wal_engine.h` + `src/wal_engine.cpp`（门面 / 恢复互斥 / 维护闸门）。
- **恢复编排**：`src/checkpoint.cpp` 的 `recover(wal, pool)`；Analysis 在 `src/analysis.cpp`，Redo/Undo 在 `src/redo.cpp`。
- **写入核心**：`src/flush_coordinator.cpp`（组提交写线程）与 `src/segment_manager.cpp`（最大单文件，段滚动 / 扫描 / 截断 / 恢复定位）。
- **事务与页**：`src/transaction.cpp`、`src/buffer_pool.cpp`、`src/lock_manager.cpp`。
- **维护功能**：`src/retention.cpp`、`src/wal_shipper.cpp`、`src/backup.cpp`、`src/archive.cpp`、`tools/wal_admin.cpp`。
- **找测试**：测试文件名与模块一一对应（`tests/<module>_test.cpp`）；断电注入族看 `tests/powercut_common.h`；测试内注释通常记录了该用例守住的不变量与变异结果。
- **找文档**：先 `docs/source-reading-guide.md` 的模块表定位「设计章节 + 主要测试」，再读 `docs/design-c++17.md` 对应节；历史缺陷搜 `review-correctness.md` / `review-round2.md`。
- **构建目标的注册**：全部在根 `CMakeLists.txt` 里（库 `wal` 的源文件列表、测试目标、`add_test`、超时属性、ASan DLL 复制）。

## 提交与 Pull Request

- **单焦点提交 + conventional 前缀**：一次提交只做一件事，前缀沿用仓库历史（`feat:`、`fix:`、`docs:`、`test:`、`refactor:`、`chore:`、`build:`）。代码与文档更新可以分开提交。
- 提交信息说明动机与判定依据（根因、取证路径、验证结果），不要只写「修复 bug」。
- 不要提交构建产物、测试数据目录（`*_data`、`build*/`）或本地临时文件。
- `.gitignore` **有意**排除以下本地内容，不要提交、不要移除对应规则：`.atomcode/`、`.workbuddy/`、`.ppt_build/`、`WAL引擎技术演讲/`、`wal引擎技术演讲源材料.md`。
- PR 按 `.github/PULL_REQUEST_TEMPLATE.md` 说明：问题背景、根因取证、改动范围、验证命令与结果（含测试计数 / 失败重放 seed / 断电点数）、文档影响；并勾选 / 逐条说明不变量影响（提交持久化、WAL-before-page 与 `page_lsn` / recLSN、LSN 单调与格式 CRC、恢复期写入互斥、保留策略水位）。
- 新增断言需注明已通过变异 / 回退确认能够失败；恢复或写入路径改动需附 `wal_fuzz_test` 结果（失败可重放 seed）；持久化协议改动需附 `wal_powercut_test` 结果。
- 安全漏洞不要公开提 issue，按 [`SECURITY.md`](SECURITY.md) 私有报告。

## Documentation / 文档

- 设计与实现状态：`docs/design-c++17.md`（权威，`[已实现]` / `[未实现]` / `[部分实现]`）
- 后续方向与优先级：`docs/roadmap.md`
- 源码阅读指南：`docs/source-reading-guide.md`
- 正确性审查记录：`review-correctness.md`、`review-round2.md`
- 专项方案：`docs/plan-bufferpool-page-race.md`、`docs/derivative-projects.md`
- 已废弃：`docs/design.md`（不要参考）
- 用户文档：`README.md`（中文）、`README_EN.md`（英文），两者需保持同步更新

## Important Files / 重要文件

- `CMakeLists.txt` — 唯一构建配置：库源文件列表、全部测试目标与 ctest 注册、超时属性、sanitizer 与 ASan DLL 复制
- `ci/run_checks.sh` — 本地 CI 矩阵（全量 / `fast`）
- `.github/workflows/ci.yml` — GitHub Actions：Windows MSVC 矩阵、Ubuntu ASan+UBSan、Ubuntu TSAN
- `docs/design-c++17.md` — 权威设计、实现状态与全部不变量（§2.3）
- `docs/roadmap.md` — 缺口、优先级与验收标准
- `docs/source-reading-guide.md` — 模块地图、六阶段阅读路径、高频易误解点
- `review-correctness.md`、`review-round2.md` — 两轮审查的根因与判定依据
- `include/wal/transaction.h`、`include/wal/buffer_pool.h`、`include/wal/lock_manager.h`、`include/wal/wal_engine.h` — 头注释里写着锁纪律与结构性约束，改并发前必读
- `tests/intentional_leak.h` — 故意泄漏的点名放过宏（`WAL_TEST_ALLOW_LEAK`）
- `tests/powercut_common.h` — 断电 / 撕裂 / 元数据丢失三套件共用的工作负载与判据
- `tests/soak_verdict.h` — soak 判据归因纯函数
- `CONTRIBUTING.md` — 贡献流程、测试有效性要求、按改动范围的验证矩阵
- `.github/PULL_REQUEST_TEMPLATE.md` — PR 必填项与不变量清单
- `.gitignore` — 构建 / 测试数据 / 本地工具目录 / 演讲材料的有意排除规则