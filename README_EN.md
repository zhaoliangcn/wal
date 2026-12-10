# wal

[![ci](https://github.com/zhaoliangcn/wal/actions/workflows/ci.yml/badge.svg)](https://github.com/zhaoliangcn/wal/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

中文 | English

A C++17 WAL (Write-Ahead Log) engine design-validation implementation centered on **crash consistency**. It covers the ARIES Analysis / Redo / Undo path, segment management, group commit, transactions, row locks, checkpoints, retention policy, and a replication consumer. Silent data corruption is the primary adversary: corruption, missing files, and broken chains fail explicitly rather than returning partial results.

> Scope: a **design-validation implementation** with a single writer, serialized transaction commits, and single-process multi-database isolation. The core crash-consistency path is complete, but this is not a production-grade database storage engine. Do not store irreplaceable data in it.

## Current status

| Area | Status |
|------|--------|
| Write path | `append` -> striped lock-free ring -> contiguous-prefix write -> group-commit `fsync`; `flush(lsn)` returning OK is the durability point |
| Segment management | Byte-capacity rollover, segment directory manifest, sparse LSN index, torn-tail truncation, cross-segment `truncate` / `discard_before` |
| Recovery | ARIES Analysis (ATT + chain validation), Redo / Undo (CLR, DPT integration); recovery is refused on broken chains; every undo verifies that the page still holds the record's after-image, so a lock-free misuse that would clobber a committed value is refused before its CLR is written; reads use 32 KiB block reads plus windowed prefetch of the undo chain (a 1024-record chain drops from 2064 preads to 5) |
| Transactions and pages | `Transaction` (log-before-page, durable commit, abort/CLR), `BufferPool` (WAL-before-page, recLSN), `LockManager` (strict 2PL) |
| Checkpoint and retention | ATT/DPT persistence, four-dimensional truncation, replication consumer shipper, `kBackup` watermark driven by archiving |
| Offline backup | `wal_admin backup / verify / restore / recover`: a backup set is WAL segments (cut at `valid_bytes`) plus the page file, deliberately without manifest / index sidecars (caches are not the truth); verification covers per-segment byte CRC, record CRCs and page-slot CRCs; the judge is the shadow model being byte-identical **and** `redo.applied > 0` |
| Segment archiving | `wal_admin archive / archive-verify`: `<arch>/index.bin` (append-only, per-entry CRC) plus `wal/<seg>.wal`; write order copy -> fsync -> rename -> fsync(dir) -> index, so a crash leaves only orphan files (adopted on the next run after a CRC match) and can never leave an indexed-but-missing segment; archiving advances the `kBackup` watermark, which is what keeps reclamation behind it; the judge is recovering from archived segments plus the page file alone (`redo.applied=39`). Store-only, not independently restorable |
| PITR | `wal_admin restore --to-lsn N` (or `backup_restore_to_lsn` in-process): keep records with `lsn < N` then `recover`; zero engine changes. The judge is the shadow model at that exact LSN being byte-identical, including a case where the target falls **inside** a transaction so recovery must undo it. Targets are limited to points **after the last checkpoint**: the page format deliberately does not persist `page_lsn`, so the only derivable page baseline comes from the checkpoint's `flush_dirty`, and earlier targets cannot be proven safe |
| Incremental backup | `wal_admin incremental --wal DIR --base SET --to INC` plus `restore-incremental`: **copies only the base's last segment and everything after it, no page file** (pages come from the base and redo fills the rest — the same "replace copying with replay" idea as PITR). The first segment must be recopied in full: at base time it was cut at that moment's `valid_bytes`, so skipping it leaves an LSN gap, and the engine truncates the WAL at that gap when rebuilding the manifest, making every later segment silently invisible (probe evidence: with the guards removed, `redo.applied=0`). Restore verifies a base identity triple (`end_lsn` / last segment number / page CRC), and creation additionally requires the base's last segment to be a byte prefix of the same segment in the source (proof of common origin), so both a wrong base and a wrong source database are refused. Single-level; no incremental chains |
| Online backup | `backup_create_online()` in-process only (no CLI: it needs an open engine handle): holds the `append_gate` exclusively while copying segments and pages, so writers stall for the duration. The judge is snapshot precision: the restored database equals the shadow at `end_lsn` (inclusive). Because the exact page state is not persisted, such a set can only be fully restored, never PITR'd |
| Validation | 26 ctest targets; fault injection; two-process per-event power-cut simulation with three injection modes (287 lost-write / 470 torn-write cut points with 602 pages repaired from staging and 1 explicit open rejection / 366 metadata-loss cut points); zero silent corruption in all three; doublewrite page self-healing (2.005x write amplification); Windows/Linux CI matrix |
| Not covered | Real power-loss validation, page-file v2-v3 migration tool, incremental chains and earlier recovery points, archive compression/encryption, production monitoring |

See [`docs/design-c++17.md`](docs/design-c++17.md) for the authoritative design and implementation status, and [`docs/roadmap.md`](docs/roadmap.md) for known gaps and priorities. [`docs/design.md`](docs/design.md) is deprecated; do not rely on it.

## Build and test

Requires CMake 3.15+ and a C++17 compiler. Fault injection is off by default; enable it explicitly to cover fault paths.

```bash
cmake -S . -B build -DENABLE_FAULT_INJECTOR=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

Local full matrix (Debug/Release x injection ON/OFF + ASan, Windows Git Bash / Linux):

```bash
ci/run_checks.sh          # full matrix
ci/run_checks.sh fast     # Debug x injection ON + ASan only
```

GitHub Actions runs the MSVC matrix on Windows, and ASan/UBSan plus TSAN on Linux. TSAN is Linux-only; the power-cut path is covered by the Windows and ASan jobs.

## Quick start

The low-level `WalEngine` API deals with log bytes only; it does not manage page contents:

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

    // Durability point: OK means COMMIT and all preceding records are fsynced.
    if (!wal.flush(c.value()).ok()) return 1;

    // scan reads segment files, so only flushed records are visible.
    auto recs = wal.scan(b.value(), c.value() + 1);
    return recs.ok() ? 0 : 1;
}
```

To modify data pages, do not hand-build `UPDATE` bodies. Use `Transaction::update()` with `BufferPool`, and pass a `LockManager` in concurrent scenarios. See [`include/wal/transaction.h`](include/wal/transaction.h) and [`tests/transaction_test.cpp`](tests/transaction_test.cpp).

Only one `WalEngine` may point at a directory at a time: `DirLock` enforces exclusive directory access and explicitly rejects a second instance.

## Repository layout

```text
include/wal/     Public headers
src/             Engine implementation
tests/           ctest cases (recovery, fault injection, power-cut, transactions, checkpoints, etc.)
tests_verify/    Focused verification programs
ci/run_checks.sh Local CI matrix
docs/            Design, roadmap, reviews, and focused plans
.github/         CI workflow and collaboration templates
```

## Contributing

See [`CONTRIBUTING.md`](CONTRIBUTING.md). Report security issues privately as described in [`SECURITY.md`](SECURITY.md); do not post exploit details in public issues.

## License

MIT. See [`LICENSE`](LICENSE).
