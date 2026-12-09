// online_backup_test.cpp —— M3「在线备份」的判据
//
// 离线备份的判据是「备份集能恢复出一致的库」，在线备份多一条：
//
//   **备份快照点必须精确**。写完的字节要等于 `meta.end_lsn` 那一刻的影子：
//   提交早于快照点的事务全在，晚于的（哪怕它的 UPDATE 已经进了 WAL）必须被
//   恢复期 Undo 掉。差一条记录，备份就是「某个说不清的时刻」。
//
// 做法：一个写线程持续提交事务（每事务改一页，记录 COMMIT 的 LSN），主线程
// 在它跑着的时候调 `backup_create_online`，然后恢复并逐字节比对影子。
// 同时验证写入**确实在备份之后继续**（存在 commit_lsn > end_lsn 的事务），
// 否则这条用例退化成「先停写再备份」，测的不是在线路径。
//
// 负向判据：
//   · 引擎没打开 → 拒绝
//   · 目标目录非空 → 拒绝
//   · 对在线备份集做 PITR → 拒绝（页停在 end_lsn，更早的目标到不了）
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "wal/backup.h"
#include "wal/buffer_pool.h"
#include "wal/checkpoint.h"
#include "wal/transaction.h"
#include "wal/wal_engine.h"
#include "wal/wal_io.h"

using namespace wal;

namespace {

namespace fs = std::filesystem;

int failures = 0;

#define CHECK(cond)                                             \
    do {                                                        \
        if (!(cond)) {                                          \
            std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", \
                         __FILE__, __LINE__, #cond);            \
            ++failures;                                         \
        }                                                       \
    } while (0)

#define CHECK_MSG(cond, msg)                                         \
    do {                                                             \
        if (!(cond)) {                                               \
            std::fprintf(stderr, "CHECK failed at %s:%d: %s (%s)\n",  \
                         __FILE__, __LINE__, #cond,                   \
                         std::string(msg).c_str());                   \
            ++failures;                                              \
        }                                                            \
    } while (0)

constexpr size_t kPageCount = 4;
constexpr uint32_t kValueLen = 16;
constexpr size_t kStopAfterRounds = 400;

std::vector<char> value_of(size_t round, size_t page) {
    std::vector<char> v(kValueLen, 0);
    std::snprintf(v.data(), kValueLen, "N%04zu-P%02zu", round, page);
    return v;
}

struct Step {
    size_t page;
    size_t round;
    Lsn commit_lsn;
};

// 该 LSN 时刻的影子：只应用「COMMIT < lsn」的事务。
std::vector<std::vector<char>> shadow_before(const std::vector<Step>& steps,
                                             Lsn lsn) {
    std::vector<std::vector<char>> sh(kPageCount + 1,
                                      std::vector<char>(kPageSize, 0));
    for (const Step& s : steps) {
        if (s.commit_lsn < lsn) {
            const std::vector<char> v = value_of(s.round, s.page);
            std::memcpy(sh[s.page].data(), v.data(), kValueLen);
        }
    }
    return sh;
}

void clean_dir(const std::string& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
}

bool compare_after_recover(const std::string& dir,
                           const std::vector<std::vector<char>>& shadow,
                           long* redo_applied, bool* used_ckpt) {
    WalEngine wal(WalOptions{dir, 0});
    if (!wal.open().ok()) {
        std::fprintf(stderr, "open failed: %s\n", dir.c_str());
        return false;
    }
    BufferPool pool(
        std::unique_ptr<PageStore>(new FilePageStore(dir + "/pages.dat")),
        BufferPoolOptions{256});
    const Result<RecoveryReport> rep = recover(wal, pool);
    if (!rep.ok()) {
        std::fprintf(stderr, "recover failed: %s\n", rep.error().c_str());
        return false;
    }
    *redo_applied = static_cast<long>(rep.value().redo.applied);
    *used_ckpt = rep.value().used_checkpoint;
    for (size_t p = 1; p <= kPageCount; ++p) {
        auto got = pool.peek_bytes(p, 0, kPageSize);
        if (!got.ok()) {
            std::fprintf(stderr, "peek page %zu failed: %s\n", p,
                         got.error().c_str());
            return false;
        }
        if (std::memcmp(got.value().data(), shadow[p].data(), kPageSize) != 0) {
            std::fprintf(stderr,
                         "page %zu differs: the online snapshot point is not "
                         "the LSN recorded in meta\n",
                         p);
            return false;
        }
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string base = argc > 1 ? argv[1] : "online_data";
    const std::string live = base + "/live";
    const std::string set = base + "/set";

    clean_dir(base);
    std::error_code ec;
    fs::create_directories(live, ec);

    std::vector<Step> steps;
    BackupReport brep;

    // ---- 1. 引擎活着，边写边备 ----
    {
        // 小段容量：让备份必须跨多个段（当前段在写、已封闭段在拷）
        WalEngine wal(WalOptions{live, 768});
        CHECK_MSG(wal.open().ok(), "engine open 应成功");
        BufferPool pool(
            std::unique_ptr<PageStore>(new FilePageStore(live + "/pages.dat")),
            BufferPoolOptions{64});

        // 先落一个检查点，否则备份集不可独立恢复（recover 需要检查点）
        CHECK_MSG(create_checkpoint(wal, pool).ok(), "启动检查点应成功");

        std::atomic<bool> stop{false};
        std::atomic<size_t> rounds_done{0};

        std::thread writer([&] {
            std::vector<std::vector<char>> cur(kPageCount + 1,
                                               std::vector<char>(kValueLen, 0));
            size_t r = 0;
            while (!stop.load(std::memory_order_relaxed) &&
                   r < kStopAfterRounds) {
                for (size_t p = 1; p <= kPageCount; ++p) {
                    if (stop.load(std::memory_order_relaxed)) break;
                    auto id = allocate_txn_id();
                    if (!id.ok()) return;
                    Transaction t(wal, pool, id.value());
                    if (!t.begin().ok()) return;
                    const std::vector<char> newv = value_of(r, p);
                    if (!t.update(p, 0, cur[p].data(), kValueLen, newv.data()).ok()) {
                        return;
                    }
                    if (!t.commit().ok()) return;
                    std::memcpy(cur[p].data(), newv.data(), kValueLen);
                    steps.push_back(Step{p, r, t.last_lsn()});
                }
                ++r;
                rounds_done.store(r, std::memory_order_relaxed);
            }
        });

        // 等写入真正开始（至少一轮），再备份：这样 end_lsn 落在写入中间
        for (int i = 0; i < 400 && rounds_done.load() < 2; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK_MSG(rounds_done.load() >= 2, "写线程应在备份前已经开跑");

        OnlineBackupOptions obo;
        obo.dest_dir = set;
        obo.page_file = live + "/pages.dat";
        const Result<BackupReport> r = backup_create_online(wal, pool, obo);
        CHECK_MSG(r.ok(), r.ok() ? "" : r.error());
        if (r.ok()) brep = r.value();

        // 备份之后写入必须还能继续（否则闸门没放开，或备份其实是停写备份）
        const size_t at_backup = rounds_done.load();
        for (int i = 0; i < 400 && rounds_done.load() == at_backup; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK_MSG(rounds_done.load() > at_backup,
                  "备份后写线程应继续推进（否则没测到在线路径）");

        stop.store(true, std::memory_order_relaxed);
        writer.join();
    }

    CHECK_MSG(brep.segments >= 2,
              "在线备份应跨多个段（当前段 + 已封闭段），实际 " +
                  std::to_string(brep.segments));
    std::printf(
        "online set: segments=%zu records=%llu end_lsn=%llu checkpoint=%llu "
        "steps=%zu warnings=%zu\n",
        brep.segments, static_cast<unsigned long long>(brep.records),
        static_cast<unsigned long long>(brep.end_lsn),
        static_cast<unsigned long long>(brep.checkpoint_lsn), steps.size(),
        brep.warnings.size());
    CHECK_MSG(!brep.warnings.empty(), "在线备份必须报告「拷贝期间阻塞写入」");

    // 写入确实跨越了快照点：既有早于 end_lsn 的提交，也有晚于的
    {
        size_t before = 0;
        size_t after = 0;
        for (const Step& s : steps) {
            if (s.commit_lsn <= brep.end_lsn) ++before;
            else ++after;
        }
        std::printf("online set: commits before=%zu after=%zu\n", before, after);
        CHECK_MSG(before > 0, "快照点之前应有已提交事务");
        CHECK_MSG(after > 0, "快照点之后应还有提交（证明备份期间写入未被全部吞掉）");
    }

    // ---- 2. 校验 + 整份恢复 + 逐字节比对（快照点 = end_lsn 含端点） ----
    {
        const Result<VerifyReport> v = backup_verify(set);
        CHECK_MSG(v.ok(), v.ok() ? "" : v.error());

        const Result<BackupMeta> m = backup_read_meta(set);
        CHECK_MSG(m.ok(), m.ok() ? "" : m.error());
        if (m.ok()) {
            CHECK_MSG(m.value().online, "meta 必须标记为在线备份");
            CHECK(m.value().end_lsn == brep.end_lsn);
        }

        const std::string dst = base + "/dst";
        const Result<RestoreReport> rr = backup_restore(set, dst, false);
        CHECK_MSG(rr.ok(), rr.ok() ? "" : rr.error());

        long applied = 0;
        bool used = false;
        // end_lsn 是**含端点**的记录上界：影子里应包含 commit == end_lsn 的事务
        CHECK_MSG(compare_after_recover(dst, shadow_before(steps, brep.end_lsn + 1),
                                        &applied, &used),
                  "在线备份恢复后应与 end_lsn 时刻的影子一致");
        CHECK_MSG(applied > 0, "redo 应有记录（否则没验证到重放）");
        std::printf("online set: recover redo_applied=%ld used_checkpoint=%d\n",
                    applied, used ? 1 : 0);
    }

    // ---- 3. 负向：对在线备份集做 PITR → 拒绝 ----
    {
        PitrOptions po;
        po.to_lsn = brep.end_lsn;  // 页正好停在 end_lsn，更早的目标不可达
        const Result<PitrReport> r =
            backup_restore_to_lsn(set, base + "/dst_pitr", po);
        CHECK_MSG(!r.ok(), "在线备份集必须拒绝 PITR");
        if (!r.ok()) {
            std::printf("negative(pitr-online): %s\n", r.error().c_str());
            CHECK(r.error().find("online") != std::string::npos);
        }
        // end+1 = 整份还原，允许（等于普通 restore）
        po.to_lsn = brep.end_lsn + 1;
        const Result<PitrReport> r2 =
            backup_restore_to_lsn(set, base + "/dst_pitr_full", po);
        CHECK_MSG(r2.ok(), r2.ok() ? "" : r2.error());
    }

    // ---- 4. 负向：目标目录非空 / 引擎未打开 ----
    {
        OnlineBackupOptions obo;
        obo.dest_dir = set;  // 已经存在且非空
        obo.page_file = live + "/pages.dat";
        WalEngine wal(WalOptions{live, 768});
        CHECK_MSG(wal.open().ok(), "open 应成功");
        BufferPool pool(
            std::unique_ptr<PageStore>(new FilePageStore(live + "/pages.dat")),
            BufferPoolOptions{64});
        const Result<BackupReport> r = backup_create_online(wal, pool, obo);
        CHECK_MSG(!r.ok(), "非空目标目录必须拒绝");

        WalEngine closed(WalOptions{base + "/never_opened", 4096});
        BufferPool pool2(
            std::unique_ptr<PageStore>(new FilePageStore(base + "/p2.dat")),
            BufferPoolOptions{8});
        OnlineBackupOptions obo2;
        obo2.dest_dir = base + "/dst_closed";
        const Result<BackupReport> r2 = backup_create_online(closed, pool2, obo2);
        CHECK_MSG(!r2.ok(), "未打开的引擎必须拒绝");
    }

    if (failures == 0) {
        std::printf("online_backup_test: all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "online_backup_test: %d check(s) failed\n", failures);
    return 1;
}
