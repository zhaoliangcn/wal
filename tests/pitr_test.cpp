// pitr_test.cpp —— M4「恢复到指定 LSN」的判据
//
// 判据不是「restore_to_lsn 返回 ok」，而是三件事同时成立：
//
//   1. 恢复后的每一页与**该 LSN 时刻的影子**逐字节一致；
//   2. WAL 里最后一条记录确实 < 目标（证据：applied_until 精确等于预期那条）；
//   3. redo 真的放了记录（否则说明页文件已经是最新，测的就不是重放）。
//
// 关键用例是**目标落在事务中间**：只保留 UPDATE、丢掉 COMMIT，恢复期 Undo
// 必须把这个 loser 回滚掉。这条同时验证「截断点选对了」与「截断后的 WAL
// 仍自洽到可以 analyze + undo」—— 只测「截在提交之后」会把两者都漏掉。
//
// 负向判据围绕一条**不可验证**的前提（页基线，见 backup.h）：页格式刻意不
// 持久化 page_lsn，所以「页是否晚于目标」无法从磁盘验证；唯一可推导的基线
// 是 create_checkpoint 末尾的 flush_dirty（页正好停在 checkpoint_lsn）。
// 因此 `to_lsn <= checkpoint_lsn` 必须拒绝，而不是尽力而为；超过 WAL 末尾
// 同样拒绝，否则会静默返回一个比要求更旧的状态。
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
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

constexpr size_t kPageCount = 8;
constexpr size_t kRounds = 6;
constexpr uint32_t kValueLen = 16;

std::vector<char> value_of(size_t round, size_t page) {
    std::vector<char> v(kValueLen, 0);
    std::snprintf(v.data(), kValueLen, "R%03zu-P%02zu", round, page);
    return v;
}

struct Step {
    size_t page;
    size_t round;
    Lsn commit_lsn;
};

// 写负载：每轮对每页一个事务。检查点在**第 3 轮开始前**——于是页文件停在
// 第 2 轮结束的状态，而 WAL 继续到第 6 轮，两者的差额正是 PITR 要重放的段。
bool run_workload(const std::string& dir, std::vector<Step>* steps,
                  Lsn* mid_update_lsn) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    WalEngine wal(WalOptions{dir, 2048});  // 小段容量：强制多段滚动
    if (!wal.open().ok()) return false;
    BufferPool pool(
        std::unique_ptr<PageStore>(new FilePageStore(dir + "/pages.dat")),
        BufferPoolOptions{64});

    std::vector<std::vector<char>> cur(kPageCount + 1,
                                       std::vector<char>(kValueLen, 0));
    for (size_t r = 0; r < kRounds; ++r) {
        if (r == 3) {
            if (!create_checkpoint(wal, pool).ok()) return false;
        }
        for (size_t p = 1; p <= kPageCount; ++p) {
            auto id = allocate_txn_id();
            if (!id.ok()) return false;
            Transaction t(wal, pool, id.value());
            if (!t.begin().ok()) return false;
            const std::vector<char> newv = value_of(r, p);
            if (!t.update(p, 0, cur[p].data(), kValueLen, newv.data()).ok()) {
                return false;
            }
            // 第 4 轮第 1 页这个事务的 UPDATE LSN：用来造「目标落在 BEGIN
            // 与 COMMIT 之间」，验证恢复期 Undo 把 loser 回滚掉。
            if (r == 4 && p == 1 && mid_update_lsn != nullptr) {
                *mid_update_lsn = t.last_lsn();
            }
            if (!t.commit().ok()) return false;
            // commit() 之后 last_lsn 就是 COMMIT 记录
            steps->push_back(Step{p, r, t.last_lsn()});
            std::memcpy(cur[p].data(), newv.data(), kValueLen);
        }
    }
    return true;
}

// 该 LSN 时刻的影子：只应用「COMMIT 记录 < lsn」的事务。
std::vector<std::vector<char>> shadow_at(const std::vector<Step>& steps, Lsn lsn) {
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

// 恢复并逐页比对。返回 redo.applied；-1 表示失败（原因已打印）。
long recover_and_compare(const std::string& dir,
                         const std::vector<std::vector<char>>& shadow,
                         bool* used_checkpoint) {
    WalEngine wal(WalOptions{dir, 0});
    if (!wal.open().ok()) {
        std::fprintf(stderr, "open failed: %s\n", dir.c_str());
        return -1;
    }
    BufferPool pool(
        std::unique_ptr<PageStore>(new FilePageStore(dir + "/pages.dat")),
        BufferPoolOptions{256});
    const Result<RecoveryReport> rep = recover(wal, pool);
    if (!rep.ok()) {
        std::fprintf(stderr, "recover failed: %s\n", rep.error().c_str());
        return -1;
    }
    if (used_checkpoint != nullptr) *used_checkpoint = rep.value().used_checkpoint;
    for (size_t p = 1; p <= kPageCount; ++p) {
        auto got = pool.peek_bytes(p, 0, kPageSize);
        if (!got.ok()) {
            std::fprintf(stderr, "peek page %zu failed: %s\n", p,
                         got.error().c_str());
            return -1;
        }
        if (std::memcmp(got.value().data(), shadow[p].data(), kPageSize) != 0) {
            std::fprintf(stderr, "page %zu differs from the shadow at this LSN\n", p);
            return -1;
        }
    }
    return static_cast<long>(rep.value().redo.applied);
}

void clean_dir(const std::string& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
}

}  // namespace

int main(int argc, char** argv) {
    const std::string base = argc > 1 ? argv[1] : "pitr_data";
    const std::string src = base + "/src";
    const std::string set = base + "/set";

    clean_dir(base);
    std::error_code ec;
    fs::create_directories(base, ec);

    std::vector<Step> steps;
    Lsn mid_update_lsn = kNullLsn;
    CHECK_MSG(run_workload(src, &steps, &mid_update_lsn), "workload 应成功");
    CHECK(mid_update_lsn != kNullLsn);

    BackupOptions bo;
    bo.source_dir = src;
    bo.dest_dir = set;
    bo.page_file = src + "/pages.dat";
    const Result<BackupReport> brep = backup_create(bo);
    CHECK_MSG(brep.ok(), brep.ok() ? "" : brep.error());
    if (!brep.ok()) {
        std::fprintf(stderr, "fatal: cannot continue without a backup set\n");
        return 1;
    }
    const Lsn ckpt = brep.value().checkpoint_lsn;
    const Lsn end = brep.value().end_lsn;
    std::printf("set: checkpoint=%llu end=%llu records=%llu segments=%zu\n",
                static_cast<unsigned long long>(ckpt),
                static_cast<unsigned long long>(end),
                static_cast<unsigned long long>(brep.value().records),
                brep.value().segments);
    CHECK(ckpt != kNullLsn);
    // 页基线必须严格早于 WAL 末尾，否则这套判据退化成「备份集内 PITR 无事可做」
    CHECK_MSG(end > ckpt, "WAL 末尾应晚于检查点，否则 PITR 无用例可测");

    // ---- 1. 目标 = 第 3 轮最后一个 COMMIT + 1（截在事务边界上） ----
    {
        Lsn last_commit_r3 = kNullLsn;
        for (const Step& s : steps) {
            if (s.round == 3) last_commit_r3 = s.commit_lsn;
        }
        CHECK(last_commit_r3 != kNullLsn);
        const Lsn target = last_commit_r3 + 1;

        const std::string dst = base + "/dst_round3";
        PitrOptions po;
        po.to_lsn = target;
        const Result<PitrReport> rep = backup_restore_to_lsn(set, dst, po);
        CHECK_MSG(rep.ok(), rep.ok() ? "" : rep.error());
        if (rep.ok()) {
            // 截断点必须精确：最后一条记录就是第 3 轮那个 COMMIT
            CHECK_MSG(rep.value().applied_until == last_commit_r3,
                      "applied_until=" + std::to_string(rep.value().applied_until) +
                          " 应等于 " + std::to_string(last_commit_r3));
            CHECK(rep.value().applied_until < target);
            CHECK(rep.value().checkpoint_lsn == ckpt);
            CHECK(rep.value().segments_dropped >= 1);
            std::printf(
                "pitr round3: target=%llu applied_until=%llu segments=%zu "
                "dropped=%zu\n",
                static_cast<unsigned long long>(rep.value().requested_lsn),
                static_cast<unsigned long long>(rep.value().applied_until),
                rep.value().segments, rep.value().segments_dropped);
        }

        bool used_ckpt = false;
        const long applied = recover_and_compare(dst, shadow_at(steps, target), &used_ckpt);
        CHECK_MSG(applied > 0, "redo applied 应为正数（否则没验证到重放）");
        CHECK_MSG(used_ckpt, "截断后仍应能用检查点恢复");
        std::printf("pitr round3: recover redo_applied=%ld used_checkpoint=%d\n",
                    applied, used_ckpt ? 1 : 0);
    }

    // ---- 2. 目标落在事务中间：UPDATE 保留、COMMIT 丢弃 → 必须 undo ----
    {
        const Lsn target = mid_update_lsn + 1;
        const std::string dst = base + "/dst_midtxn";
        PitrOptions po;
        po.to_lsn = target;
        const Result<PitrReport> rep = backup_restore_to_lsn(set, dst, po);
        CHECK_MSG(rep.ok(), rep.ok() ? "" : rep.error());
        if (rep.ok()) {
            // 截断点精确到那条 UPDATE 记录本身
            CHECK_MSG(rep.value().applied_until == mid_update_lsn,
                      "applied_until=" + std::to_string(rep.value().applied_until) +
                          " 应等于 UPDATE 记录 " + std::to_string(mid_update_lsn));
        }

        // 该事务的 COMMIT >= target，所以影子里**不应**有它；它的 UPDATE 在
        // WAL 里，靠恢复期 Undo 撤销。比对的是「第 3 轮结束」的状态。
        bool used_ckpt = false;
        const long applied =
            recover_and_compare(dst, shadow_at(steps, target), &used_ckpt);
        CHECK_MSG(applied > 0, "中间截断也必须真的重放过记录");
        CHECK_MSG(used_ckpt, "截断后仍应能用检查点恢复");
        std::printf("pitr mid-txn: target=%llu update=%llu redo_applied=%ld\n",
                    static_cast<unsigned long long>(target),
                    static_cast<unsigned long long>(mid_update_lsn), applied);
    }

    // ---- 3. 边界：target == end + 1 是「整份还原」，必须给出 warning ----
    {
        const std::string dst = base + "/dst_end";
        PitrOptions po;
        po.to_lsn = end + 1;
        const Result<PitrReport> rep = backup_restore_to_lsn(set, dst, po);
        CHECK_MSG(rep.ok(), rep.ok() ? "" : rep.error());
        if (rep.ok()) {
            CHECK(rep.value().segments_dropped == 0);
            CHECK_MSG(!rep.value().warnings.empty(),
                      "target == end+1 时没有截断，必须告警而不是静默当成 PITR");
        }
        bool used_ckpt = false;
        const long applied = recover_and_compare(dst, shadow_at(steps, end + 1), &used_ckpt);
        CHECK(applied > 0);
        std::printf("pitr end: redo_applied=%ld warnings=%zu\n", applied,
                    rep.ok() ? rep.value().warnings.size() : 0);
    }

    // ---- 4. 负向：目标不晚于检查点 → 拒绝（页可能已晚于目标） ----
    {
        PitrOptions po;
        po.to_lsn = ckpt;  // 等于检查点：页正好停在这里，重放无法倒退
        const Result<PitrReport> rep =
            backup_restore_to_lsn(set, base + "/dst_bad_ckpt", po);
        CHECK_MSG(!rep.ok(), "to_lsn == checkpoint 必须被拒绝");
        if (!rep.ok()) {
            std::printf("negative(ckpt): %s\n", rep.error().c_str());
            CHECK(rep.error().find("checkpoint") != std::string::npos);
        }
        po.to_lsn = ckpt - 1;
        const Result<PitrReport> rep2 =
            backup_restore_to_lsn(set, base + "/dst_bad_ckpt2", po);
        CHECK_MSG(!rep2.ok(), "to_lsn < checkpoint 必须被拒绝");
    }

    // ---- 5. 负向：0 与「超出 WAL 末尾」 ----
    {
        PitrOptions po;
        po.to_lsn = kNullLsn;
        const Result<PitrReport> rep =
            backup_restore_to_lsn(set, base + "/dst_zero", po);
        CHECK_MSG(!rep.ok(), "to_lsn == 0 必须被拒绝");

        po.to_lsn = end + 5;
        const Result<PitrReport> rep2 =
            backup_restore_to_lsn(set, base + "/dst_beyond", po);
        CHECK_MSG(!rep2.ok(), "超出 WAL 末尾必须被拒绝");
        if (!rep2.ok()) {
            std::printf("negative(beyond): %s\n", rep2.error().c_str());
            CHECK(rep2.error().find("beyond") != std::string::npos);
        }
    }

    // ---- 6. 目标目录非空且未 overwrite → 拒绝（与 restore 一致） ----
    {
        PitrOptions po;
        po.to_lsn = end + 1;
        po.overwrite = false;
        const Result<PitrReport> first =
            backup_restore_to_lsn(set, base + "/dst_nonempty", po);
        CHECK(first.ok());
        const Result<PitrReport> second =
            backup_restore_to_lsn(set, base + "/dst_nonempty", po);
        CHECK_MSG(!second.ok(), "非空目标目录必须拒绝");
        po.overwrite = true;
        const Result<PitrReport> third =
            backup_restore_to_lsn(set, base + "/dst_nonempty", po);
        CHECK_MSG(third.ok(), third.ok() ? "" : third.error());
    }

    if (failures == 0) {
        std::printf("pitr_test: all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "pitr_test: %d check(s) failed\n", failures);
    return 1;
}
