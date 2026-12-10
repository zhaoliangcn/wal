# wal

[![ci](https://github.com/zhaoliangcn/wal/actions/workflows/ci.yml/badge.svg)](https://github.com/zhaoliangcn/wal/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

[English](README_EN.md) | 中文

一个以**崩溃一致性**为核心的 C++17 WAL（Write-Ahead Log）引擎设计验证实现。项目围绕 ARIES 的 Analysis / Redo / Undo 链路，落地了段管理、组提交、事务、行锁、检查点、保留策略与复制消费者，并把「静默数据损坏」当作首要防范对象：损坏、缺失、链断裂等场景一律显式失败，而不是返回残缺结果。

> 定位：单写者、事务串行提交、单进程多库隔离的**设计验证实现**。核心崩溃一致性已闭环，但不等于生产级数据库存储引擎。不要把不可再生数据交给它。

## 当前状态

| 领域 | 状态 |
|------|------|
| 写入路径 | `append` → stripe 无锁 ring → 只写连续前缀 → 组提交 `fsync`；`flush(lsn)` 返回 OK 是持久点 |
| 段管理 | 按字节容量滚动、段目录清单、稀疏 LSN 索引、torn-tail 截断、跨段 `truncate` / `discard_before` |
| 恢复 | ARIES Analysis（ATT + 链校验）、Redo / Undo（CLR、DPT 接入）；链断裂时拒绝恢复；Undo 前校验「页当前值 == 待回滚记录的 after-image」，无锁事务误用（回滚会覆盖已提交值）在写 CLR 之前被拒；读路径为 32 KiB 块读 + Undo 链窗口预读（1024 条链的 pread 2064 → 5） |
| 事务与页 | `Transaction`（先日志后页、commit 持久化、abort/CLR）、`BufferPool`（WAL-before-page、recLSN）、`LockManager`（严格 2PL） |
| 检查点与保留 | ATT/DPT 落盘、四维截断、复制消费者 shipper、归档推进 `kBackup` 水位 |
| 备份（离线） | `wal_admin backup / verify / restore / recover`：备份集 = WAL 段（裁到 `valid_bytes`）+ 页文件，不含 manifest/索引（缓存不是真相）；校验逐段字节 CRC + 记录 CRC + 页槽 CRC；恢复后影子模型逐字节一致且 `redo.applied > 0` |
| 归档（按段） | `wal_admin archive / archive-verify`：`<arch>/index.bin`（append-only、逐条 CRC）+ `wal/<seg>.wal`；写入序 copy→fsync→rename→fsync(dir)→索引，崩溃只留孤儿（下次按 CRC adopt），不可能「索引有、文件没有」；归档完成推进 `kBackup` 水位，回收因此被约束在已归档段；判据是「只用归档段 + 页文件 recover 出边界影子」（`redo.applied=39`）。无压缩/加密，不保证独立可恢复 |
| PITR | `wal_admin restore --to-lsn N`（或库内 `backup_restore_to_lsn`）：保留 `lsn < N` 的记录后 `recover`，零引擎改动。判据是「该 LSN 时刻的影子逐字节一致」，含「目标落在事务中间 ⇒ 恢复期 Undo」的用例。**只能落到最后一个检查点之后**——页格式不持久化 page_lsn，页基线只能由检查点的 flush_dirty 推导，更早的目标无法证明安全，因此拒绝 |
| 增量备份 | `wal_admin incremental --wal DIR --base SET --to INC` + `restore-incremental`：**只拷基线末段及其后的 WAL，不拷页**（页由基线提供、redo 补齐，这就是 M4「用重放替代拷贝」的另一次使用）。首段必须整段重拷——基线时刻它被裁到当时的 `valid_bytes`，只拷其后会留下 LSN 断层，引擎重建清单时截断 WAL，后续段静默不可见（probe 取证：撤掉守卫后 `redo.applied=0`）。恢复时校验基线三元组（`end_lsn` / 末段号 / 页 CRC），创建时还要求基线末段是源段的字节前缀（同源证明），接错基线或接错源目录都直接拒绝。单层，不做增量链 |
| 备份（在线） | 库内 `backup_create_online()`（无 CLI：需要引擎句柄）：持 `append_gate` 独占拷段与页，写请求在拷贝期间阻塞；判据是「快照点精确」——恢复后等于 `end_lsn` 时刻的影子。因页状态早到哪一刻不可知，这种备份集**只能整份恢复，不能 PITR** |
| 验证 | 26 个 ctest 目标；故障注入；两进程逐事件断电模拟，三种注入模式（内容丢失 287 点 / 内容撕裂 470 点·staging 修复 602 页·1 次 open 显式拒绝 / 目录项丢失 366 点）；三者静默损坏均为 0；doublewrite 页级自愈（写入放大 2.005×）；长稳压测（4 写线程 + 周期检查点 + 周期回收 + shipper，判据见 design §10.7）；Windows/Linux CI 矩阵 |
| 未覆盖 | 真实断电验证、页文件 v2→v3 迁移工具、增量链与更早时间点、归档压缩/加密、生产监控 |

详见 [`docs/design-c++17.md`](docs/design-c++17.md)（权威设计与实现状态）和 [`docs/roadmap.md`](docs/roadmap.md)（后续方向与优先级）。[`docs/design.md`](docs/design.md) 已废弃，请勿参考。

## 构建与测试

需要 CMake 3.15+、C++17 编译器。故障注入默认关闭，覆盖故障路径时必须显式打开。

```bash
cmake -S . -B build -DENABLE_FAULT_INJECTOR=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

本地全矩阵（Debug/Release × 注入 ON/OFF + ASan，Windows Git Bash / Linux）：

```bash
ci/run_checks.sh          # 全矩阵
ci/run_checks.sh fast     # 只跑 Debug × 注入 ON + ASan
```

GitHub Actions 在 Windows 上跑 MSVC 矩阵，在 Linux 上跑 ASan/UBSan 与 TSAN；TSAN 仅支持 Linux，断电模拟由 Windows 与 ASan 作业覆盖。

## 快速开始

底层 `WalEngine` API 只处理日志字节，不负责页内容：

```cpp
#include <cstring>
#include <string_view>
#include <vector>

#include "wal/wal_engine.h"

using namespace wal;

static std::vector<std::byte> to_body(std::string_view s) {
    std::vector<std::byte> out(s.size());
    std::memcpy(out.data(), s.data(), s.size());
    return out;
}

int main() {
    WalEngine wal(WalOptions{"data/wal"});
    if (!wal.open().ok()) return 1;

    auto b = wal.append(RecordType::BEGIN, 1, kNullLsn, {});
    if (!b.ok()) return 1;
    auto u = wal.append(RecordType::UPDATE, 1, b.value(), to_body("hello"));
    if (!u.ok()) return 1;
    auto c = wal.append(RecordType::COMMIT, 1, u.value(), {});
    if (!c.ok()) return 1;

    // 持久点：返回 OK 表示 COMMIT 及其之前的记录已 fsync。
    if (!wal.flush(c.value()).ok()) return 1;

    // scan 读段文件，只能看到已持久化的记录。
    auto recs = wal.scan(b.value(), c.value() + 1);
    return recs.ok() ? 0 : 1;
}
```

需要修改数据页时，不要手工拼 `UPDATE` body，使用 `Transaction::update()` + `BufferPool`；并发场景必须传入 `LockManager`。约束见 [`include/wal/transaction.h`](include/wal/transaction.h) 与 [`tests/transaction_test.cpp`](tests/transaction_test.cpp)。

同一目录同时只能有一个 `WalEngine`：目录独占锁由 `DirLock` 强制，第二个实例会被明确拒绝。

## 目录结构

```text
include/wal/     公开头文件
src/             引擎实现
tests/           ctest 用例（恢复、故障注入、断电、事务、检查点等）
tests_verify/    定向取证程序
ci/run_checks.sh 本地 CI 矩阵
docs/            设计、路线图、审查与专项方案
.github/         CI 工作流与协作模板
```

## 参与贡献

见 [`CONTRIBUTING.md`](CONTRIBUTING.md)。安全相关问题请按 [`SECURITY.md`](SECURITY.md) 中的方式私有报告，不要在公开 issue 中贴可利用细节。

## 许可证

MIT，见 [`LICENSE`](LICENSE)。
