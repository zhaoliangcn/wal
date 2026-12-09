// archive_test.cpp —— 按段归档（M2）的判据
//
// 主判据不是「归档文件与源段字节相等」——那只能证明拷贝函数没写错。真正要
// 证明的是：**只拿归档段 + 一个页文件，能恢复出一个内容正确的库**。所以主
// 判据走完整条链：
//
//   写负载（同时记录每次提交后的影子）→ 归档 → 校验 → 用归档段重建目录 →
//   open + recover → 与「归档覆盖到的最后一个已提交事务」的影子逐字节比对
//
// 比对目标必须是**边界处的影子**而不是最终影子：最后一个段在任何时刻都在被
// 追加，归档永远拿不到它（`archive_run` 只收已封闭段）。用最终影子比会要求
// 「归档了没有归档的段」，那是作弊；用边界影子比才能同时验证
//   · 归档段覆盖到了水位,
//   · 边界之后的事务在恢复时被正确处理（跨边界事务的 undo）。
//
// 其余判据：
//   · 回收只能删已归档的段（水位真的约束住了 reclaim_segments）
//   · 归档幂等（重跑不重复写、不重复追加索引）
//   · 崩在「rename 之后、索引追加之前」→ verify 报孤儿（不致命），重跑 adopt
//   · 索引说有、文件没有 → verify 必须失败（这方向是永久缺段）
//   · 归档段内容翻转 / 索引条目翻转 / 未知 codec → verify 必须失败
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

#include "wal/archive.h"
#include "wal/buffer_pool.h"
#include "wal/checkpoint.h"
#include "wal/crc32c.h"
#include "wal/fault_injector.h"
#include "wal/retention.h"
#include "wal/segment_reader.h"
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

#define CHECK_MSG(cond, msg)                                        \
    do {                                                            \
        if (!(cond)) {                                              \
            std::fprintf(stderr, "CHECK failed at %s:%d: %s (%s)\n", \
                         __FILE__, __LINE__, #cond,                  \
                         std::string(msg).c_str());                  \
            ++failures;                                             \
        }                                                           \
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

std::vector<std::vector<char>> make_shadow() {
    return std::vector<std::vector<char>>(kPageCount + 1,
                                          std::vector<char>(kPageSize, 0));
}

std::vector<char> value_of(size_t round, size_t page, size_t salt = 0) {
    std::vector<char> v(kValueLen, 0);
    std::snprintf(v.data(), kValueLen, "R%03zu-P%02zu-S%zu", round, page, salt);
    return v;
}

std::string seg_filename(uint64_t seg_no) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%016llu.wal",
                  static_cast<unsigned long long>(seg_no));
    return buf;
}

// 一次已提交事务的落点与当时的影子。用于「按归档边界取影子」。
struct CommitStep {
    Lsn commit_lsn{kNullLsn};
    std::vector<std::vector<char>> pages;
};

// 写负载：每轮对每页一个事务；在 ckpt_round 建一次检查点，之后继续写但
// **不刷页**（让页文件落后于 WAL，恢复时必须靠重放）。
bool run_workload(WalEngine& wal, BufferPool& pool,
                  std::vector<std::vector<char>>* shadow,
                  std::vector<CommitStep>* hist, size_t rounds, size_t ckpt_round,
                  size_t salt = 0) {
    for (size_t r = 0; r < rounds; ++r) {
        for (size_t p = 1; p <= kPageCount; ++p) {
            auto id = allocate_txn_id();
            if (!id.ok()) return false;
            Transaction t(wal, pool, id.value());
            if (!t.begin().ok()) return false;
            const std::vector<char> oldv((*shadow)[p].begin(),
                                         (*shadow)[p].begin() + kValueLen);
            const std::vector<char> newv = value_of(r, p, salt);
            if (!t.update(p, 0, oldv.data(), kValueLen, newv.data()).ok())
                return false;
            if (!t.commit().ok()) return false;
            std::memcpy((*shadow)[p].data(), newv.data(), kValueLen);
            hist->push_back(CommitStep{t.last_lsn(), *shadow});
        }
        if (r == ckpt_round) {
            if (!create_checkpoint(wal, pool).ok()) return false;
        }
    }
    return true;
}

std::vector<std::byte> read_prefix(const std::string& path, uint64_t limit) {
    std::vector<std::byte> out;
    const int fd = io::open_rd(path.c_str());
    if (fd < 0) return out;
    out.resize(static_cast<size_t>(limit));
    if (limit > 0 && !pread_exact(fd, 0, out.data(), out.size())) out.clear();
    io::close(fd);
    return out;
}

bool same_prefix(const std::string& a, const std::string& b, uint64_t limit) {
    const std::vector<std::byte> x = read_prefix(a, limit);
    const std::vector<std::byte> y = read_prefix(b, limit);
    return !x.empty() && x == y;
}

// 在文件尾部追加 n 个垃圾字节：模拟「追加写只落了一半」。
bool append_garbage(const std::string& path, size_t n, unsigned char byte) {
    const int fd = io::open_rw(path.c_str());
    if (fd < 0) return false;
    const uint64_t at = io::file_size(fd);
    std::vector<unsigned char> junk(n, byte);
    const bool ok = pwrite_exact(fd, at, junk.data(), junk.size());
    io::fsync(fd);
    io::close(fd);
    return ok;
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
    fs::copy(from, to,
             fs::copy_options::recursive | fs::copy_options::overwrite_existing,
             ec);
    return !ec;
}

size_t count_wal_files(const std::string& dir) {
    std::error_code ec;
    size_t n = 0;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::string name = e.path().filename().string();
        if (name.size() == 20 && name.compare(16, 4, ".wal") == 0) ++n;
    }
    return n;
}

// 用归档段 + 页文件拼出一个目录，跑恢复，与给定影子逐字节比对。
bool recover_from_archive(const std::string& arch, const std::string& page_file,
                          const std::string& work_dir,
                          const std::vector<std::vector<char>>& expect) {
    clean_dir(work_dir);
    std::error_code ec;
    fs::create_directories(work_dir, ec);
    fs::copy(arch + "/" + archive_wal_dirname(), work_dir,
             fs::copy_options::recursive, ec);
    // 归档的 wal/ 子目录会被整体拷成 work_dir/wal，移到 work_dir 根下
    const std::string nested = work_dir + "/" + archive_wal_dirname();
    if (fs::exists(nested, ec)) {
        for (const auto& e : fs::directory_iterator(nested, ec)) {
            fs::rename(e.path(), work_dir + "/" + e.path().filename().string(), ec);
        }
        fs::remove(nested, ec);
    }
    fs::copy_file(page_file, work_dir + "/pages.dat",
                  fs::copy_options::overwrite_existing, ec);
    if (ec) {
        std::fprintf(stderr, "prepare restored dir failed: %s\n", ec.message().c_str());
        return false;
    }

    WalEngine wal(WalOptions{work_dir, 2048});
    if (!wal.open().ok()) {
        std::fprintf(stderr, "restored WAL cannot open\n");
        return false;
    }
    BufferPool pool(
        std::unique_ptr<PageStore>(new FilePageStore(work_dir + "/pages.dat")),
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
    if (rep.value().redo.applied == 0) {
        std::fprintf(stderr,
                     "redo applied 0 records: 归档段没有被真正重放，"
                     "测试退化成只验证字节相等\n");
        return false;
    }
    std::printf("restored: redo_applied=%zu pages=%zu\n",
                rep.value().redo.applied, kPageCount);
    for (size_t p = 1; p <= kPageCount; ++p) {
        auto got = pool.peek_bytes(p, 0, kPageSize);
        if (!got.ok()) return false;
        if (std::memcmp(got.value().data(), expect[p].data(), kPageSize) != 0) {
            std::fprintf(stderr, "page %zu differs from expected shadow\n", p);
            return false;
        }
    }
    return true;
}

// 篡改第 i 条索引条目的 codec 并重算条目 CRC —— 模拟「未来版本写了压缩段，
// 旧工具打开」的情形。条目 CRC 是对的，只有 codec 未知。
bool patch_codec(const std::string& index_path, size_t i, uint16_t codec) {
    const int fd = io::open_rw(index_path.c_str());
    if (fd < 0) return false;
    const uint64_t size = io::file_size(fd);
    std::vector<std::byte> buf(static_cast<size_t>(size));
    if (!pread_exact(fd, 0, buf.data(), buf.size())) {
        io::close(fd);
        return false;
    }
    const uint64_t off = sizeof(ArchiveHeader) + i * sizeof(ArchiveEntry);
    if (off + sizeof(ArchiveEntry) > size) {
        io::close(fd);
        return false;
    }
    std::memcpy(buf.data() + off + offsetof(ArchiveEntry, codec), &codec,
                sizeof(codec));
    const uint32_t crc = crc32c(buf.data() + off,
                                offsetof(ArchiveEntry, entry_crc32c));
    std::memcpy(buf.data() + off + offsetof(ArchiveEntry, entry_crc32c), &crc,
                sizeof(crc));
    const bool ok = pwrite_exact(fd, 0, buf.data(), buf.size());
    io::fsync(fd);
    io::close(fd);
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string base = argc > 1 ? argv[1] : "archive_data";
    const std::string src = base + "/src";
    const std::string arch = base + "/arch";
    const std::string restored = base + "/restored";

    clean_dir(base);
    std::error_code ec;
    fs::create_directories(base, ec);

    std::vector<std::vector<char>> shadow = make_shadow();
    std::vector<CommitStep> hist;

    // ---- 1. 造库并归档（引擎保持打开：归档的工作前提就是写者活着） ----
    ArchiveReport arep;
    std::vector<SegmentInfo> segs;
    {
        WalEngine wal(WalOptions{src, 2048});
        CHECK_MSG(wal.open().ok(), "wal.open 应成功");
        BufferPool pool(
            std::unique_ptr<PageStore>(new FilePageStore(src + "/pages.dat")),
            BufferPoolOptions{64});
        CHECK_MSG(run_workload(wal, pool, &shadow, &hist, 6, 2), "workload 应成功");
        CHECK_MSG(hist.size() >= 40, "应记录到足够多的已提交事务");

        segs = wal.segment_list();
        CHECK_MSG(segs.size() >= 3,
                  "小段容量下应产生至少 3 个段，实际 " +
                      std::to_string(segs.size()));

        RetentionRegistry reg;

        // 基线：没有任何外部消费者时，回收必须 blocked（这条是既有契约，
        // 在这里复述一遍，是为了让下面的「回收被水位挡住」有对照）。
        {
            ReclaimOptions probe;
            probe.min_segments = 1;
            probe.min_bytes = 0;
            probe.dry_run = true;
            const Result<ReclaimReport> r = reclaim_segments(wal, reg, probe);
            CHECK_MSG(r.ok() && r.value().blocked,
                      "未注册消费者时回收必须 blocked（未知 ≠ 无需求）");
        }

        ArchiveOptions ao;
        ao.archive_dir = arch;
        const Result<ArchiveReport> r = archive_run(wal, reg, ao);
        CHECK_MSG(r.ok(), r.ok() ? "" : r.error());
        if (!r.ok()) return 1;
        arep = r.value();

        // ---- 2. 归档范围与水位 ----
        CHECK_MSG(arep.segments_archived == segs.size() - 1,
                  "应归档全部已封闭段（" + std::to_string(segs.size() - 1) +
                      "），实际 " + std::to_string(arep.segments_archived));
        CHECK_MSG(arep.segments_pending == 1, "当前写段不得被归档");
        CHECK_MSG(arep.watermark == segs.back().first_lsn,
                  "水位应等于第一个未归档段的第一条 LSN");
        CHECK_MSG(arep.last_archived_lsn < segs.back().first_lsn,
                  "归档不得跨进当前段");
        CHECK(reg.has(WalConsumer::kBackup));
        CHECK(reg.get(WalConsumer::kBackup).advanced);
        CHECK(reg.get(WalConsumer::kBackup).required == arep.watermark);
        CHECK_MSG(!reg.allow_unregistered_reclaim(),
                  "归档不应擅自打开「允许无消费者回收」这个开关");

        // ---- 3. 归档内容：逐条与源段前缀字节相等 ----
        const Result<ArchiveIndex> idx = archive_read_index(arch);
        CHECK_MSG(idx.ok(), idx.ok() ? "" : idx.error());
        CHECK(idx.ok() && idx.value().entries.size() == arep.segments_archived);
        if (idx.ok()) {
            CHECK(!idx.value().tail_repaired);
            for (const ArchiveEntry& e : idx.value().entries) {
                CHECK_MSG(e.codec == kArchiveCodecStore, "当前只支持 store");
                CHECK_MSG(e.bytes == e.raw_bytes, "store 的落盘与逻辑长度应相等");
                const std::string sp = src + "/" + seg_filename(e.seg_no);
                const std::string ap =
                    arch + "/" + archive_wal_dirname() + "/" + seg_filename(e.seg_no);
                CHECK_MSG(same_prefix(sp, ap, e.raw_bytes),
                          "段 " + std::to_string(e.seg_no) + " 归档内容与源段不一致");
            }
        }

        // ---- 4. 校验 ----
        {
            const Result<ArchiveVerifyReport> v = archive_verify(arch);
            CHECK_MSG(v.ok(), v.ok() ? "" : v.error());
            if (v.ok()) {
                CHECK(v.value().segments == arep.segments_archived);
                CHECK(v.value().records > 0);
                CHECK_MSG(v.value().orphan_files == 0, "不应有孤儿文件");
                CHECK_MSG(v.value().warnings.empty(), "干净归档不应有 warning");
                CHECK(v.value().last_lsn == arep.last_archived_lsn);
            }
        }

        // ---- 5. 主判据：只用归档段恢复 ----
        const CommitStep* boundary = nullptr;
        for (const CommitStep& s : hist) {
            if (s.commit_lsn <= arep.last_archived_lsn) boundary = &s;
        }
        CHECK_MSG(boundary != nullptr, "归档边界内应至少有一个完整提交");
        if (boundary != nullptr) {
            CHECK_MSG(recover_from_archive(arch, src + "/pages.dat", restored,
                                           boundary->pages),
                      "只用归档段恢复出的库必须与边界影子一致");
        }

        // ---- 6. 幂等：重跑不重复写、不重复追加 ----
        {
            const Result<ArchiveReport> r3 = archive_run(wal, reg, ao);
            CHECK_MSG(r3.ok(), r3.ok() ? "" : r3.error());
            if (r3.ok()) {
                CHECK_MSG(r3.value().segments_archived == 0, "重跑不应重复归档");
                CHECK_MSG(r3.value().segments_adopted == 0, "重跑不应产生 adopt");
                CHECK(r3.value().watermark == arep.watermark);
            }
        }
        // ---- 7. 回收被水位挡住：只能删已归档的段 ----
        //
        // 前提：回收的**维度 1**（检查点 redo 起点）必须先前进。上面的负载
        // 刻意不刷页，于是检查点里 DPT 的 recLSN 还停在 LSN 1 —— 此时无论
        // 水位推到哪，回收都必须 blocked（redo 还得从 1 开始）。这是正确
        // 行为，不是被测缺陷。所以先刷页再建一个检查点，让 DPT 清空，
        // 把「水位」变成唯一约束回收的维度，判据才有意义。
        CHECK_MSG(pool.flush_dirty(wal).ok(), "刷脏页应成功");
        CHECK_MSG(create_checkpoint(wal, pool).ok(), "刷页后建检查点应成功");
        const Lsn live_watermark = reg.get(WalConsumer::kBackup).required;
        {
            ReclaimOptions ro;
            ro.min_segments = 1;
            ro.min_bytes = 0;
            const Result<ReclaimReport> r2 = reclaim_segments(wal, reg, ro);
            CHECK_MSG(r2.ok(), r2.ok() ? "" : r2.error());
            if (r2.ok()) {
                CHECK_MSG(!r2.value().blocked, "水位已推进，回收不应再被 blocked");
                CHECK_MSG(r2.value().segments_deleted > 0,
                          "此负载下应有可回收的整段（否则本判据是空转）");
                if (idx.ok()) {
                    std::vector<uint64_t> archived;
                    for (const ArchiveEntry& e : idx.value().entries)
                        archived.push_back(e.seg_no);
                    for (uint64_t no : r2.value().deleted_seg_nos) {
                        CHECK_MSG(std::find(archived.begin(), archived.end(), no) !=
                                      archived.end(),
                                  "删除了未归档的段 " + std::to_string(no));
                    }
                }
                for (const SegmentInfo& s : wal.segment_list()) {
                    CHECK_MSG(s.first_lsn >= live_watermark,
                              "保留下来的段不得早于水位");
                }
            }
        }

    }

    // ---- 8. 崩在 rename 之后、索引追加之前：孤儿文件，重跑 adopt ----
#if defined(FAULT_INJECTOR)
    {
        const std::string src2 = base + "/src2";
        const std::string arch2 = base + "/arch2";
        WalEngine wal(WalOptions{src2, 2048});
        CHECK(wal.open().ok());
        BufferPool pool(
            std::unique_ptr<PageStore>(new FilePageStore(src2 + "/pages.dat")),
            BufferPoolOptions{64});
        std::vector<std::vector<char>> sh2 = make_shadow();
        std::vector<CommitStep> h2;
        CHECK(run_workload(wal, pool, &sh2, &h2, 4, 1));

        ArchiveOptions ao;
        ao.archive_dir = arch2;
        RetentionRegistry reg2;

        bool threw = false;
        FaultInjector::arm("archive_after_rename");
        try {
            const Result<ArchiveReport> r = archive_run(wal, reg2, ao);
            if (!r.ok()) threw = true;  // 实现若把故障点转成错误返回也算
        } catch (const FaultInjector::FaultTriggered&) {
            threw = true;
        }
        FaultInjector::disarm_all();
        CHECK_MSG(threw, "故障点应被触发");

        const Result<ArchiveIndex> i2 = archive_read_index(arch2);
        CHECK(i2.ok());
        CHECK_MSG(i2.ok() && i2.value().entries.empty(),
                  "崩溃发生在索引追加之前，索引应为空");
        CHECK_MSG(count_wal_files(arch2 + "/" + archive_wal_dirname()) == 1,
                  "崩溃应留下恰好一个已 rename 的段文件");
        {
            const Result<ArchiveVerifyReport> v = archive_verify(arch2);
            CHECK_MSG(v.ok(), v.ok() ? "" : v.error());
            if (v.ok()) {
                CHECK_MSG(v.value().orphan_files == 1, "应识别出 1 个孤儿文件");
                CHECK_MSG(!v.value().warnings.empty(), "孤儿文件必须给出 warning");
            }
        }
        {
            const Result<ArchiveReport> r = archive_run(wal, reg2, ao);
            CHECK_MSG(r.ok(), r.ok() ? "" : r.error());
            if (r.ok()) {
                CHECK_MSG(r.value().segments_adopted == 1, "应 adopt 崩溃留下的段");
            }
            const Result<ArchiveVerifyReport> v = archive_verify(arch2);
            CHECK_MSG(v.ok() && v.value().orphan_files == 0,
                      "adopt 之后不应再有孤儿");
        }
    }
#else
    std::printf("fault injection disabled: skip crash case\n");
#endif

    // ---- 9. 索引尾部撕裂：识别 → 只告警 → 下次归档截掉并续写 ----
    //
    // 追加写只有「整条落盘」与「半条落盘」两种结局。半条必须被识别为 torn
    // 尾部，而**不能**在它后面直接 append —— 那样新条目会与残片拼成一条
    // 「长度刚好、CRC 不对」的记录，且它不是最后一条，从此整个索引打不开。
    {
        const std::string src4 = base + "/src4";
        const std::string arch4 = base + "/arch4";
        WalEngine wal(WalOptions{src4, 2048});
        CHECK(wal.open().ok());
        BufferPool pool(
            std::unique_ptr<PageStore>(new FilePageStore(src4 + "/pages.dat")),
            BufferPoolOptions{64});
        std::vector<std::vector<char>> sh4 = make_shadow();
        std::vector<CommitStep> h4;
        CHECK(run_workload(wal, pool, &sh4, &h4, 3, 1));

        RetentionRegistry reg4;
        ArchiveOptions ao;
        ao.archive_dir = arch4;
        const Result<ArchiveReport> r1 = archive_run(wal, reg4, ao);
        CHECK_MSG(r1.ok(), r1.ok() ? "" : r1.error());
        const size_t n1 = r1.ok() ? r1.value().segments_archived : 0;
        CHECK(n1 >= 2);

        // 继续写，使段滚动出新的已封闭段（否则续写没有素材）
        CHECK(run_workload(wal, pool, &sh4, &h4, 3, 0, /*salt=*/7));

        const std::string ipath = arch4 + "/" + archive_index_filename();
        CHECK_MSG(append_garbage(ipath, 13, 0xABu), "应能写入 13 字节残片");

        const Result<ArchiveIndex> torn = archive_read_index(arch4);
        CHECK_MSG(torn.ok(), torn.ok() ? "" : torn.error());
        CHECK(torn.ok() && torn.value().tail_repaired);
        CHECK(torn.ok() && torn.value().entries.size() == n1);

        {
            const Result<ArchiveVerifyReport> v = archive_verify(arch4);
            CHECK_MSG(v.ok(), "尾部残缺不应让 verify 失败（它是预期形态）");
            if (v.ok()) CHECK_MSG(!v.value().warnings.empty(), "必须给出 warning");
        }

        const Result<ArchiveReport> r2 = archive_run(wal, reg4, ao);
        CHECK_MSG(r2.ok(), r2.ok() ? "" : r2.error());
        if (r2.ok()) CHECK_MSG(r2.value().segments_archived >= 1,
                               "残片之后应能继续归档新段");

        const Result<ArchiveIndex> after = archive_read_index(arch4);
        CHECK_MSG(after.ok(), after.ok() ? "" : after.error());
        if (after.ok()) {
            CHECK_MSG(!after.value().tail_repaired, "截断后索引不应再有残片");
            CHECK(after.value().entries.size() ==
                  n1 + (r2.ok() ? r2.value().segments_archived +
                                      r2.value().segments_adopted
                                : 0));
            for (size_t i = 1; i < after.value().entries.size(); ++i) {
                CHECK(after.value().entries[i].seg_no ==
                      after.value().entries[i - 1].seg_no + 1);
            }
        }
        const Result<ArchiveVerifyReport> v2 = archive_verify(arch4);
        CHECK_MSG(v2.ok() && v2.value().orphan_files == 0,
                  "续写后归档集应完整");
    }

    // ---- 9. 负向判据（都在归档集副本上做） ----
    // 9.1 索引说有、文件没有 → 必须失败（这个方向是永久缺段）
    {
        const std::string bad = base + "/bad_missing";
        CHECK(copy_tree(arch, bad));
        const Result<ArchiveIndex> i = archive_read_index(bad);
        CHECK(i.ok() && !i.value().entries.empty());
        if (i.ok() && !i.value().entries.empty()) {
            const std::string f = bad + "/" + archive_wal_dirname() + "/" +
                                  seg_filename(i.value().entries.front().seg_no);
            fs::remove(f, ec);
            const Result<ArchiveVerifyReport> v = archive_verify(bad);
            CHECK_MSG(!v.ok(), "索引有、文件没有必须被拒绝");
            if (!v.ok()) {
                CHECK_MSG(v.error().find("missing") != std::string::npos ||
                              v.error().find("不存在") != std::string::npos,
                          "错误信息应指出缺文件: " + v.error());
            }
        }
    }

    // 9.2 归档段内容翻转 → CRC 失败
    {
        const std::string bad = base + "/bad_content";
        CHECK(copy_tree(arch, bad));
        const Result<ArchiveIndex> i = archive_read_index(bad);
        CHECK(i.ok() && !i.value().entries.empty());
        if (i.ok() && !i.value().entries.empty()) {
            const ArchiveEntry& e = i.value().entries.front();
            const std::string f =
                bad + "/" + archive_wal_dirname() + "/" + seg_filename(e.seg_no);
            CHECK(e.bytes > 200);
            CHECK(flip_byte(f, e.bytes / 2));
            const Result<ArchiveVerifyReport> v = archive_verify(bad);
            CHECK_MSG(!v.ok(), "归档段内容翻转必须被拒绝");
            if (!v.ok()) {
                CHECK_MSG(v.error().find("CRC") != std::string::npos,
                          "错误信息应指出 CRC: " + v.error());
            }
        }
    }

    // 9.3 索引条目翻转 → 条目 CRC 失败
    {
        const std::string bad = base + "/bad_index";
        CHECK(copy_tree(arch, bad));
        CHECK(flip_byte(bad + "/" + archive_index_filename(),
                        sizeof(ArchiveHeader) + 8));
        CHECK_MSG(!archive_verify(bad).ok(), "索引条目被改必须被拒绝");
    }

    // 9.4 未知 codec → 显式拒绝（不能把压缩流当明文段去扫）
    {
        const std::string bad = base + "/bad_codec";
        CHECK(copy_tree(arch, bad));
        CHECK(patch_codec(bad + "/" + archive_index_filename(), 0, 1));
        const Result<ArchiveVerifyReport> v = archive_verify(bad);
        CHECK_MSG(!v.ok(), "未知 codec 必须被拒绝");
        if (!v.ok()) {
            CHECK_MSG(v.error().find("codec") != std::string::npos,
                      "错误信息应指出 codec: " + v.error());
        }
    }

    // 9.5 水位倒退：索引被清空而 registry 仍在更前面 → 必须显式失败
    {
        const std::string src3 = base + "/src3";
        const std::string arch3 = base + "/arch3";
        WalEngine wal(WalOptions{src3, 2048});
        CHECK(wal.open().ok());
        BufferPool pool(
            std::unique_ptr<PageStore>(new FilePageStore(src3 + "/pages.dat")),
            BufferPoolOptions{64});
        std::vector<std::vector<char>> sh3 = make_shadow();
        std::vector<CommitStep> h3;
        CHECK(run_workload(wal, pool, &sh3, &h3, 3, 1));
        RetentionRegistry reg3;
        ArchiveOptions ao;
        ao.archive_dir = arch3;
        const Result<ArchiveReport> r = archive_run(wal, reg3, ao);
        CHECK_MSG(r.ok(), r.ok() ? "" : r.error());
        if (r.ok()) {
            CHECK(r.value().watermark != kNullLsn);
            fs::remove(arch3 + "/" + archive_index_filename(), ec);
            const Result<ArchiveReport> r2 = archive_run(wal, reg3, ao);
            CHECK_MSG(!r2.ok(), "索引丢失导致水位倒退时必须显式失败");
            if (!r2.ok()) {
                CHECK_MSG(r2.error().find("backwards") != std::string::npos ||
                              r2.error().find("watermark") != std::string::npos,
                          "错误信息应指出水位问题: " + r2.error());
            }
        }
    }

    if (failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("archive_test: all checks passed\n");
    return 0;
}
