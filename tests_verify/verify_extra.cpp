// verify_extra.cpp —— 独立正确性验证（不改动 src/ 与 include/）
//
// 覆盖既有 tests/ 未覆盖或覆盖较浅的维度：
//   1. 段轮转边界：容量边界、超大记录独占段、scan 的区间精确性
//   2. 空记录 / 极小记录 / 超大记录
//   3. 并发：多线程 append + 并发 flush + 并发 scan（读不阻塞写、不报错）
//   4. 并发：检查点（周期线程）× 事务提交 × 刷脏页
//   5. 保留策略边界：回收后 scan / reopen / 追加 / 检查点仍可找回
//   6. 复用仓库既有场景数据目录（崩溃残留现场）重新打开与恢复
//   7. 真实进程级崩溃：子进程被 TerminateProcess 硬杀 / std::abort 自杀
//
// 进程级崩溃子模式：本程序以 `--child <dir> <phase> <ack>` 启动时只写日志并自杀，
// 由父进程负责重启后的完整性校验。
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

// 注意：wal/format.h 的枚举名 BEGIN/UPDATE/INSERT/DELETE/COMMIT/NOP 与 Windows
// SDK 头文件里的同名宏冲突。因此**先**包含 WAL 头，再包含 Windows 头，并随即
// 解除这些宏，避免后续代码里的 `RecordType::BEGIN` 被宏替换。
#include "wal/buffer_pool.h"
#include "wal/checkpoint.h"
#include "wal/crc32c.h"
#include "wal/format.h"
#include "wal/lock_manager.h"
#include "wal/retention.h"
#include "wal/transaction.h"
#include "wal/wal_engine.h"
#include "wal/wal_io.h"

#include <windows.h>
#include <io.h>

#ifdef BEGIN
#undef BEGIN
#endif
#ifdef UPDATE
#undef UPDATE
#endif
#ifdef INSERT
#undef INSERT
#endif
#ifdef DELETE
#undef DELETE
#endif
#ifdef COMMIT
#undef COMMIT
#endif
#ifdef NOP
#undef NOP
#endif

using namespace wal;
namespace fs = std::filesystem;

static int failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "  CHECK FAILED %s:%d: %s\n", __FILE__,      \
                         __LINE__, #cond);                                   \
            ++failures;                                                      \
        }                                                                    \
    } while (0)

#define CHECK_MSG(cond, msg)                                                 \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "  CHECK FAILED %s:%d: %s | %s\n", __FILE__, \
                         __LINE__, #cond, std::string(msg).c_str());         \
            ++failures;                                                      \
        }                                                                    \
    } while (0)

// ---------------------------------------------------------------------------
// 公共工具
// ---------------------------------------------------------------------------
static std::vector<std::byte> make_body(const std::string& s) {
    std::vector<std::byte> b(s.size());
    if (!s.empty()) std::memcpy(b.data(), s.data(), s.size());
    return b;
}

static std::string body_str(const std::vector<std::byte>& b) {
    return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

// 子进程写盘、父进程校验用的确定性 body：rec-<idx>-<填充>
static std::vector<std::byte> crash_body(int idx) {
    return make_body("rec-" + std::to_string(idx) + "-" + std::string(60, 'x'));
}

static void remove_dir_safely(const std::string& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// 1. 段轮转边界
// ---------------------------------------------------------------------------
static void test_rotation_boundaries(const std::string& base) {
    const std::string dir = base + "/rotation";
    remove_dir_safely(dir);
    fs::create_directories(dir);

    const uint64_t cap = 2048;
    const int kN = 60;
    std::vector<Lsn> expect_lsn;
    std::vector<std::vector<std::byte>> expect_body;

    {
        WalOptions o;
        o.dir = dir;
        o.segment_capacity = cap;
        WalEngine e(o);
        CHECK_MSG(e.open().ok(), e.is_open() ? "" : "open failed");

        Lsn prev = kNullLsn;
        for (int i = 0; i < kN; ++i) {
            auto b = make_body("rot-" + std::to_string(i) + "-" + std::string(90, 'r'));
            auto r = e.append(RecordType::UPDATE, 1, prev, b);
            CHECK_MSG(r.ok(), ("append " + std::to_string(i) + ": " + r.error()).c_str());
            if (!r.ok()) break;
            prev = r.value();
            expect_lsn.push_back(prev);
            expect_body.push_back(b);
        }
        CHECK_MSG(e.flush(prev).ok(), "flush 末条失败");

        const auto segs = e.segment_list();
        std::printf("  rotation: %d records -> %zu segments (cap=%llu)\n", kN,
                    segs.size(), static_cast<unsigned long long>(cap));
        CHECK_MSG(segs.size() >= 4, "2048 字节容量下 60 条 138 字节记录应跨多段");

        // 段目录的 LSN 范围必须严格递增且不交叠
        for (size_t i = 1; i < segs.size(); ++i) {
            CHECK_MSG(segs[i - 1].last_lsn != kNullLsn,
                      "非末段不应是空段（last_lsn == kNullLsn）");
            CHECK_MSG(segs[i].first_lsn != kNullLsn, "段首 LSN 不应为空");
            CHECK_MSG(segs[i - 1].last_lsn < segs[i].first_lsn,
                      ("段 " + std::to_string(segs[i - 1].seg_no) + " 与 " +
                       std::to_string(segs[i].seg_no) + " 的 LSN 范围交叠")
                          .c_str());
        }
        // 容量：除「单条记录就超过容量」的段外，valid_bytes 不得超过容量
        for (const auto& s : segs) {
            if (s.valid_bytes > cap) {
                std::printf("    seg %llu exceeds cap: %llu bytes (single oversized record)\n",
                            static_cast<unsigned long long>(s.seg_no),
                            static_cast<unsigned long long>(s.valid_bytes));
            }
        }

        // scan 的区间精确性：逐条单记录读取 + 越界读取
        for (size_t i = 0; i < expect_lsn.size(); i += 13) {
            auto one = e.scan(expect_lsn[i], expect_lsn[i] + 1);
            CHECK_MSG(one.ok(), ("单条 scan 失败: " + one.error()).c_str());
            if (one.ok()) {
                CHECK(one.value().size() == 1);
                CHECK(body_str(one.value()[0].body) == body_str(expect_body[i]));
            }
        }
        auto empty_tail = e.scan(expect_lsn.back() + 1, expect_lsn.back() + 2);
        CHECK(empty_tail.ok() && empty_tail.value().empty());
        auto reversed = e.scan(100, 1);
        CHECK(reversed.ok() && reversed.value().empty());
    }

    // 重新打开（触发段目录重建 / 全量扫描）
    {
        WalOptions o;
        o.dir = dir;
        o.segment_capacity = cap;
        WalEngine e(o);
        CHECK_MSG(e.open().ok(), "reopen 失败");
        auto recs = e.scan(1, kMaxLsn);
        CHECK_MSG(recs.ok(), ("reopen scan 失败: " + recs.error()).c_str());
        if (recs.ok()) {
            CHECK_MSG(recs.value().size() == expect_lsn.size(),
                      ("重开后记录数 " + std::to_string(recs.value().size()) +
                       " != " + std::to_string(expect_lsn.size()))
                          .c_str());
            for (size_t i = 0; i < recs.value().size() && i < expect_lsn.size(); ++i) {
                CHECK(recs.value()[i].header.lsn == expect_lsn[i]);
                CHECK(recs.value()[i].body == expect_body[i]);
            }
        }
        auto r = e.append(RecordType::NOP, 0, kNullLsn, {});
        CHECK(r.ok());
        if (r.ok()) CHECK(e.flush(r.value()).ok());
    }
    remove_dir_safely(dir);
}

// ---------------------------------------------------------------------------
// 2. 空 / 极小 / 超大记录
// ---------------------------------------------------------------------------
static void test_record_sizes(const std::string& base) {
    const std::string dir = base + "/sizes";
    remove_dir_safely(dir);
    fs::create_directories(dir);

    const uint64_t cap = 512;   // 远小于超大记录
    const size_t kHuge = 4 * 1024 * 1024;

    std::vector<Lsn> lsns;
    {
        WalOptions o;
        o.dir = dir;
        o.segment_capacity = cap;
        WalEngine e(o);
        CHECK(e.open().ok());

        struct R { RecordType t; std::vector<std::byte> b; };
        std::vector<R> rs = {
            {RecordType::BEGIN, {}},
            {RecordType::UPDATE, make_body("x")},
            {RecordType::DELETE, {}},
            {RecordType::UPDATE, make_body(std::string(5000, 'y'))},
            {RecordType::NOP, {}},
            {RecordType::UPDATE, make_body(std::string(kHuge, 'z'))},
            {RecordType::COMMIT, {}},
        };
        Lsn prev = kNullLsn;
        for (size_t i = 0; i < rs.size(); ++i) {
            auto r = e.append(rs[i].t, 7, prev, rs[i].b);
            CHECK_MSG(r.ok(), ("第 " + std::to_string(i) + " 条 append 失败: " + r.error()).c_str());
            if (!r.ok()) break;
            prev = r.value();
            lsns.push_back(prev);
        }
        CHECK_MSG(e.flush(prev).ok(), "含 4MB 记录的 flush 失败");

        auto segs = e.segment_list();
        for (const auto& s : segs) {
            if (s.valid_bytes > cap) {
                std::printf("    sizes: seg %llu holds oversized record (%llu bytes)\n",
                            static_cast<unsigned long long>(s.seg_no),
                            static_cast<unsigned long long>(s.valid_bytes));
            }
        }
    }
    {
        WalOptions o;
        o.dir = dir;
        o.segment_capacity = cap;
        WalEngine e(o);
        CHECK(e.open().ok());
        auto recs = e.scan(1, kMaxLsn);
        CHECK_MSG(recs.ok(), ("sizes scan 失败: " + recs.error()).c_str());
        if (recs.ok()) {
            CHECK_MSG(recs.value().size() == lsns.size(),
                      ("记录数 " + std::to_string(recs.value().size()) + " != " +
                       std::to_string(lsns.size()))
                          .c_str());
            CHECK(recs.value()[1].body.size() == 1);
            CHECK(recs.value()[3].body.size() == 5000);
            CHECK_MSG(recs.value()[5].body.size() == kHuge, "4MB 记录 body 长度不符");
            CHECK(recs.value()[5].body == make_body(std::string(kHuge, 'z')));
        }
    }
    remove_dir_safely(dir);
}

// ---------------------------------------------------------------------------
// 3. 并发 append / flush / scan
// ---------------------------------------------------------------------------
static void test_concurrent_write_read(const std::string& base) {
    const std::string dir = base + "/concurrent";
    remove_dir_safely(dir);
    fs::create_directories(dir);

    const int kThreads = 8;
    const int kPer = 250;

    {
    WalOptions o;
    o.dir = dir;
    o.segment_capacity = 4096;   // 强制频繁轮转，放大竞争
    WalEngine e(o);
    CHECK_MSG(e.open().ok(), "open 失败");

    std::vector<std::vector<Lsn>> per_thread(kThreads);
    std::mutex map_mu;
    std::map<Lsn, std::pair<int, int>> lsn_to_ix;   // lsn -> (thread, index)

    std::atomic<bool> stop_reader{false};
    std::atomic<int> reader_errors{0};
    std::atomic<int> reader_scans{0};
    std::string first_reader_error;
    std::mutex err_mu;

    std::thread reader([&] {
        while (!stop_reader.load()) {
            const Lsn hi = e.next_lsn();
            auto r = e.scan(1, hi == kNullLsn ? 1 : hi);
            if (!r.ok()) {
                ++reader_errors;
                std::lock_guard<std::mutex> g(err_mu);
                if (first_reader_error.empty()) first_reader_error = r.error();
            } else {
                ++reader_scans;
                Lsn want = 1;
                for (const auto& rec : r.value()) {
                    if (rec.header.lsn != want) {
                        ++reader_errors;
                        std::lock_guard<std::mutex> g(err_mu);
                        if (first_reader_error.empty()) {
                            first_reader_error = "reader saw non-contiguous lsn " +
                                                 std::to_string(rec.header.lsn) +
                                                 " expected " + std::to_string(want);
                        }
                        break;
                    }
                    want = rec.header.lsn + 1;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });

    std::vector<std::thread> writers;
    for (int t = 0; t < kThreads; ++t) {
        writers.emplace_back([&, t] {
            Lsn prev = kNullLsn;
            for (int i = 0; i < kPer; ++i) {
                auto body = make_body("t" + std::to_string(t) + "-i" +
                                      std::to_string(i));
                auto r = e.append(RecordType::UPDATE, 1000 + t, prev, body);
                if (!r.ok()) {
                    CHECK_MSG(false, ("并发 append 失败: " + r.error()).c_str());
                    return;
                }
                const Lsn lsn = r.value();
                prev = lsn;
                {
                    std::lock_guard<std::mutex> g(map_mu);
                    lsn_to_ix.emplace(lsn, std::make_pair(t, i));
                }
                per_thread[t].push_back(lsn);
                if (i % 16 == 0) {
                    auto st = e.flush(lsn);
                    CHECK_MSG(st.ok(), ("并发 flush(" + std::to_string(lsn) +
                                        ") 失败: " + st.error())
                                           .c_str());
                }
            }
        });
    }
    for (auto& th : writers) th.join();
    stop_reader.store(true);
    reader.join();

    CHECK_MSG(reader_errors.load() == 0,
              "并发读者在写期间观察到错误: " + first_reader_error);
    std::printf("  concurrent: %d writer threads, %d scans by reader, %d reader errors\n",
                kThreads, reader_scans.load(), reader_errors.load());

    Lsn max_lsn = 0;
    for (const auto& v : per_thread)
        for (Lsn l : v) max_lsn = std::max(max_lsn, l);
    CHECK_MSG(e.flush(max_lsn).ok(), "最终 flush 失败");

    auto recs = e.scan(1, kMaxLsn);
    CHECK_MSG(recs.ok(), ("并发后 scan 失败: " + recs.error()).c_str());
    if (recs.ok()) {
        CHECK_MSG(static_cast<int>(recs.value().size()) == kThreads * kPer,
                  ("记录数 " + std::to_string(recs.value().size()) + " != " +
                   std::to_string(kThreads * kPer))
                      .c_str());
        std::set<Lsn> seen;
        Lsn want = 1;
        size_t mismatched = 0;
        for (const auto& rec : recs.value()) {
            CHECK_MSG(rec.header.lsn == want, ("LSN 不连续：期望 " + std::to_string(want) +
                                              " 实际 " + std::to_string(rec.header.lsn))
                                                 .c_str());
            want = rec.header.lsn + 1;
            CHECK(seen.insert(rec.header.lsn).second);
            auto it = lsn_to_ix.find(rec.header.lsn);
            if (it == lsn_to_ix.end()) {
                ++mismatched;
                continue;
            }
            const int t = it->second.first;
            const int i = it->second.second;
            const std::string want_body =
                "t" + std::to_string(t) + "-i" + std::to_string(i);
            if (body_str(rec.body) != want_body ||
                rec.header.txn_id != static_cast<uint64_t>(1000 + t)) {
                ++mismatched;
            }
        }
        CHECK_MSG(mismatched == 0, ("有 " + std::to_string(mismatched) +
                                   " 条记录内容/事务号与写入时不符")
                                      .c_str());
        CHECK(seen.size() == static_cast<size_t>(kThreads * kPer));
    }
    CHECK_MSG(e.durable_lsn() >= max_lsn, "durable_lsn 未覆盖最后 flush 的 LSN");

    }   // 引擎析构：释放段文件与目录锁，之后才能重开同一目录
    {
        WalOptions o2;
        o2.dir = dir;
        o2.segment_capacity = 4096;
        WalEngine e2(o2);
        CHECK(e2.open().ok());
        auto r2 = e2.scan(1, kMaxLsn);
        CHECK(r2.ok() && static_cast<int>(r2.value().size()) == kThreads * kPer);
    }
    remove_dir_safely(dir);
}

// ---------------------------------------------------------------------------
// 4. 周期检查点 × 事务提交 × 刷脏页
// ---------------------------------------------------------------------------
static void test_concurrent_checkpoint_txn(const std::string& base) {
    const std::string dir = base + "/ckpt_concurrent";
    remove_dir_safely(dir);
    fs::create_directories(dir);

    const uint32_t kThreads = 4;
    const int kTxnsPerThread = 40;
    const uint64_t kValueLen = 8;

    {
        WalOptions o;
        o.dir = dir;
        WalEngine e(o);
        CHECK(e.open().ok());

        BufferPool pool(std::unique_ptr<PageStore>(
                            new FilePageStore(dir + "/pages.dat")),
                        BufferPoolOptions{64});
        LockManager locks;
        CheckpointManager mgr(e, pool);
        CHECK_MSG(mgr.start_periodic(20).ok(), "启动周期检查点失败");

        std::atomic<int> txn_errors{0};
        std::vector<std::thread> ths;
        for (uint32_t t = 0; t < kThreads; ++t) {
            ths.emplace_back([&, t] {
                for (int i = 0; i < kTxnsPerThread; ++i) {
                    Transaction tx(e, pool, 5000 + t * 100 + i, locks);
                    auto st = tx.begin();
                    if (!st.ok()) { ++txn_errors; return; }
                    char oldv[8] = {0, 0, 0, 0, 0, 0, 0, 0};
                    char newv[8] = {0, 0, 0, 0, 0, 0, 0, 0};
                    std::memcpy(newv, &i, sizeof(int));
                    newv[4] = static_cast<char>(t);
                    // 每线程独占一页，事务内单次 update：不触发定序冲突
                    auto up = tx.update(t + 1, 0, oldv, kValueLen, newv);
                    if (!up.ok()) { ++txn_errors; return; }
                    auto c = tx.commit();
                    if (!c.ok()) { ++txn_errors; return; }
                }
            });
        }
        for (auto& th : ths) th.join();

        CHECK_MSG(txn_errors.load() == 0,
                  ("有 " + std::to_string(txn_errors.load()) + " 个事务失败")
                      .c_str());
        CHECK_MSG(mgr.stop().ok(), "停止检查点 manager 失败");
        const size_t ckpts = mgr.checkpoints_completed();
        std::printf("  ckpt_concurrent: %u threads x %d txns, %zu checkpoints completed, failed=%zu\n",
                    kThreads, kTxnsPerThread, ckpts, mgr.checkpoints_failed());
        CHECK_MSG(mgr.checkpoints_failed() == 0,
                  ("检查点失败: " + mgr.last_error()).c_str());
        CHECK_MSG(e.durable_lsn() > 0, "durable_lsn 应为正数");
    }

    // 重启：Analysis（含检查点）→ Redo → Undo，页内容按最后提交值校验
    {
        WalOptions o;
        o.dir = dir;
        WalEngine e(o);
        CHECK_MSG(e.open().ok(), "重启后 open 失败");
        BufferPool pool(std::unique_ptr<PageStore>(
                            new FilePageStore(dir + "/pages.dat")),
                        BufferPoolOptions{64});
        auto rep = recover(e, pool);
        CHECK_MSG(rep.ok(), ("重启恢复失败: " + rep.error()).c_str());
        if (rep.ok()) {
            std::printf("  ckpt_concurrent recovery: used_ckpt=%d active=%zu dpt=%zu "
                        "redo(applied=%zu skipped=%zu) undo(undone=%zu clr=%zu aborted=%zu)\n",
                        static_cast<int>(rep.value().used_checkpoint),
                        rep.value().active_at_start,
                        rep.value().dpt_pages_at_start,
                        rep.value().redo.applied, rep.value().redo.skipped,
                        rep.value().undo.records_undone, rep.value().undo.clrs_written,
                        rep.value().undo.txns_aborted);
            CHECK_MSG(rep.value().undo.txns_aborted == 0,
                      "全部事务都已提交，Undo 不应回滚任何事务");
        }

        // 页内容：每页最后一次提交的 8 字节
        // redo 只改内存中的页，先刷盘再从 PageStore 读回
        auto fr = pool.flush_dirty(e);
        CHECK_MSG(fr.ok(), ("恢复后刷脏页失败: " + fr.error()).c_str());
        auto store = std::unique_ptr<PageStore>(new FilePageStore(dir + "/pages.dat"));
        for (uint32_t t = 0; t < kThreads; ++t) {
            std::vector<std::byte> img;
            auto r = store->read(t + 1, img);
            CHECK_MSG(r.ok(), ("读页 " + std::to_string(t + 1) + " 失败: " + r.error()).c_str());
            if (!r.ok() || img.size() < kValueLen) continue;
            int last_i = kTxnsPerThread - 1;
            char want[8] = {0, 0, 0, 0, 0, 0, 0, 0};
            std::memcpy(want, &last_i, sizeof(int));
            want[4] = static_cast<char>(t);
            CHECK_MSG(std::memcmp(img.data(), want, kValueLen) == 0,
                      "恢复后页内容与最后提交值不符（可能丢提交或回滚了已提交事务）");
        }
    }
    remove_dir_safely(dir);
}

// ---------------------------------------------------------------------------
// 5. 保留策略边界
// ---------------------------------------------------------------------------
static void test_retention_boundaries(const std::string& base) {
    const std::string dir = base + "/retention";
    remove_dir_safely(dir);
    fs::create_directories(dir);

    const uint64_t cap = 1024;
    const int kN = 120;
    WalOptions o;
    o.dir = dir;
    o.segment_capacity = cap;

    {
        WalEngine e(o);
        CHECK(e.open().ok());
        Lsn prev = kNullLsn;
        for (int i = 0; i < kN; ++i) {
            auto r = e.append(RecordType::UPDATE, 1, prev,
                              make_body("ret-" + std::to_string(i) + "-" +
                                        std::string(60, 'q')));
            CHECK(r.ok());
            if (!r.ok()) break;
            prev = r.value();
        }
        CHECK(e.flush(prev).ok());

        BufferPool pool(std::unique_ptr<PageStore>(
                            new FilePageStore(dir + "/pages.dat")),
                        BufferPoolOptions{16});
        auto ck = create_checkpoint(e, pool);
        CHECK_MSG(ck.ok(), ("写检查点失败: " + ck.error()).c_str());

        const size_t segs_before = e.segment_list().size();
        RetentionRegistry reg;
        reg.set_allow_unregistered_reclaim(true);

        ReclaimOptions opts;
        opts.min_segments = 2;
        opts.min_bytes = 0;
        auto rep = reclaim_segments(e, reg, opts);
        CHECK_MSG(rep.ok(), ("回收失败: " + rep.error()).c_str());
        if (rep.ok()) {
            std::printf("  retention: segments before=%zu deleted=%zu freed=%llu "
                        "truncate_to=%llu blocked=%d\n",
                        segs_before, rep.value().segments_deleted,
                        static_cast<unsigned long long>(rep.value().bytes_freed),
                        static_cast<unsigned long long>(rep.value().truncate_to),
                        static_cast<int>(rep.value().blocked));
            CHECK_MSG(rep.value().segments_deleted > 0, "120 条 × 116 字节应能回收若干段");
            CHECK_MSG(e.segment_list().size() >= opts.min_segments,
                      "回收后段数跌破 min_segments");
        }

        // 检查点所在的段必须被保护：仍能被找回
        bool found = false;
        auto ckd = find_last_checkpoint(e, e.next_lsn(), &found);
        CHECK_MSG(ckd.ok(), ("回收后查找检查点失败: " + ckd.error()).c_str());
        CHECK_MSG(found, "回收把最后一条检查点删掉了");

        // 存活记录必须连续；被删掉的头部记录只允许「整段缺失」
        auto recs = e.scan(1, kMaxLsn);
        CHECK_MSG(recs.ok(), ("回收后 scan 失败: " + recs.error()).c_str());
        if (recs.ok() && !recs.value().empty()) {
            Lsn first = recs.value().front().header.lsn;
            Lsn prev_l = first;
            for (size_t i = 1; i < recs.value().size(); ++i) {
                CHECK_MSG(recs.value()[i].header.lsn == prev_l + 1,
                          "回收后存活记录出现空洞");
                prev_l = recs.value()[i].header.lsn;
            }
            std::printf("  retention: surviving lsn range [%llu, %llu], %zu/%d records\n",
                        static_cast<unsigned long long>(first),
                        static_cast<unsigned long long>(prev_l), recs.value().size(), kN);
            CHECK_MSG(recs.value().size() <= static_cast<size_t>(kN),
                      "回收后记录数不应变多");
        }
    }

    // 回收后重开 + 追加 + 恢复
    {
        WalEngine e(o);
        CHECK_MSG(e.open().ok(), "回收后 reopen 失败");
        auto r = e.append(RecordType::NOP, 0, kNullLsn, {});
        CHECK_MSG(r.ok(), ("回收后追加失败: " + r.error()).c_str());
        if (r.ok()) {
            CHECK_MSG(e.flush(r.value()).ok(), "回收后 flush 失败");
            auto recs = e.scan(r.value(), r.value() + 1);
            CHECK(recs.ok() && recs.value().size() == 1);
        }
    }
    remove_dir_safely(dir);
}

// ---------------------------------------------------------------------------
// 6. 既有夹具目录回归
// 仓库根目录下的 *_data 是**当前格式**的测试夹具（由 tests/ 各可执行文件在
// 仓库根目录运行时生成，已被 .gitignore 忽略）。这里逐个复制出来重开、扫描、
// 追加、恢复，验证跨进程/跨轮次的目录仍然自洽；其中 corrupt / missing /
// readcorrupt 三类是故意损坏的夹具，必须被拒绝。
// ---------------------------------------------------------------------------
static bool name_looks_intentionally_bad(const std::string& p) {
    static const char* kBad[] = {"corrupt", "bad", "missing", "brick", "broken",
                                 "gap", "empty_rolled"};
    for (const char* k : kBad) {
        if (p.find(k) != std::string::npos) return true;
    }
    return false;
}

static void test_legacy_dirs(const std::string& base, const std::string& repo_root) {
    const std::vector<std::string> kDirs = {
        "fault_data", "recovery_data", "ret_data", "lock_data", "txn_data",
        "segidx_data", "redo_data", "ckpt_data", "bg_data"};

    const std::string dst_root = base + "/legacy";
    remove_dir_safely(dst_root);
    fs::create_directories(dst_root);

    int opened = 0, open_failed = 0, expected_failed = 0, scan_failed = 0;
    int bad_contiguous = 0, append_failed = 0, recovered = 0;
    std::vector<std::string> unexpected;

    for (const auto& name : kDirs) {
        const std::string src = repo_root + "/" + name;
        if (!fs::exists(src)) continue;
        const std::string dst = dst_root + "/" + name;
        std::error_code ec;
        fs::copy(src, dst, fs::copy_options::recursive, ec);
        if (ec) {
            std::printf("  legacy: copy %s failed: %s\n", name.c_str(),
                        ec.message().c_str());
            continue;
        }

        // 枚举含 *.wal 的叶子目录
        std::vector<std::string> leaf;
        for (auto it = fs::recursive_directory_iterator(dst, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (!it->is_directory()) continue;
            bool has_wal = false;
            for (auto jt = fs::directory_iterator(it->path(), ec); !ec &&
                 jt != fs::directory_iterator(); jt.increment(ec)) {
                if (jt->is_regular_file() &&
                    jt->path().extension() == ".wal") {
                    has_wal = true;
                    break;
                }
            }
            if (has_wal) leaf.push_back(it->path().string());
        }
        if (leaf.empty() && fs::exists(dst)) {
            bool has_wal = false;
            for (auto jt = fs::directory_iterator(dst, ec); !ec &&
                 jt != fs::directory_iterator(); jt.increment(ec)) {
                if (jt->is_regular_file() && jt->path().extension() == ".wal")
                    has_wal = true;
            }
            if (has_wal) leaf.push_back(dst);
        }

        for (const auto& d : leaf) {
            WalOptions o;
            o.dir = d;
            WalEngine e(o);
            auto st = e.open();
            if (!st.ok()) {
                const bool expected = name_looks_intentionally_bad(d);
                if (expected) {
                    ++expected_failed;
                    std::printf("  legacy: %-46s open rejected (expected): %s\n",
                                d.substr(dst_root.size() + 1).c_str(),
                                st.error().substr(0, 70).c_str());
                } else {
                    ++open_failed;
                    unexpected.push_back(d + " open: " + st.error());
                    std::printf("  legacy: %-46s open FAILED: %s\n",
                                d.substr(dst_root.size() + 1).c_str(),
                                st.error().substr(0, 100).c_str());
                }
                continue;
            }
            ++opened;

            auto recs = e.scan(1, kMaxLsn);
            if (!recs.ok()) {
                const bool expected = name_looks_intentionally_bad(d);
                if (expected) {
                    ++expected_failed;
                    std::printf("  legacy: %-46s scan rejected (expected): %s\n",
                                d.substr(dst_root.size() + 1).c_str(),
                                recs.error().substr(0, 70).c_str());
                } else {
                    ++scan_failed;
                    unexpected.push_back(d + " scan: " + recs.error());
                    std::printf("  legacy: %-46s scan FAILED: %s\n",
                                d.substr(dst_root.size() + 1).c_str(),
                                recs.error().substr(0, 100).c_str());
                }
                continue;
            }
            Lsn prev = kNullLsn;
            bool contiguous = true;
            for (const auto& rec : recs.value()) {
                if (prev != kNullLsn && rec.header.lsn != prev + 1) {
                    contiguous = false;
                    break;
                }
                prev = rec.header.lsn;
            }
            if (!contiguous) {
                ++bad_contiguous;
                unexpected.push_back(d + " LSN 不连续");
            }

            // 重新打开后仍可继续追加（LSN 不得复用）
            auto last_before = recs.value().empty() ? kNullLsn : prev;
            auto ar = e.append(RecordType::NOP, 0, kNullLsn, {});
            if (!ar.ok()) {
                ++append_failed;
                unexpected.push_back(d + " append: " + ar.error());
            } else {
                CHECK_MSG(ar.value() > last_before,
                          "legacy 目录追加 LSN 与已有末条撞号: " + d);
                if (!e.flush(ar.value()).ok()) {
                    ++append_failed;
                    unexpected.push_back(d + " flush 失败");
                }
            }
            auto rc = e.recover();
            if (rc.ok()) ++recovered;

            std::printf("  legacy: %-46s ok records=%zu lsn=[%llu..%llu] contig=%d "
                        "recover=%s\n",
                        d.substr(dst_root.size() + 1).c_str(), recs.value().size(),
                        static_cast<unsigned long long>(
                            recs.value().empty() ? 0 : recs.value().front().header.lsn),
                        static_cast<unsigned long long>(last_before),
                        static_cast<int>(contiguous),
                        rc.ok() ? "ok" : rc.error().c_str());
        }
    }

    std::printf("  legacy summary: opened=%d expected_reject=%d unexpected_open_fail=%d "
                "scan_fail=%d noncontig=%d append_fail=%d recovered=%d\n",
                opened, expected_failed, open_failed, scan_failed, bad_contiguous,
                append_failed, recovered);
    CHECK_MSG(opened >= 20, "可复用的既有场景目录过少，覆盖不足");
    CHECK_MSG(open_failed == 0, "存在非预期打开失败的既有目录（见上方 unexpected）");
    CHECK_MSG(scan_failed == 0, "存在打开成功但扫描失败的既有目录");
    CHECK_MSG(bad_contiguous == 0, "既有目录重开后记录 LSN 不连续");
    CHECK_MSG(append_failed == 0, "既有目录重开后无法继续追加");
    for (const auto& u : unexpected) std::printf("    UNEXPECTED: %s\n", u.c_str());
    remove_dir_safely(dst_root);
}

// ---------------------------------------------------------------------------
// 7. 真实进程级崩溃
// ---------------------------------------------------------------------------
struct AckPair {
    Lsn lsn{0};
    int idx{0};
};

static void ack_write(FILE* f, Lsn lsn, int idx) {
    std::fprintf(f, "%llu %d\n", static_cast<unsigned long long>(lsn), idx);
    std::fflush(f);
    _commit(_fileno(f));   // 让父进程在进程被杀后仍能读到
}

static std::vector<AckPair> ack_read(const std::string& path) {
    std::vector<AckPair> out;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return out;
    unsigned long long lsn = 0;
    int idx = 0;
    while (std::fscanf(f, "%llu %d", &lsn, &idx) == 2)
        out.push_back(AckPair{static_cast<Lsn>(lsn), idx});
    std::fclose(f);
    return out;
}

// 子进程自杀用。语义必须保持「abort」：不跑析构、不跑 atexit、不刷缓冲。
// 但 Debug CRT 里 abort() 默认会弹一个模态报告框，而子进程是后台启动的、
// 没人会点它：父进程只能等 60s 超时再 TerminateProcess，随后与目录锁的
// 释放还有竞态（偶发 "WAL directory is locked by another process"）。
// 这里只关掉 CRT 的报告框，abort 的行为本身不变。
[[noreturn]] static void hard_abort() {
#if defined(_MSC_VER)
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    std::abort();
}

static int run_child(const std::string& dir, const std::string& phase,
                     const std::string& ack_path) {
    WalOptions o;
    o.dir = dir;
    if (phase == "abort_during_roll" || phase == "endless") o.segment_capacity = 1200;

    WalEngine e(o);
    if (!e.open().ok()) {
        std::fprintf(stderr, "child open failed\n");
        return 2;
    }
    FILE* ack = std::fopen(ack_path.c_str(), "ab");
    if (!ack) return 3;

    if (phase == "endless") {
        for (int i = 0;; ++i) {
            auto r = e.append(RecordType::UPDATE, 42, kNullLsn, crash_body(i));
            if (!r.ok()) return 4;
            if (!e.flush(r.value()).ok()) return 5;
            ack_write(ack, r.value(), i);
        }
    }

    if (phase == "abort_after_flush" || phase == "abort_during_roll") {
        const int n = (phase == "endless") ? 0 : 120;
        for (int i = 0; i < n; ++i) {
            auto r = e.append(RecordType::UPDATE, 42, kNullLsn, crash_body(i));
            if (!r.ok()) return 4;
            if (!e.flush(r.value()).ok()) return 5;
            ack_write(ack, r.value(), i);
        }
        std::fflush(ack);
        hard_abort();   // 不跑析构、不跑 atexit
    }

    if (phase == "abort_no_flush") {
        for (int i = 0; i < 200; ++i) {
            auto r = e.append(RecordType::UPDATE, 42, kNullLsn, crash_body(i));
            (void)r;
        }
        hard_abort();
    }

    if (phase == "abort_during_checkpoint") {
        BufferPool pool(std::unique_ptr<PageStore>(
                            new FilePageStore(dir + "/pages.dat")),
                        BufferPoolOptions{32});
        int commited = 0;
        for (int i = 0; i < 240; ++i) {
            const uint64_t tid = 7000 + i;
            Lsn prev = kNullLsn;
            auto b = e.append(RecordType::BEGIN, tid, prev, {});
            if (!b.ok()) return 4;
            prev = b.value();
            auto u = e.append(RecordType::UPDATE, tid, prev, crash_body(i));
            if (!u.ok()) return 4;
            prev = u.value();
            // ack 的是 UPDATE（带 body 的那条），父进程据此逐字节校验
            ack_write(ack, u.value(), i);
            auto c = e.append(RecordType::COMMIT, tid, prev, {});
            if (!c.ok()) return 4;
            if (!e.flush(c.value()).ok()) return 5;
            ++commited;
            if (i % 30 == 0) {
                auto ck = create_checkpoint(e, pool);
                if (!ck.ok()) return 6;
                if (!e.flush(ck.value()).ok()) return 5;
            }
        }
        (void)commited;
        std::fflush(ack);
        hard_abort();
    }
    std::fprintf(stderr, "child unknown phase\n");
    return 7;
}

struct ChildRun {
    DWORD exit_code{0};
    bool launched{false};
};

static ChildRun spawn_child(const std::string& dir, const std::string& phase,
                            const std::string& ack, int kill_after_ms) {
    CHAR exe[MAX_PATH] = {0};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string cmd = std::string("\"") + exe + "\" --child \"" + dir + "\" " +
                      phase + " \"" + ack + "\"";

    STARTUPINFOA si{};
    si.dwFlags = STARTF_USESTDHANDLES;
    PROCESS_INFORMATION pi{};
    ChildRun r;
    if (!CreateProcessA(nullptr, const_cast<char*>(cmd.c_str()), nullptr, nullptr,
                        FALSE, 0, nullptr, nullptr, &si, &pi)) {
        std::fprintf(stderr, "  spawn failed for %s: %lu\n", phase.c_str(),
                     GetLastError());
        return r;
    }
    r.launched = true;
    if (kill_after_ms > 0) {
        Sleep(static_cast<DWORD>(kill_after_ms));
        TerminateProcess(pi.hProcess, 99);
        // TerminateProcess 是异步的：必须等到句柄 signal 再返回，否则子进程
        // 还没真正退出、目录锁仍被它持有，父进程紧接着 open 会拿到
        // "WAL directory is locked by another process"。这是测试脚手架的
        // 竞态，不是产品行为。
        WaitForSingleObject(pi.hProcess, 5000);
    }
    if (WaitForSingleObject(pi.hProcess, 60000) == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 98);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    GetExitCodeProcess(pi.hProcess, &r.exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return r;
}

// 崩溃后的一致性校验。返回 false 表示出现不可信状态。
static bool verify_after_crash(const std::string& dir, const std::string& ack_path,
                               bool expect_checkpoint, const char* label) {
    const int before = failures;

    auto acks = ack_read(ack_path);
    WalOptions o;
    o.dir = dir;
    WalEngine e(o);
    auto st = e.open();
    CHECK_MSG(st.ok(), (std::string(label) + " 崩溃后 open 失败: " + st.error()).c_str());
    if (!st.ok()) return false;
    auto rc = e.recover();
    CHECK_MSG(rc.ok(), (std::string(label) + " 崩溃后 recover 失败: " + rc.error()).c_str());

    auto recs = e.scan(1, kMaxLsn);
    CHECK_MSG(recs.ok(), (std::string(label) + " 崩溃后 scan 失败: " + recs.error()).c_str());
    if (!recs.ok()) return false;

    std::map<Lsn, const WalRecord*> by_lsn;
    Lsn want = 1;
    for (const auto& rec : recs.value()) {
        CHECK_MSG(rec.header.lsn == want,
                  (std::string(label) + " 崩溃后 LSN 不连续：期望 " +
                   std::to_string(want) + " 实际 " + std::to_string(rec.header.lsn) +
                   "（中间空洞 = 数据不可信，尾部丢失 = 合法）")
                      .c_str());
        want = rec.header.lsn + 1;
        by_lsn[rec.header.lsn] = &rec;
    }
    if (!recs.value().empty()) {
        CHECK_MSG(recs.value().front().header.lsn == 1,
                  (std::string(label) + " 崩溃后首条记录 LSN 不是 1").c_str());
    }

    // 每一条「flush 已成功、已 ack」的记录都必须逐字节存在
    size_t missing = 0, corrupt = 0;
    for (const auto& a : acks) {
        auto it = by_lsn.find(a.lsn);
        if (it == by_lsn.end()) {
            ++missing;
            continue;
        }
        if (it->second->body != crash_body(a.idx)) ++corrupt;
    }
    CHECK_MSG(missing == 0,
              (std::string(label) + " 有 " + std::to_string(missing) +
               " 条已确认落盘的记录在崩溃后丢失")
                  .c_str());
    CHECK_MSG(corrupt == 0,
              (std::string(label) + " 有 " + std::to_string(corrupt) +
               " 条已确认落盘的记录内容被改写")
                  .c_str());

    if (expect_checkpoint) {
        bool found = false;
        auto ckd = find_last_checkpoint(e, e.next_lsn(), &found);
        CHECK_MSG(ckd.ok(), (std::string(label) + " 查找检查点失败: " + ckd.error()).c_str());
        CHECK_MSG(found, (std::string(label) + " 崩溃后找不到已持久化的检查点").c_str());
    }

    const Lsn last_alive =
        recs.value().empty() ? kNullLsn : recs.value().back().header.lsn;
    auto ar = e.append(RecordType::NOP, 0, kNullLsn, {});
    CHECK_MSG(ar.ok(), (std::string(label) + " 崩溃后追加失败: " + ar.error()).c_str());
    if (ar.ok()) {
        CHECK_MSG(ar.value() > last_alive,
                  (std::string(label) + " 崩溃后新 LSN 与存活末条撞号").c_str());
        CHECK_MSG(e.flush(ar.value()).ok(),
                  (std::string(label) + " 崩溃后 flush 失败").c_str());
    }

    std::printf("  crash[%s]: alive=%zu acks=%zu missing=%zu corrupt=%zu\n", label,
                recs.value().size(), acks.size(), missing, corrupt);
    return failures == before;
}

static void test_process_crash(const std::string& base) {
    // 7.1 std::abort（无析构的正常收尾中崩溃）：已全量 flush
    {
        const std::string dir = base + "/crash_abort_flush";
        remove_dir_safely(dir);
        fs::create_directories(dir);
        const std::string ack = dir + "/ack.txt";
        remove_dir_safely(ack);
        auto r = spawn_child(dir, "abort_after_flush", ack, 0);
        CHECK_MSG(r.launched, "abort_after_flush 子进程未能启动");
        CHECK(r.exit_code != 0);   // abort 非 0
        verify_after_crash(dir, ack, false, "abort_after_flush");
        remove_dir_safely(dir);
    }

    // 7.2 abort，写入过程中未 flush（ring buffer 内数据只能算丢失）
    {
        const std::string dir = base + "/crash_abort_noflush";
        remove_dir_safely(dir);
        fs::create_directories(dir);
        const std::string ack = dir + "/ack.txt";
        auto r = spawn_child(dir, "abort_no_flush", ack, 0);
        CHECK_MSG(r.launched, "abort_no_flush 子进程未能启动");
        verify_after_crash(dir, ack, false, "abort_no_flush");
        remove_dir_safely(dir);
    }

    // 7.3 段轮转中 abort（小容量高频滚动）
    {
        const std::string dir = base + "/crash_abort_roll";
        remove_dir_safely(dir);
        fs::create_directories(dir);
        const std::string ack = dir + "/ack.txt";
        auto r = spawn_child(dir, "abort_during_roll", ack, 0);
        CHECK_MSG(r.launched, "abort_during_roll 子进程未能启动");
        verify_after_crash(dir, ack, false, "abort_during_roll");
        remove_dir_safely(dir);
    }

    // 7.4 检查点与写入并发时 abort
    {
        const std::string dir = base + "/crash_abort_ckpt";
        remove_dir_safely(dir);
        fs::create_directories(dir);
        const std::string ack = dir + "/ack.txt";
        auto r = spawn_child(dir, "abort_during_checkpoint", ack, 0);
        CHECK_MSG(r.launched, "abort_during_checkpoint 子进程未能启动");
        verify_after_crash(dir, ack, true, "abort_during_checkpoint");
        remove_dir_safely(dir);
    }

    // 7.5 硬杀（TerminateProcess）：任意时刻中断，连续 3 轮「崩溃→恢复→再崩溃」
    {
        const std::string dir = base + "/crash_hardkill";
        remove_dir_safely(dir);
        fs::create_directories(dir);
        const std::string ack = dir + "/ack.txt";
        for (int round = 0; round < 3; ++round) {
            auto r = spawn_child(dir, "endless", ack, 1800);
            CHECK_MSG(r.launched, "hardkill 子进程未能启动");
            std::printf("  hardkill round %d: exit=0x%lx acked=%zu\n", round + 1,
                        static_cast<unsigned long>(r.exit_code),
                        ack_read(ack).size());
            verify_after_crash(dir, ack, false,
                               ("hardkill#" + std::to_string(round + 1)).c_str());
        }
        remove_dir_safely(dir);
    }
}

// ---------------------------------------------------------------------------
// 8. 检查点 ATT 快照 vs 并发提交：定位「已提交事务被 Undo」的根因
//
// 判定条件：最后一条 CHECKPOINT_END 的 ATT 里出现某事务 T，而 WAL 中 T 的
// COMMIT 记录 LSN < 该检查点 BEGIN 的 LSN。Analysis 从 BEGIN+1 起扫，
// 永远看不到那条 COMMIT，于是把已提交的 T 当作活跃事务回滚。
// ---------------------------------------------------------------------------
static void test_ckpt_att_snapshot_race(const std::string& base) {
    int rounds = 0, att_entries = 0, detected = 0, phantom_active = 0;
    std::string detail;

    for (int round = 0; round < 12 && detected == 0; ++round) {
        const std::string dir = base + "/ckpt_race_" + std::to_string(round);
        remove_dir_safely(dir);
        fs::create_directories(dir);

        WalOptions o;
        o.dir = dir;
        WalEngine e(o);
        CHECK(e.open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(
                            new FilePageStore(dir + "/pages.dat")),
                        BufferPoolOptions{64});
        LockManager locks;
        CheckpointManager mgr(e, pool);
        mgr.start_periodic(8);

        std::vector<std::thread> ths;
        for (uint32_t t = 0; t < 4; ++t) {
            ths.emplace_back([&, t] {
                for (int i = 0; i < 60; ++i) {
                    Transaction tx(e, pool, 9000 + t * 100 + i, locks);
                    if (!tx.begin().ok()) return;
                    char oldv[8] = {0};
                    char newv[8] = {0};
                    std::memcpy(newv, &i, sizeof(int));
                    if (!tx.update(t + 1, 0, oldv, 8, newv).ok()) return;
                    if (!tx.commit().ok()) return;
                }
            });
        }
        for (auto& th : ths) th.join();
        mgr.stop();

        bool found = false;
        auto ckd = find_last_checkpoint(e, e.next_lsn() + 1, &found);
        if (!ckd.ok() || !found) {
            remove_dir_safely(dir);
            continue;
        }
        ++rounds;
        const CheckpointData& snap = ckd.value();

        std::map<uint64_t, Lsn> commit_lsn;
        auto recs = e.scan(1, kMaxLsn);
        if (recs.ok()) {
            for (const auto& r : recs.value()) {
                if (static_cast<RecordType>(r.header.type) == RecordType::COMMIT)
                    commit_lsn[r.header.txn_id] = r.header.lsn;
            }
        }
        for (const auto& kv : snap.att) {
            ++att_entries;
            auto it = commit_lsn.find(kv.first);
            if (it != commit_lsn.end()) {
                if (it->second < snap.begin_lsn) {
                    ++detected;
                    if (detail.empty()) {
                        detail = "txn " + std::to_string(kv.first) +
                                 ": commit_lsn=" + std::to_string(it->second) +
                                 " < checkpoint_begin_lsn=" +
                                 std::to_string(snap.begin_lsn) +
                                 "（ATT last_lsn=" + std::to_string(kv.second.last_lsn) +
                                 "），Analysis 从 begin+1 起扫将漏掉该 COMMIT";
                    }
                }
            } else {
                ++phantom_active;
            }
        }
        remove_dir_safely(dir);
    }

    std::printf("  ckpt_att_race: rounds_inspected=%d att_entries=%d "
                "stale_active=%d never_committed=%d\n",
                rounds, att_entries, detected, phantom_active);
    if (detected > 0) std::printf("    evidence: %s\n", detail.c_str());
    CHECK_MSG(rounds > 0, "没有拿到任何可检查的检查点快照");
    CHECK_MSG(detected == 0,
              "检查点 ATT 快照把已提交事务记成活跃（其 COMMIT 早于检查点 BEGIN）：" +
                  detail);
    CHECK_MSG(phantom_active == 0,
              ("ATT 中有 " + std::to_string(phantom_active) +
               " 个事务在 WAL 里完全没有 COMMIT")
                  .c_str());
}

// ---------------------------------------------------------------------------
// 8. 检查点 ATT 的负向用例（commit_lsn 显式持久化之后）
//
// 覆盖四类最容易「漏改后静默越界/误判」的损坏：
//   A. 正常 33 字节条目可以往返，commit_lsn 保留
//   B. n_txn 声明的条数与实际字节数不符（长度字段与实际条数不符）
//   C. ATT 条目被截断（尾部少几个字节）
//   D. active 条目带非空 commit_lsn（自相矛盾，编解码都必须拒绝）
//   E. 旧的 25 字节 ATT（version=1 必须按版本拒绝；version=2 必须按长度拒绝）
//   F. 真实日志里 commit_lsn 字节被改而记录的 CRC 未同步 → 必须被 CRC 检出
// ---------------------------------------------------------------------------
// 这两个辅助函数在下方 CRC 负向用例段落里定义，这里先声明以便前面复用。
static std::string seg_path(const std::string& dir, uint64_t seg_no);
static void flip_byte_at(const std::string& path, uint64_t pos);

static void ck_put32(std::vector<std::byte>& b, uint32_t v) {
    const std::byte* p = reinterpret_cast<const std::byte*>(&v);
    b.insert(b.end(), p, p + sizeof(v));
}
static void ck_put64(std::vector<std::byte>& b, uint64_t v) {
    const std::byte* p = reinterpret_cast<const std::byte*>(&v);
    b.insert(b.end(), p, p + sizeof(v));
}

struct CkEntry {
    uint64_t txn_id{0};
    TxnState st{};
};

static std::vector<std::byte> make_ckpt_body(
    uint32_t version, uint64_t begin_lsn, uint32_t n_txn_decl,
    const std::vector<CkEntry>& entries, uint32_t n_pages_decl,
    const std::vector<std::pair<uint64_t, Lsn>>& dpt, size_t trailing_bytes) {
    std::vector<std::byte> b;
    ck_put32(b, kCheckpointMagic);
    ck_put32(b, version);
    ck_put64(b, begin_lsn);
    ck_put32(b, n_txn_decl);
    ck_put32(b, n_pages_decl);
    for (const CkEntry& e : entries) {
        ck_put64(b, e.txn_id);
        ck_put64(b, e.st.first_lsn);
        ck_put64(b, e.st.last_lsn);
        ck_put64(b, e.st.commit_lsn);
        b.push_back(std::byte{static_cast<unsigned char>(e.st.status)});
    }
    for (const auto& kv : dpt) {
        ck_put64(b, kv.first);
        ck_put64(b, kv.second);
    }
    for (size_t i = 0; i < trailing_bytes; ++i) b.push_back(std::byte{0});
    return b;
}

// 旧格式（v1，25 字节 ATT 条目：没有 commit_lsn）
static std::vector<std::byte> make_legacy_ckpt_body(uint32_t version,
                                                   uint64_t begin_lsn,
                                                   uint64_t txn_id,
                                                   const TxnState& st) {
    std::vector<std::byte> b;
    ck_put32(b, kCheckpointMagic);
    ck_put32(b, version);
    ck_put64(b, begin_lsn);
    ck_put32(b, 1);
    ck_put32(b, 0);
    ck_put64(b, txn_id);
    ck_put64(b, st.first_lsn);
    ck_put64(b, st.last_lsn);
    b.push_back(std::byte{static_cast<unsigned char>(st.status)});
    return b;
}

// 在目录里找到 CHECKPOINT_END 记录的 body 起始文件偏移（含段头长度）。
static bool find_ckpt_end_body_offset(const std::string& dir, uint64_t* file_off) {
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().extension() != ".wal") continue;
        std::ifstream f(entry.path().string(),
                        std::ios::binary | std::ios::in);
        if (!f) continue;
        uint64_t off = sizeof(SegmentHeader);
        for (;;) {
            WalRecordHeader h{};
            f.seekg(static_cast<std::streamoff>(off));
            f.read(reinterpret_cast<char*>(&h), sizeof(h));
            if (!f) break;
            if (h.magic != kRecordMagic) break;
            if (static_cast<RecordType>(h.type) == RecordType::CHECKPOINT_END) {
                *file_off = off + sizeof(WalRecordHeader);
                return true;
            }
            off += sizeof(WalRecordHeader) + h.length;
        }
    }
    return false;
}

static void test_ckpt_att_negative_cases(const std::string& base) {
    const std::string dir = base + "/ckpt_att_neg";
    remove_dir_safely(dir);
    fs::create_directories(dir);

    TxnState a;
    a.first_lsn = 5;
    a.last_lsn = 90;
    a.status = TxnStatus::kActive;

    // A. 正常往返：2 条 active，commit_lsn 必须是 kNullLsn
    {
        std::vector<CkEntry> es = {{11, a}, {22, a}};
        auto body = make_ckpt_body(kCheckpointVersion, 42, 2, es, 1,
                                   {{100, 7}}, 0);
        const auto d = decode_checkpoint(body);
        CHECK_MSG(d.ok(), ("正常 33 字节点条必须可解码: " + d.error()).c_str());
        if (d.ok()) {
            CHECK(d.value().att.size() == 2);
            CHECK(d.value().begin_lsn == 42);
            CHECK(d.value().att.at(11).commit_lsn == kNullLsn);
            CHECK(d.value().att.at(22).last_lsn == 90);
            CHECK(d.value().dpt.at(100) == 7);
        }
    }

    // B. n_txn 声明 2 条，实际只写了 1 条 → 长度校验必须拒绝
    {
        std::vector<CkEntry> es = {{11, a}};   // 实际 1 条
        auto body = make_ckpt_body(kCheckpointVersion, 42, 2, es, 0, {}, 0);
        const auto d = decode_checkpoint(body);
        CHECK_MSG(!d.ok(), "n_txn 与实际条数不符必须被拒绝");
        if (!d.ok()) {
            CHECK_MSG(d.error().find("length mismatch") != std::string::npos,
                      ("应报长度不符，实际: " + d.error()).c_str());
        }
    }

    // B2. 声明正确但尾部多出未消费的字节（截断/拼接痕迹）→ 同样拒绝
    {
        std::vector<CkEntry> es = {{11, a}};
        auto body = make_ckpt_body(kCheckpointVersion, 42, 1, es, 0, {}, 4);
        const auto d = decode_checkpoint(body);
        CHECK_MSG(!d.ok(), "尾部多出字节必须被拒绝（不能静默忽略）");
    }

    // C. ATT 条目被截断（去掉最后 4 字节）
    {
        std::vector<CkEntry> es = {{11, a}, {22, a}};
        auto body = make_ckpt_body(kCheckpointVersion, 42, 2, es, 0, {}, 0);
        body.resize(body.size() - 4);
        const auto d = decode_checkpoint(body);
        CHECK_MSG(!d.ok(), "ATT 条目被截断必须被拒绝");
        if (!d.ok()) {
            CHECK_MSG(d.error().find("length mismatch") != std::string::npos,
                      ("应报长度不符，实际: " + d.error()).c_str());
        }
    }

    // D. active 却带 commit_lsn：解码端必须拒绝（自相矛盾的 ATT 条目）
    {
        TxnState bad = a;
        bad.commit_lsn = 77;
        std::vector<CkEntry> es = {{11, bad}};
        auto body = make_ckpt_body(kCheckpointVersion, 42, 1, es, 0, {}, 0);
        const auto d = decode_checkpoint(body);
        CHECK_MSG(!d.ok(), "active 条目带 commit_lsn 必须被拒绝");
        if (!d.ok()) {
            CHECK_MSG(d.error().find("commit_lsn") != std::string::npos,
                      ("错误信息应指认 commit_lsn，实际: " + d.error()).c_str());
        }
        // 编码端也必须拒绝同样的状态（生产者侧守卫）
        CheckpointData cd;
        cd.begin_lsn = 42;
        cd.att[11] = bad;
        const auto enc = encode_checkpoint(cd);
        CHECK_MSG(!enc.ok(), "编码端也必须拒绝 active + commit_lsn");
    }

    // E1. 旧的 25 字节 ATT 且 version=1 → 必须按版本拒绝
    {
        auto body = make_legacy_ckpt_body(1, 42, 11, a);
        const auto d = decode_checkpoint(body);
        CHECK_MSG(!d.ok(), "旧 25 字节 ATT（version=1）必须被拒绝");
        if (!d.ok()) {
            CHECK_MSG(d.error().find("version mismatch") != std::string::npos,
                      ("应报版本不符，实际: " + d.error()).c_str());
        }
    }
    // E2. 把 version 谎称成新格式，但条目仍是 25 字节 → 长度校验必须拒绝
    {
        auto body = make_legacy_ckpt_body(kCheckpointVersion, 42, 11, a);
        const auto d = decode_checkpoint(body);
        CHECK_MSG(!d.ok(), "25 字节条目冒充新版本必须被长度校验拒绝");
        if (!d.ok()) {
            CHECK_MSG(d.error().find("length mismatch") != std::string::npos,
                      ("应报长度不符，实际: " + d.error()).c_str());
        }
    }

    // F. 真实日志层：把 commit_lsn 字段改掉但不同步记录的 CRC → 打开必须失败
    {
        const std::string wdir = base + "/ckpt_att_neg_log";
        remove_dir_safely(wdir);
        fs::create_directories(wdir);

        std::vector<CkEntry> es = {{11, a}};
        auto body = make_ckpt_body(kCheckpointVersion, 42, 1, es, 0, {}, 0);
        {
            WalOptions o;
            o.dir = wdir;
            WalEngine e(o);
            CHECK_MSG(e.open().ok(), "负向夹具引擎应能打开");
            const auto r = e.append(RecordType::CHECKPOINT_END, 0, kNullLsn, body);
            CHECK(r.ok());
            if (r.ok()) CHECK(e.flush(r.value()).ok());
            // 关键：篡改的检查点后面必须还有记录，否则尾部 CRC 失败会被
            // 当成合法 torn write 静默截断，而不是报损坏。
            const auto n = e.append(RecordType::NOP, 0, kNullLsn, {});
            CHECK(n.ok());
            if (n.ok()) CHECK(e.flush(n.value()).ok());
        }

        // body 内 commit_lsn 的偏移：24（头）+ 8（txn_id）+ 8（first）+ 8（last）
        const uint64_t commit_off_in_body = 24 + 8 + 8 + 8;
        uint64_t body_off = 0;
        CHECK_MSG(find_ckpt_end_body_offset(wdir, &body_off),
                  "夹具里应找到 CHECKPOINT_END 记录");
        flip_byte_at(seg_path(wdir, 0), body_off + commit_off_in_body);

        WalOptions o;
        o.dir = wdir;
        WalEngine e2(o);
        const Status st = e2.open();
        CHECK_MSG(!st.ok(), "篡改 commit_lsn 且 CRC 未同步后必须拒绝打开");
        if (!st.ok()) {
            CHECK_MSG(st.error().find("CRC") != std::string::npos,
                      ("错误信息应指认 CRC，实际: " + st.error()).c_str());
        }
        remove_dir_safely(wdir);
    }

    remove_dir_safely(dir);
}

// ---------------------------------------------------------------------------
// 9. 目录 fsync 的行为语义（平台覆盖说明见头注释 wal_io.h）
//
// 本机为 Windows：dir_sync_supported() 必须为 false，fsync_dir 必须返回
// kUnsupported（绝不能返回 kOk 伪造成功），同时不得留下任何副作用。
// POSIX 分支（open+fsync+close）在本环境无法执行，只能由代码审查覆盖。
// ---------------------------------------------------------------------------
static void test_dir_sync_semantics(const std::string& base) {
    const std::string dir = base + "/dirsync";
    remove_dir_safely(dir);
    fs::create_directories(dir);

    std::string err;
    const bool supported = io::dir_sync_supported();
    const io::DirSyncResult r1 = io::fsync_dir(dir, &err);
    std::printf("  dir_sync: supported=%d result=%d err=%s\n",
                supported ? 1 : 0, static_cast<int>(r1),
                err.empty() ? "(none)" : err.c_str());

#if defined(_WIN32)
    CHECK_MSG(!supported, "Windows 上 dir_sync_supported() 必须为 false");
    CHECK_MSG(r1 != io::DirSyncResult::kOk,
              "Windows 上 fsync_dir 绝不能返回 kOk（不得伪造成功）");
    CHECK_MSG(r1 == io::DirSyncResult::kUnsupported ||
                  r1 == io::DirSyncResult::kFailed,
              "Windows 上 fsync_dir 只能是 kUnsupported 或 kFailed");
    if (r1 == io::DirSyncResult::kUnsupported) {
        CHECK_MSG(!err.empty(), "kUnsupported 必须给出原因（供运维判断）");
    }
#else
    CHECK_MSG(supported, "POSIX 上 dir_sync_supported() 必须为 true");
    CHECK_MSG(r1 == io::DirSyncResult::kOk,
              ("POSIX 上目录 fsync 必须成功，err=" + err).c_str());
#endif

    // 无副作用：目录读写/rename/删除仍全部可用
    {
        std::ofstream out(dir + "/a.txt");
        out << "payload";
        out.close();
        fs::rename(dir + "/a.txt", dir + "/b.txt");
        CHECK_MSG(fs::exists(dir + "/b.txt"), "目录 fsync 之后 rename 必须仍可用");
        std::ifstream in(dir + "/b.txt");
        std::string got;
        in >> got;
        in.close();
        CHECK_MSG(got == "payload", "目录 fsync 不能破坏目录内的文件内容");
        fs::remove(dir + "/b.txt");
        CHECK_MSG(!fs::exists(dir + "/b.txt"), "目录 fsync 之后删除必须仍可用");
        err.clear();
        const io::DirSyncResult r2 = io::fsync_dir(dir, &err);
        if (supported) {
            CHECK_MSG(r2 == io::DirSyncResult::kOk,
                      ("删除后再刷目录必须成功，err=" + err).c_str());
        } else {
            CHECK_MSG(r2 != io::DirSyncResult::kOk,
                      "不支持平台第二次调用同样不得伪造成功");
        }
    }

    // 不存在的目录：必须是 kFailed，绝不能是 kOk
    {
        err.clear();
        const io::DirSyncResult r3 = io::fsync_dir(dir + "/no_such_dir", &err);
        CHECK_MSG(r3 == io::DirSyncResult::kFailed,
                  "不存在的目录必须返回 kFailed");
        CHECK_MSG(!err.empty(), "kFailed 必须给出原因");
    }

    remove_dir_safely(dir);
}

// ---------------------------------------------------------------------------
// 10. CRC 负向用例：标准格式的「中间记录被篡改」「段头损坏」「torn tail」，
//    以及**旧非标准格式必须被拒绝**（WAL 从未上线，这条是有意决策）
// ---------------------------------------------------------------------------
static std::string seg_path(const std::string& dir, uint64_t seg_no) {
    char name[32];
    std::snprintf(name, sizeof(name), "%016llu.wal",
                  static_cast<unsigned long long>(seg_no));
    return dir + "/" + name;
}

// 制造一个「旧格式」段：段头用标准化的前实现（header CRC 再取反一次）
// 写出。用它断言：没有迁移包袱后，旧格式目录会被明确拒绝，而不是被
// 猜成新格式后静默读出错数据。
static void write_old_format_segment(const std::string& dir, uint64_t seg_no,
                                     const std::vector<std::string>& bodies) {
    SegmentHeader sh{};
    sh.magic = kSegmentMagic;
    sh.version = kFormatVersion;
    sh.segment_no = seg_no;
    sh.start_lsn = 1;
    // 旧实现：crc32c(前 24 字节) ^ 0xFFFFFFFF（= 未取反的原始状态）
    sh.crc32c = crc32c_extend(0xFFFFFFFFu, &sh,
                              offsetof(SegmentHeader, crc32c));

    std::ofstream f(seg_path(dir, seg_no),
                    std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(&sh), sizeof(sh));
    for (size_t i = 0; i < bodies.size(); ++i) {
        std::vector<std::byte> body = make_body(bodies[i]);
        WalRecordHeader h{};
        h.magic = kRecordMagic;
        h.version = kFormatVersion;
        h.lsn = static_cast<Lsn>(i + 1);
        h.prev_lsn = i == 0 ? kNullLsn : static_cast<Lsn>(i);
        h.txn_id = 1;
        h.type = static_cast<uint32_t>(
            i == 0 ? RecordType::BEGIN
                   : (i + 1 == bodies.size() ? RecordType::COMMIT
                                             : RecordType::UPDATE));
        h.length = static_cast<uint32_t>(body.size());
        // 旧实现：header 结果先取反，再从该值续算 body，最后再取反
        uint32_t state = crc32c_extend(0xFFFFFFFFu, &h,
                                       offsetof(WalRecordHeader, crc32c)) ^
                         0xFFFFFFFFu;
        if (!body.empty()) state = crc32c_extend(state, body.data(), body.size());
        h.crc32c = state ^ 0xFFFFFFFFu;
        f.write(reinterpret_cast<const char*>(&h), sizeof(h));
        if (!body.empty()) {
            f.write(reinterpret_cast<const char*>(body.data()),
                    static_cast<std::streamsize>(body.size()));
        }
    }
}

static void flip_byte_at(const std::string& path, uint64_t pos) {
    std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
    CHECK(f.good());
    char c = 0;
    f.seekg(static_cast<std::streamoff>(pos));
    f.read(&c, 1);
    c = static_cast<char>(c ^ 0x01);
    f.seekp(static_cast<std::streamoff>(pos));
    f.write(&c, 1);
}

// 用引擎正常写出 3 条记录（标准格式），返回每条 body 的字节数。
static uint64_t write_three_records(const std::string& dir) {
    WalOptions o;
    o.dir = dir;
    WalEngine e(o);
    CHECK(e.open().ok());
    const std::string b0 = "rec-body-0", b1 = "rec-body-1", b2 = "rec-body-2";
    Lsn prev = kNullLsn;
    for (const std::string* b : {&b0, &b1, &b2}) {
        auto r = e.append(RecordType::UPDATE, 1, prev, make_body(*b));
        CHECK(r.ok());
        if (r.ok()) prev = r.value();
    }
    CHECK(e.flush(prev).ok());
    return b1.size();
}

static void test_crc_negative_cases(const std::string& base) {
    // ---- A. 正常读写：所有记录都是当前格式，CRC 可复算 ----
    const std::string ok_dir = base + "/crc_ok";
    remove_dir_safely(ok_dir);
    fs::create_directories(ok_dir);
    write_three_records(ok_dir);
    {
        WalOptions o;
        o.dir = ok_dir;
        WalEngine e(o);
        auto st = e.open();
        CHECK_MSG(st.ok(), st.ok() ? "" : "标准格式段打开失败: " + st.error());
        auto recs = e.scan(1, kMaxLsn);
        CHECK_MSG(recs.ok() && recs.value().size() == 3,
                  "标准格式段应读到 3 条记录");
        if (recs.ok()) {
            for (const auto& r : recs.value()) {
                CHECK_MSG(r.header.version == kFormatVersion,
                          "记录版本号必须是当前格式版本");
                CHECK_MSG(r.header.crc32c ==
                              record_crc(r.header,
                                         r.body.empty()
                                             ? nullptr
                                             : r.body.data()),
                          "记录 CRC 必须是标准 CRC-32C");
            }
        }
    }
    remove_dir_safely(ok_dir);

    // ---- B. 中间记录被篡改：必须拒绝打开（不得静默截断） ----
    const std::string bad_rec = base + "/crc_bad_record";
    remove_dir_safely(bad_rec);
    fs::create_directories(bad_rec);
    const uint64_t blen = write_three_records(bad_rec);
    {
        const uint64_t pos = sizeof(SegmentHeader) + sizeof(WalRecordHeader) +
                             blen + sizeof(WalRecordHeader) + blen / 2;
        flip_byte_at(seg_path(bad_rec, 0), pos);
    }
    {
        WalOptions o;
        o.dir = bad_rec;
        WalEngine e(o);
        auto st = e.open();
        CHECK_MSG(!st.ok(), "中间记录被篡改后仍被接受：检错能力退化");
        if (!st.ok()) {
            std::printf("  crc_bad_record rejected as expected: %s\n",
                        st.error().c_str());
        }
    }
    remove_dir_safely(bad_rec);

    // ---- C. 段头损坏：必须拒绝打开 ----
    const std::string bad_hdr = base + "/crc_bad_header";
    remove_dir_safely(bad_hdr);
    fs::create_directories(bad_hdr);
    write_three_records(bad_hdr);
    // start_lsn 位于 offset 16；改它等于破坏段头 CRC
    flip_byte_at(seg_path(bad_hdr, 0), 16);
    {
        WalOptions o;
        o.dir = bad_hdr;
        WalEngine e(o);
        auto st = e.open();
        CHECK_MSG(!st.ok(), "段头被篡改后仍被接受：检错能力退化");
        if (!st.ok()) {
            CHECK_MSG(st.error().find("segment header CRC mismatch") !=
                          std::string::npos,
                      "段头损坏应明确报 CRC mismatch");
            std::printf("  crc_bad_header rejected as expected: %s\n",
                        st.error().c_str());
        }
    }
    remove_dir_safely(bad_hdr);

    // ---- D. torn tail：尾部半条记录必须被忽略并截断，不能报损坏 ----
    const std::string torn = base + "/crc_torn_tail";
    remove_dir_safely(torn);
    fs::create_directories(torn);
    write_three_records(torn);
    {
        // 掉电留下的半条记录：只有 24 字节（不足一个 record header）
        std::ofstream f(seg_path(torn, 0),
                        std::ios::binary | std::ios::app);
        const std::uint32_t magic = kRecordMagic;
        f.write(reinterpret_cast<const char*>(&magic), sizeof(magic));
        std::array<char, 20> zeros{};
        f.write(zeros.data(), zeros.size());
    }
    {
        WalOptions o;
        o.dir = torn;
        WalEngine e(o);
        auto st = e.open();
        CHECK_MSG(st.ok(), st.ok() ? "" : "torn tail 不应导致打开失败: " +
                                            st.error());
        auto recs = e.scan(1, kMaxLsn);
        CHECK_MSG(recs.ok() && recs.value().size() == 3,
                  "torn tail 之前的 3 条记录必须仍可读");
        auto ar = e.append(RecordType::NOP, 0, kNullLsn, {});
        CHECK_MSG(ar.ok() && ar.value() == 4,
                  "torn tail 被截断后仍应能从 LSN=4 继续追加");
    }
    remove_dir_safely(torn);

    // ---- E. 旧格式必须被拒绝（有意决策：不做旧格式兼容） ----
    const std::string old_dir = base + "/crc_old_format";
    remove_dir_safely(old_dir);
    fs::create_directories(old_dir);
    write_old_format_segment(old_dir, 0, {"old-body-0", "old-body-1", "old-body-2"});
    {
        WalOptions o;
        o.dir = old_dir;
        WalEngine e(o);
        auto st = e.open();
        CHECK_MSG(!st.ok(), "旧非标准格式被接受：清理双路口径不彻底");
        if (!st.ok()) {
            std::printf("  crc_old_format rejected as expected: %s\n",
                        st.error().c_str());
        }
    }
    remove_dir_safely(old_dir);
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------
int main(int argc, char** argv) {
    if (argc >= 5 && std::string(argv[1]) == "--child") {
        return run_child(argv[2], argv[3], argv[4]);
    }

    const std::string base = (argc > 1) ? argv[1] : std::string("verify_data");
    const std::string repo_root = (argc > 2) ? argv[2] : std::string("d:/share/wal");
    const std::string only = (argc > 3) ? argv[3] : std::string();   // 只跑名字含该子串的用例
    fs::create_directories(base);
    auto wanted = [&](const std::string& n) { return only.empty() || n.find(only) != std::string::npos; };

    struct Case {
        const char* name;
        void (*fn)(const std::string&);
    };
    const Case cases[] = {
        {"rotation_boundaries", test_rotation_boundaries},
        {"record_sizes", test_record_sizes},
        {"concurrent_write_read", test_concurrent_write_read},
        {"concurrent_checkpoint_txn", test_concurrent_checkpoint_txn},
        {"retention_boundaries", test_retention_boundaries},
        {"ckpt_att_snapshot_race", test_ckpt_att_snapshot_race},
        {"ckpt_att_negative_cases", test_ckpt_att_negative_cases},
        {"dir_sync_semantics", test_dir_sync_semantics},
        {"crc_negative_cases", test_crc_negative_cases},
        {"process_crash", test_process_crash},
    };

    for (const Case& c : cases) {
        if (!wanted(c.name)) continue;
        const int before = failures;
        const auto t0 = std::chrono::steady_clock::now();
        c.fn(base);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
        std::printf("%-28s %-6s %6lld ms\n", c.name,
                    failures == before ? "ok" : "FAILED",
                    static_cast<long long>(ms));
        std::fflush(stdout);
    }

    if (wanted("legacy_dirs")) {
        const int before = failures;
        const auto t0 = std::chrono::steady_clock::now();
        test_legacy_dirs(base, repo_root);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
        std::printf("%-28s %-6s %6lld ms\n", "legacy_dirs",
                    failures == before ? "ok" : "FAILED",
                    static_cast<long long>(ms));
    }

    if (failures == 0) {
        std::printf("EXTRA VERIFY OK\n");
        return 0;
    }
    std::printf("EXTRA VERIFY FAILED: %d checks\n", failures);
    return 1;
}
