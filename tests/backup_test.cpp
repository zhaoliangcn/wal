// backup_test.cpp —— 备份集（M1：离线）的判据
//
// 一条主判据 + 五条负向判据。主判据是**影子模型逐字节一致**：
//
//   写负载（已知影子） → 关引擎 → backup → verify → restore → open+recover
//   → 逐页与影子比对
//
// 「恢复成功」本身不算证据——恢复可以成功而页上是旧值（redo 起点算错）或
// 零页（页文件没拷）。所以判据必须落到字节。
//
// 负向判据覆盖「不静默接受」的四条路：
//   · 段在 meta 里但文件不在      → verify 必须失败
//   · 记录字节被翻转              → verify 必须失败（CRC，不是当成 torn 尾）
//   · 页槽字节被翻转              → verify 必须失败
//   · 源仍在被引擎占用            → backup 必须失败（DirLock）
// 以及两类「声明式降级」：
//   · 无检查点 → 默认拒绝；显式放行后 restore 必须仍然拒绝（不可独立恢复）
//   · 目标目录非空 → 无 overwrite 必须拒绝
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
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

namespace fs = std::filesystem;

void clean_dir(const std::string& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    if (ec) {
        std::fprintf(stderr, "cannot clean %s: %s\n", dir.c_str(), ec.message().c_str());
        ++failures;
    }
}

constexpr size_t kPageCount = 8;
constexpr uint32_t kValueLen = 16;

// 影子模型：第 i 项是第 i+1 页的 4096 字节
std::vector<std::vector<char>> make_shadow() {
    return std::vector<std::vector<char>>(kPageCount + 1,
                                          std::vector<char>(kPageSize, 0));
}

std::vector<char> value_of(size_t round, size_t page) {
    std::vector<char> v(kValueLen, 0);
    std::snprintf(v.data(), kValueLen, "R%03zu-P%02zu", round, page);
    return v;
}

// 写负载：每轮对每页做一个事务（BEGIN/UPDATE/COMMIT）。
//
// `leave_tail_unflushed` 决定这个负载是否**故意让页文件落后于 WAL**：
//   · false —— 末尾建检查点（检查点内部刷脏页），页文件 = 最终状态。
//     此时恢复只需要从检查点起做 analysis，redo 一条都不用放。这种备份集
//     只证明了「页拷对了」，**没有**证明「备份集里的 WAL 段是完整可用的」。
//   · true  —— 只在中途建一次检查点，之后继续写但不刷页。页文件停在检查点
//     那一刻，恢复必须靠备份集里的 WAL 把后续更新重放出来。
// 主判据用 true：备份的核心风险是「WAL 段少了一段/少了一截而没人发现」，
// 只有 redo 真的放了东西，这条才被验证到。
bool run_workload(const std::string& dir, std::vector<std::vector<char>>* shadow,
                  size_t rounds, bool leave_tail_unflushed) {
    WalEngine wal(WalOptions{dir, 2048});  // 小段容量：强制多次滚动
    if (!wal.open().ok()) return false;
    BufferPool pool(
        std::unique_ptr<PageStore>(new FilePageStore(dir + "/pages.dat")),
        BufferPoolOptions{64});

    const size_t ckpt_round = leave_tail_unflushed ? 2 : rounds - 1;
    for (size_t r = 0; r < rounds; ++r) {
        for (size_t p = 1; p <= kPageCount; ++p) {
            auto id = allocate_txn_id();
            if (!id.ok()) return false;
            Transaction t(wal, pool, id.value());
            if (!t.begin().ok()) return false;
            const std::vector<char> oldv((*shadow)[p].begin(),
                                         (*shadow)[p].begin() + kValueLen);
            const std::vector<char> newv = value_of(r, p);
            const Status u = t.update(p, 0, oldv.data(), kValueLen, newv.data());
            if (!u.ok()) return false;
            if (!t.commit().ok()) return false;
            std::memcpy((*shadow)[p].data(), newv.data(), kValueLen);
        }
        if (r == ckpt_round) {
            if (!create_checkpoint(wal, pool).ok()) return false;
        }
    }
    // 只在「页文件可以等于最终状态」的场景下补最后一次检查点。
    // leave_tail_unflushed 时**不刷页**：让 pages.dat 停在 ckpt_round。
    if (!leave_tail_unflushed) {
        if (!create_checkpoint(wal, pool).ok()) return false;
        return pool.flush_dirty(wal).ok();
    }
    return true;
}

bool flip_byte(const std::string& path, uint64_t off) {
    const int fd = io::open_rw(path.c_str());
    if (fd < 0) return false;
    std::byte b{};
    if (io::pread(fd, &b, 1, off) != 1) {
        io::close(fd);
        return false;
    }
    b = static_cast<std::byte>(std::to_integer<unsigned char>(b) ^ 0xFFu);
    const bool ok = io::pwrite(fd, &b, 1, off) == 1;
    io::fsync(fd);
    io::close(fd);
    return ok;
}

bool copy_tree(const std::string& from, const std::string& to) {
    std::error_code ec;
    fs::copy(from, to, fs::copy_options::recursive | fs::copy_options::overwrite_existing,
             ec);
    return !ec;
}

std::string first_segment_of(const std::string& set) {
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(set + "/wal", ec)) {
        const std::string name = e.path().filename().string();
        if (name.size() == 20 && name.compare(16, 4, ".wal") == 0) {
            return e.path().string();
        }
    }
    return {};
}

std::vector<std::string> segments_of(const std::string& set) {
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(set + "/wal", ec)) {
        const std::string name = e.path().filename().string();
        if (name.size() == 20 && name.compare(16, 4, ".wal") == 0) {
            out.push_back(e.path().string());
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

// 在还原后的目录上跑一次完整恢复，并逐页与影子比对。
bool recover_and_compare(const std::string& dir,
                         const std::vector<std::vector<char>>& shadow) {
    WalEngine wal(WalOptions{dir, 2048});
    if (!wal.open().ok()) return false;
    BufferPool pool(
        std::unique_ptr<PageStore>(new FilePageStore(dir + "/pages.dat")),
        BufferPoolOptions{64});
    const Result<RecoveryReport> rep = recover(wal, pool);
    if (!rep.ok()) {
        std::fprintf(stderr, "recover failed: %s\n", rep.error().c_str());
        return false;
    }
    if (!rep.value().used_checkpoint) {
        std::fprintf(stderr, "recover did not use a checkpoint\n");
        return false;
    }
    // 页文件停在最后一次刷盘的位置（检查点会刷页，但 DPT 在刷盘**之前**
    // 采集，所以 redo 起点比「实际未刷的部分」更早，重放条数会多于差额）。
    // 这条断言的目的是排除「页文件已是最新、备份的 WAL 段根本没被用过」：
    // 那种情况下测试只验证了拷页，而备份最核心的风险恰恰是 WAL 段少了一截。
    if (rep.value().redo.applied == 0) {
        std::fprintf(stderr,
                     "redo applied 0 records: page file was already up to date, "
                     "so the backup's WAL segments were never exercised\n");
        return false;
    }
    std::printf("recover: analysis_start=%llu end=%llu redo_applied=%zu\n",
                static_cast<unsigned long long>(rep.value().analysis_start),
                static_cast<unsigned long long>(wal.next_lsn()),
                rep.value().redo.applied);
    for (size_t p = 1; p <= kPageCount; ++p) {
        auto got = pool.peek_bytes(p, 0, kPageSize);
        if (!got.ok()) {
            std::fprintf(stderr, "peek page %zu failed: %s\n", p,
                         got.error().c_str());
            return false;
        }
        if (std::memcmp(got.value().data(), shadow[p].data(), kPageSize) != 0) {
            std::fprintf(stderr, "page %zu differs from shadow\n", p);
            return false;
        }
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string base = argc > 1 ? argv[1] : "backup_data";
    const std::string src = base + "/src";
    const std::string set = base + "/set";
    const std::string dst = base + "/dst";
    const std::string tampered = base + "/tampered";

    clean_dir(base);
    std::error_code ec;
    fs::create_directories(base, ec);

    std::vector<std::vector<char>> shadow = make_shadow();

    // ---- 1. 造库（页文件故意落后于 WAL，见 run_workload 的说明） ----
    CHECK_MSG(run_workload(src, &shadow, 6, true), "workload 应成功");

    // 段数必须 > 1：单段备份测不到「段号连续 / 中间段缺失」这两条判据
    {
        size_t seg_count = 0;
        for (const auto& e : fs::directory_iterator(src)) {
            const std::string n = e.path().filename().string();
            if (n.size() == 20 && n.compare(16, 4, ".wal") == 0) ++seg_count;
        }
        CHECK_MSG(seg_count >= 3, "小段容量下应产生至少 3 个段，实际 " +
                                      std::to_string(seg_count));
    }

    // ---- 2. 备份 ----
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
    CHECK(brep.value().segments >= 3);
    CHECK(brep.value().page_bytes > 0);
    CHECK(brep.value().checkpoint_lsn != kNullLsn);
    CHECK(brep.value().end_lsn >= brep.value().checkpoint_lsn);

    // 备份集不含缓存与锁文件（它们要么是缓存、要么是运行时状态）
    CHECK_MSG(!fs::exists(set + "/" + std::string(backup_wal_dirname()) + "/wal_manifest.bin"),
              "备份集不应包含 manifest");
    CHECK_MSG(!fs::exists(set + "/.wal.lock"), "备份集不应包含锁文件");

    // ---- 3. 校验 ----
    const Result<VerifyReport> vrep = backup_verify(set);
    CHECK_MSG(vrep.ok(), vrep.ok() ? "" : vrep.error());
    if (vrep.ok()) {
        CHECK(vrep.value().segments == brep.value().segments);
        CHECK(vrep.value().records == brep.value().records);
        CHECK_MSG(vrep.value().pages == kPageCount,
                  "有效页数应为 " + std::to_string(kPageCount) + "，实际 " +
                      std::to_string(vrep.value().pages));
        CHECK(vrep.value().pages_repairable == 0);
        CHECK(vrep.value().warnings.empty());
    }

    // ---- 4. 恢复 + 试恢复（主判据：影子逐字节一致） ----
    const Result<RestoreReport> rrep = backup_restore(set, dst, false);
    CHECK_MSG(rrep.ok(), rrep.ok() ? "" : rrep.error());
    CHECK_MSG(!fs::exists(dst + "/wal_manifest.bin"),
              "还原目录不应带 manifest（应靠 open() 全量扫描重建）");
    CHECK_MSG(recover_and_compare(dst, shadow), "恢复后的页必须与影子模型逐字节一致");

    // ---- 5. 负向：段缺失 ----
    {
        const std::string bad = base + "/bad_missing";
        CHECK(copy_tree(set, bad));
        const std::vector<std::string> segs = segments_of(bad);
        CHECK(segs.size() >= 3);
        fs::remove(segs[1], ec);  // 删中间段
        const Result<VerifyReport> r = backup_verify(bad);
        CHECK_MSG(!r.ok(), "缺段必须被 verify 拒绝");
        if (!r.ok()) {
            CHECK_MSG(r.error().find("missing") != std::string::npos ||
                          r.error().find("sequence") != std::string::npos,
                      "错误信息应指出缺段: " + r.error());
        }
        CHECK_MSG(!backup_restore(bad, base + "/dst_bad", false).ok(),
                  "缺段的备份集不得被恢复");
    }

    // ---- 6. 负向：记录字节被翻转 ----
    {
        const std::string bad = base + "/bad_record";
        CHECK(copy_tree(set, bad));
        const std::string seg = first_segment_of(bad);
        CHECK(!seg.empty());
        std::error_code size_ec;
        const uint64_t size = fs::file_size(seg, size_ec);
        CHECK(!size_ec && size > 200);
        // 翻中间的字节：既落在某条记录内部，又不是「文件最后一条」（后者
        // 会被当成合法 torn 尾）
        CHECK(flip_byte(seg, size / 2));
        const Result<VerifyReport> r = backup_verify(bad);
        CHECK_MSG(!r.ok(), "记录字节翻转必须被 verify 拒绝");
        if (!r.ok()) {
            CHECK_MSG(r.error().find("CRC") != std::string::npos ||
                          r.error().find("magic") != std::string::npos ||
                          r.error().find("byte count") != std::string::npos,
                      "错误信息应指出校验失败: " + r.error());
        }
    }

    // ---- 7. 负向：页槽字节被翻转 ----
    {
        const std::string bad = base + "/bad_page";
        CHECK(copy_tree(set, bad));
        const std::string pages = bad + "/" + backup_page_filename();
        std::error_code size_ec;
        const uint64_t size = fs::file_size(pages, size_ec);
        CHECK(!size_ec && size > kPageDataBase + kPageSlotSize);
        CHECK(flip_byte(pages, kPageDataBase + 100));  // 第一页数据区内
        const Result<VerifyReport> r = backup_verify(bad);
        CHECK_MSG(!r.ok(), "页字节翻转必须被 verify 拒绝");
        if (!r.ok()) {
            CHECK_MSG(r.error().find("CRC") != std::string::npos ||
                          r.error().find("corrupt") != std::string::npos,
                      "错误信息应指出页校验失败: " + r.error());
        }
    }

    // ---- 8. 负向：源仍被引擎占用 ----
    {
        WalEngine live(WalOptions{src, 2048});
        CHECK(live.open().ok());
        BackupOptions live_opts;
        live_opts.source_dir = src;
        live_opts.dest_dir = base + "/set_live";
        live_opts.page_file = src + "/pages.dat";
        const Result<BackupReport> r = backup_create(live_opts);
        CHECK_MSG(!r.ok(), "源被占用时 backup 必须拒绝（DirLock）");
        if (!r.ok()) {
            CHECK_MSG(r.error().find("in use") != std::string::npos,
                      "错误信息应指出源被占用: " + r.error());
        }
    }

    // ---- 9. 无检查点：默认拒绝；显式放行后仍不可独立恢复 ----
    {
        const std::string nock = base + "/nock";
        {
            WalEngine wal(WalOptions{nock, 2048});
            CHECK(wal.open().ok());
            BufferPool pool(
                std::unique_ptr<PageStore>(new FilePageStore(nock + "/pages.dat")),
                BufferPoolOptions{16});
            auto id = allocate_txn_id();
            CHECK(id.ok());
            Transaction t(wal, pool, id.value());
            CHECK(t.begin().ok());
            const char oldv[kValueLen] = {0};
            const char newv[kValueLen] = "no-checkpoint";
            CHECK(t.update(1, 0, oldv, kValueLen, newv).ok());
            CHECK(t.commit().ok());
            CHECK(pool.flush_dirty(wal).ok());
        }

        BackupOptions strict;
        strict.source_dir = nock;
        strict.dest_dir = base + "/nock_set";
        strict.page_file = nock + "/pages.dat";
        const Result<BackupReport> r1 = backup_create(strict);
        CHECK_MSG(!r1.ok(), "无检查点时 backup 必须默认拒绝");

        BackupOptions lax = strict;
        lax.dest_dir = base + "/nock_set2";
        lax.allow_no_checkpoint = true;
        const Result<BackupReport> r2 = backup_create(lax);
        CHECK_MSG(r2.ok(), r2.ok() ? "" : r2.error());
        const Result<VerifyReport> v = backup_verify(base + "/nock_set2");
        CHECK_MSG(v.ok(), v.ok() ? "" : v.error());
        if (v.ok()) {
            CHECK_MSG(!v.value().warnings.empty(),
                      "无检查点的备份集必须给出警告");
        }
        const Result<RestoreReport> r3 =
            backup_restore(base + "/nock_set2", base + "/nock_dst", false);
        CHECK_MSG(!r3.ok(), "无检查点的备份集不得被 restore");
    }

    // ---- 10. 非空目标目录 ----
    {
        fs::create_directories(base + "/notempty", ec);
        {
            const int fd = io::open_rw((base + "/notempty/keep.txt").c_str());
            CHECK(fd >= 0);
            if (fd >= 0) io::close(fd);
        }
        CHECK_MSG(!backup_restore(set, base + "/notempty", false).ok(),
                  "非空目录且无 overwrite 时必须拒绝");
        CHECK_MSG(backup_restore(set, base + "/notempty", true).ok(),
                  "overwrite 时应能恢复");
        CHECK(recover_and_compare(base + "/notempty", shadow));
    }

    // ---- 11. 篡改整份 meta ----
    {
        CHECK(copy_tree(set, tampered));
        CHECK(flip_byte(tampered + "/" + backup_meta_filename(), 8));
        CHECK_MSG(!backup_verify(tampered).ok(), "meta 被篡改必须被拒绝");
    }

    if (failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("backup_test: all checks passed\n");
    return 0;
}
