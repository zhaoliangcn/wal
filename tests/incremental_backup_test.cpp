// incremental_backup_test.cpp —— 增量备份的判据
//
// 主判据：**基线 + 增量 = 完整库**，且必须落到字节。
//
//   写一轮（含检查点，页落后）→ 全量基线 → recover 后再写一轮 → 增量
//   → 基线+增量落成目录 → open + recover → 与最终影子逐字节比对
//
// 为什么必须在两个会话之间做一次 recover：这是真实用法（进程重启后不重放
// 就继续写，事务的 old image 会来自过期的页），而增量正是建筑在「页由基线
// 提供、WAL 补齐差额」之上。测试如果跳过 recover 直接写，测的就不是这条链路。
//
// 三条只有增量才需要的判据（全量备份没有这些自由度）：
//   · 增量的段范围必须**含基线末段**并整段重拷 —— 基线时刻该段被裁到当时的
//     valid_bytes，之后又长长了；只拷「段号 > base_last_seg」会丢掉那段记录，
//     而且恢复会「成功」，只是数据缺失。
//   · 增量集必须**不能被当作全量**恢复（没有页、可能没有检查点）。
//   · 基线身份三元组不匹配必须拒绝 —— 接错基线得到的是「带错误数据但看起来
//     完全正常」的库。
#include <algorithm>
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
        std::fprintf(stderr, "cannot clean %s: %s\n", dir.c_str(),
                     ec.message().c_str());
        ++failures;
    }
}

constexpr size_t kPageCount = 8;
constexpr uint32_t kValueLen = 16;
constexpr uint64_t kSegCapacity = 2048;

std::vector<std::vector<char>> make_shadow() {
    return std::vector<std::vector<char>>(kPageCount + 1,
                                          std::vector<char>(kPageSize, 0));
}

std::vector<char> value_of(size_t round, size_t page, size_t salt) {
    std::vector<char> v(kValueLen, 0);
    std::snprintf(v.data(), kValueLen, "R%03zu-P%02zu-S%zu", round, page, salt);
    return v;
}

// 每轮对每页做一个事务。`ckpt_after` 为 SIZE_MAX 时不建检查点。
// 末尾**不刷页** —— 让页文件落后于 WAL，这样恢复时才必须真的重放。
bool write_rounds(WalEngine& wal, BufferPool& pool,
                  std::vector<std::vector<char>>* shadow, size_t rounds,
                  size_t ckpt_after, size_t salt) {
    for (size_t r = 0; r < rounds; ++r) {
        for (size_t p = 1; p <= kPageCount; ++p) {
            auto id = allocate_txn_id();
            if (!id.ok()) return false;
            Transaction t(wal, pool, id.value());
            if (!t.begin().ok()) return false;
            const std::vector<char> oldv((*shadow)[p].begin(),
                                         (*shadow)[p].begin() + kValueLen);
            const std::vector<char> newv = value_of(r, p, salt);
            if (!t.update(p, 0, oldv.data(), kValueLen, newv.data()).ok()) {
                return false;
            }
            if (!t.commit().ok()) return false;
            std::memcpy((*shadow)[p].data(), newv.data(), kValueLen);
        }
        if (r == ckpt_after) {
            if (!create_checkpoint(wal, pool).ok()) return false;
        }
    }
    return true;
}

// 第一次会话：从零开始写。
bool first_session(const std::string& dir,
                   std::vector<std::vector<char>>* shadow, size_t rounds,
                   size_t ckpt_after, size_t salt) {
    WalEngine wal(WalOptions{dir, kSegCapacity});
    if (!wal.open().ok()) return false;
    BufferPool pool(
        std::unique_ptr<PageStore>(new FilePageStore(dir + "/pages.dat")),
        BufferPoolOptions{64});
    return write_rounds(wal, pool, shadow, rounds, ckpt_after, salt);
}

// 第二次会话：先 recover（真实用法），再写。跳过 recover 会让 old image
// 来自过期页，测出来的东西与生产无关。
bool recover_then_write(const std::string& dir,
                        std::vector<std::vector<char>>* shadow, size_t rounds,
                        size_t salt) {
    WalEngine wal(WalOptions{dir, kSegCapacity});
    if (!wal.open().ok()) return false;
    BufferPool pool(
        std::unique_ptr<PageStore>(new FilePageStore(dir + "/pages.dat")),
        BufferPoolOptions{64});
    const Result<RecoveryReport> rep = recover(wal, pool);
    if (!rep.ok()) {
        std::fprintf(stderr, "recover before writing failed: %s\n",
                     rep.error().c_str());
        return false;
    }
    return write_rounds(wal, pool, shadow, rounds, /*ckpt_after=*/SIZE_MAX, salt);
}

std::vector<uint64_t> seg_nos_in(const std::string& dir) {
    std::vector<uint64_t> out;
    std::error_code ec;
    if (!fs::exists(dir, ec)) return out;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::string n = e.path().filename().string();
        if (n.size() != 20 || n.compare(16, 4, ".wal") != 0) continue;
        out.push_back(std::stoull(n.substr(0, 16)));
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::string seg_file(const std::string& dir, uint64_t seg_no) {
    char name[32] = {0};
    std::snprintf(name, sizeof(name), "%016llu.wal",
                  static_cast<unsigned long long>(seg_no));
    return dir + "/" + name;
}

bool same_content(const std::string& a, const std::string& b) {
    auto read_all = [](const std::string& p, std::vector<char>* out) -> bool {
        const int fd = io::open_rd(p.c_str());
        if (fd < 0) return false;
        const uint64_t size = io::file_size(fd);
        out->resize(static_cast<size_t>(size));
        bool ok = true;
        if (size > 0) {
            ok = io::pread(fd, out->data(), size, 0) ==
                 static_cast<ssize_t>(size);
        }
        io::close(fd);
        return ok;
    };
    std::vector<char> x, y;
    if (!read_all(a, &x) || !read_all(b, &y)) return false;
    return x.size() == y.size() &&
           std::memcmp(x.data(), y.data(), x.size()) == 0;
}

bool copy_tree(const std::string& from, const std::string& to) {
    std::error_code ec;
    fs::copy(from, to,
             fs::copy_options::recursive | fs::copy_options::overwrite_existing,
             ec);
    return !ec;
}

// 在目录上跑一次完整恢复并逐页与影子比对。redo.applied 必须 > 0 ——
// 否则页文件已是最新，WAL 段根本没被用过，判据退化。
bool recover_and_compare(const std::string& dir,
                         const std::vector<std::vector<char>>& shadow,
                         bool require_redo, unsigned long long* applied_out) {
    WalEngine wal(WalOptions{dir, kSegCapacity});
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
    if (applied_out != nullptr) *applied_out = rep.value().redo.applied;
    if (require_redo && rep.value().redo.applied == 0) {
        std::fprintf(stderr,
                     "redo applied 0 records: the WAL in this set was never "
                     "exercised\n");
        return false;
    }
    for (size_t p = 1; p <= kPageCount; ++p) {
        const Result<std::vector<std::byte>> got =
            pool.peek_bytes(p, 0, kPageSize);
        if (!got.ok()) {
            std::fprintf(stderr, "peek page %zu failed: %s\n", p,
                         got.error().c_str());
            return false;
        }
        if (std::memcmp(got.value().data(), shadow[p].data(), kPageSize) != 0) {
            std::fprintf(stderr, "page %zu differs after recovery\n", p);
            return false;
        }
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string base =
        argc > 1 ? std::string(argv[1]) : std::string("incremental_data");
    clean_dir(base);
    const std::string src = base + "/src";
    const std::string base_set = base + "/base";
    const std::string inc = base + "/inc";
    const std::string dst = base + "/dst";

    std::vector<std::vector<char>> shadow = make_shadow();

    // ---- 1. 建库：3 轮，第 1 轮后建检查点，之后不刷页（页落后于 WAL）----
    CHECK_MSG(first_session(src, &shadow, 3, /*ckpt_after=*/1, /*salt=*/0),
              "第一次写应成功");

    // ---- 2. 全量基线 ----
    BackupOptions bo;
    bo.source_dir = src;
    bo.dest_dir = base_set;
    bo.page_file = src + "/pages.dat";
    const Result<BackupReport> b = backup_create(bo);
    CHECK_MSG(b.ok(), b.ok() ? "" : b.error());
    if (!b.ok()) {
        std::fprintf(stderr, "cannot continue without a baseline\n");
        return 1;
    }
    const size_t base_segs = b.value().segments;
    CHECK_MSG(base_segs >= 2,
              "基线应跨多段，实际 " + std::to_string(base_segs));
    std::printf("base: segments=%zu end_lsn=%llu\n", base_segs,
                static_cast<unsigned long long>(b.value().end_lsn));

    const Result<BackupMeta> bm = backup_read_meta(base_set);
    CHECK_MSG(bm.ok(), bm.ok() ? "" : bm.error());
    if (!bm.ok()) return 1;
    const uint64_t base_last_seg = bm.value().segments.back().seg_no;
    const Lsn base_end = bm.value().end_lsn;
    CHECK_MSG(bm.value().segments.back().last_lsn == base_end,
              "基线末段的 last_lsn 应等于 end_lsn");

    // ---- 3. 重启后再写 3 轮（先 recover，这是真实用法）----
    CHECK_MSG(recover_then_write(src, &shadow, 3, /*salt=*/1),
              "第二次写应成功");
    const std::vector<uint64_t> src_segs = seg_nos_in(src);
    CHECK_MSG(src_segs.size() > base_segs,
              "第二次写应产生新段（" + std::to_string(base_segs) + " -> " +
                  std::to_string(src_segs.size()) + "）");

    // ---- 4. 增量 ----
    IncrementalOptions io;
    io.source_dir = src;
    io.base_set = base_set;
    io.dest_dir = inc;
    const Result<BackupReport> ir = backup_create_incremental(io);
    CHECK_MSG(ir.ok(), ir.ok() ? "" : ir.error());
    if (!ir.ok()) return 1;
    std::printf("inc:  segments=%zu skipped=%zu end_lsn=%llu\n",
                ir.value().segments, ir.value().segments_skipped,
                static_cast<unsigned long long>(ir.value().end_lsn));

    // 判据：段范围 = [base_last_seg, ...]，首段必须是基线末段（整段重拷）
    const std::vector<uint64_t> inc_segs = seg_nos_in(inc + "/wal");
    CHECK(!inc_segs.empty());
    if (!inc_segs.empty()) {
        CHECK_MSG(inc_segs.front() == base_last_seg,
                  "增量首段必须是基线末段 " + std::to_string(base_last_seg) +
                      "，实际 " + std::to_string(inc_segs.front()));
        CHECK_MSG(inc_segs.back() == src_segs.back(),
                  "增量末段必须是源目录末段");
        CHECK_MSG(inc_segs.size() == src_segs.size() - (base_segs - 1),
                  "增量应只覆盖基线末段及其后（期望 " +
                      std::to_string(src_segs.size() - (base_segs - 1)) +
                      " 段，实际 " + std::to_string(inc_segs.size()) + "）");
        CHECK_MSG(inc_segs.size() < src_segs.size(),
                  "增量必须真的比全量少拷段");
    }
    CHECK_MSG(ir.value().segments_skipped == base_segs - 1,
              "skipped 应为基线里被跳过的段数");
    CHECK_MSG(ir.value().end_lsn > base_end, "增量的 end_lsn 必须晚于基线");

    // ---- 5. 校验增量集：能过 verify，且不可独立恢复 ----
    const Result<VerifyReport> v = backup_verify(inc);
    CHECK_MSG(v.ok(), v.ok() ? "" : v.error());
    if (v.ok()) {
        CHECK_MSG(!v.value().warnings.empty(),
                  "增量集不可独立恢复，verify 必须给出 warning");
        std::printf("verify: segments=%zu records=%llu warnings=%zu\n",
                    v.value().segments,
                    static_cast<unsigned long long>(v.value().records),
                    v.value().warnings.size());
    }

    // ---- 6. 基线 + 增量 落成目录 ----
    const Result<IncrementalRestoreReport> rr =
        backup_restore_incremental(inc, base_set, dst, /*overwrite=*/false);
    CHECK_MSG(rr.ok(), rr.ok() ? "" : rr.error());
    if (!rr.ok()) return 1;
    std::printf("restore: base_segs=%zu inc_segs=%zu overwritten=%zu\n",
                rr.value().base_segments, rr.value().inc_segments,
                rr.value().overwritten);
    CHECK_MSG(rr.value().overwritten == 1,
              "增量覆盖的基线同名段应恰好是 1 个（基线末段），实际 " +
                  std::to_string(rr.value().overwritten));
    CHECK_MSG(rr.value().base_segments == base_segs, "基线段应全部拷过来");

    // ---- 7. 落成的目录必须与源目录逐段字节一致 ----
    //
    // 这条最容易漏：基线里的末段是**裁剪版**，增量里的同名段是完整版。
    // 如果覆盖逻辑写错（例如只拷 base_last_seg+1 起的段），这里会看到
    // dst 的末段比源短 —— 而且 recover 可能仍然「成功」。
    const std::vector<uint64_t> dst_segs = seg_nos_in(dst);
    CHECK_MSG(dst_segs == src_segs, "恢复目录的段集合应与源目录相同（" +
                                        std::to_string(dst_segs.size()) +
                                        " vs " + std::to_string(src_segs.size()) +
                                        "）");
    for (uint64_t n : src_segs) {
        CHECK_MSG(same_content(seg_file(src, n), seg_file(dst, n)),
                  "段 " + std::to_string(n) + " 的字节内容应与源一致");
    }

    // ---- 8. 主判据：恢复后等于最终影子，且 redo 真的放了东西 ----
    unsigned long long applied = 0;
    CHECK_MSG(recover_and_compare(dst, shadow, /*require_redo=*/true, &applied),
              "基线+增量恢复后应与最终影子逐字节一致");
    std::printf("recovered: redo applied=%llu\n", applied);
    CHECK_MSG(applied > 0, "redo 必须有实际重放，否则 WAL 未被使用");

    // ---- 9. 负向判据 ----
    {
        // 9.1 增量集不能当全量恢复（没有页、可能没有检查点）
        const std::string d = base + "/dst_as_full";
        const Result<RestoreReport> x = backup_restore(inc, d, false);
        CHECK_MSG(!x.ok(), "增量集不可独立恢复，backup_restore 必须拒绝");
        if (!x.ok()) std::printf("  as-full rejected: %s\n", x.error().c_str());
    }
    {
        // 9.2 接错基线：同源目录此刻再做一个全量，end_lsn 与增量记录的
        //     base_end_lsn 不同 —— 三元组不匹配必须拒绝。
        const std::string base2 = base + "/base2";
        BackupOptions bo2;
        bo2.source_dir = src;
        bo2.dest_dir = base2;
        bo2.page_file = src + "/pages.dat";
        const Result<BackupReport> b2 = backup_create(bo2);
        CHECK_MSG(b2.ok(), b2.ok() ? "" : b2.error());
        const std::string d = base + "/dst_wrongbase";
        const Result<IncrementalRestoreReport> x =
            backup_restore_incremental(inc, base2, d, false);
        CHECK_MSG(!x.ok(), "基线三元组不匹配必须拒绝");
        if (!x.ok()) std::printf("  wrong-base rejected: %s\n", x.error().c_str());

        // 9.3 已经没有新记录时，空增量必须被拒绝（否则会产出一个「看起来
        //     备份了」的零信息集合）。
        IncrementalOptions io2;
        io2.source_dir = src;
        io2.base_set = base2;
        io2.dest_dir = base + "/inc_empty";
        const Result<BackupReport> x2 = backup_create_incremental(io2);
        CHECK_MSG(!x2.ok(), "没有新记录时应拒绝空增量");
        if (!x2.ok()) std::printf("  empty rejected: %s\n", x2.error().c_str());
    }
    {
        // 9.4 基线本身的段已被回收：把 base_set 的 meta 之外的东西删掉不行
        //     （那是破坏基线），改为「用一段不存在的基线末段」——把增量集
        //     的 base_last_seg_no 改成源目录里没有的段号，验证恢复端会拒绝。
        //     这里直接构造：复制增量集，篡改 meta 的三元组并重算 CRC 代价大，
        //     所以改用「删掉增量集的一个段」来验证 verify 不吃缺段。
        const std::string bad = base + "/inc_bad";
        CHECK_MSG(copy_tree(inc, bad), "复制增量集应成功");
        const std::vector<uint64_t> bs = seg_nos_in(bad + "/wal");
        CHECK(!bs.empty());
        if (!bs.empty()) {
            std::error_code ec;
            fs::remove(seg_file(bad + "/wal", bs.front()), ec);
            const Result<VerifyReport> vb = backup_verify(bad);
            CHECK_MSG(!vb.ok(), "缺段的增量集必须让 verify 失败");
            if (!vb.ok()) std::printf("  missing-seg rejected: %s\n",
                                      vb.error().c_str());
        }
    }
    {
        // 9.6 接错源目录：拿 A 的基线对 B 的源做增量。
        //
        // 两边段号完全对得上（都从段 0 开始、写入轮数相同），三元组也各自
        // 自洽 —— 唯一能发现「不是同一个库」的是「基线末段必须是源段的字节
        // 前缀」。放行这一条的后果是把 A 的页和 B 的 WAL 拼成一个库：数据
        // 全错，而且恢复、校验、影子比对之外看不出任何异常。
        const std::string src_b = base + "/src_b";
        std::vector<std::vector<char>> sh_b = make_shadow();
        // B 写到比 base.end_lsn 更晚：否则「空增量」那条守卫会先拒绝，
        // 就测不到同源检查了。
        CHECK_MSG(first_session(src_b, &sh_b, 4, /*ckpt_after=*/1, /*salt=*/99),
                  "B 库应建成功");
        IncrementalOptions io4;
        io4.source_dir = src_b;
        io4.base_set = base_set;  // A 的基线
        io4.dest_dir = base + "/inc_cross";
        const Result<BackupReport> x4 = backup_create_incremental(io4);
        CHECK_MSG(!x4.ok(), "跨源目录的基线必须拒绝");
        if (!x4.ok()) std::printf("  cross-source rejected: %s\n",
                                  x4.error().c_str());
    }
    {
        // 9.5 源被引擎占用 → DirLock 拒绝（与离线备份同一口径）
        WalEngine wal(WalOptions{src, kSegCapacity});
        CHECK_MSG(wal.open().ok(), "为锁测试打开引擎应成功");
        IncrementalOptions io3;
        io3.source_dir = src;
        io3.base_set = base_set;
        io3.dest_dir = base + "/inc_locked";
        const Result<BackupReport> x3 = backup_create_incremental(io3);
        CHECK_MSG(!x3.ok(), "源被引擎占用时必须拒绝");
        if (!x3.ok()) std::printf("  locked rejected: %s\n", x3.error().c_str());
    }

    if (failures == 0) {
        std::printf("incremental_backup_test: all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "incremental_backup_test: %d failure(s)\n", failures);
    return 1;
}
