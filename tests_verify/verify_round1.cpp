#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <vector>

#include "wal/buffer_pool.h"
#include "wal/checkpoint.h"
#include "wal/data_record.h"
#include "wal/format.h"
#include "wal/redo.h"
#include "wal/transaction.h"
#include "wal/wal_engine.h"

namespace fs = std::filesystem;

static int g_failed = 0;

static void check(bool cond, const char* what) {
    std::printf("%s: %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) ++g_failed;
}

static wal::WalOptions opts(const std::string& dir, uint64_t seg_cap = 1u << 20) {
    wal::WalOptions o;
    o.dir = dir;
    o.segment_capacity = seg_cap;
    return o;
}

// ---------------------------------------------------------------------------
// T1: 崩溃留下「半截段头」（4 字节）后，第一次 open 会重建段头，
//     但重建时没有定位到 offset 0；第二次 open 应当能打开，实际会失败。
// ---------------------------------------------------------------------------
static void test_torn_segment_header() {
    std::printf("\n--- T1 torn segment header ---\n");
    const std::string dir = "D:/share/wal/build_review/tmp/t1";
    fs::remove_all(dir);
    fs::create_directories(dir);

    {
        std::ofstream f(dir + "/0000000000000000.wal", std::ios::binary);
        // 模拟掉电：段头只落下了 magic 这 4 个字节。
        uint32_t magic = wal::kSegmentMagic;
        f.write(reinterpret_cast<const char*>(&magic), 4);
    }

    {
        wal::WalEngine first(opts(dir));
        auto st1 = first.open();
        std::printf("first open: %s\n", st1.ok() ? "OK" : st1.error().c_str());
        check(st1.ok(), "first open after torn header succeeds (rebuilds header)");

        auto l = first.append(wal::RecordType::BEGIN, 1, wal::kNullLsn, {});
        if (l.ok()) {
            first.flush(l.value());
        }
    }

    {
        wal::WalEngine second(opts(dir));
        auto st2 = second.open();
        std::printf("second open: %s\n", st2.ok() ? "OK" : st2.error().c_str());
        check(st2.ok(), "re-open after rebuild must succeed (S4 fixed)");
    }
}

// ---------------------------------------------------------------------------
// T2: 空闲库（有检查点、无活跃事务、无脏页）上 compute_truncate_lsn 返回 0，
//     把 0 交给 truncate 会清空整个 WAL（包括检查点本身）。
// ---------------------------------------------------------------------------
static void test_truncate_zero_wipes_wal() {
    std::printf("\n--- T2 compute_truncate_lsn == 0 then truncate ---\n");
    const std::string dir = "D:/share/wal/build_review/tmp/t2";
    const std::string pages = "D:/share/wal/build_review/tmp/t2.pages";
    fs::remove_all(dir);
    fs::remove(pages);
    fs::create_directories(dir);

    wal::WalEngine w(opts(dir));
    auto st = w.open();
    check(st.ok(), "engine open");

    auto b = w.append(wal::RecordType::BEGIN, 7, wal::kNullLsn, {});
    auto u = w.append(wal::RecordType::COMMIT, 7,
                      b.ok() ? b.value() : wal::kNullLsn, {});
    if (u.ok()) w.flush(u.value());

    auto store = std::make_unique<wal::FilePageStore>(pages);
    wal::BufferPool pool(std::move(store), wal::BufferPoolOptions{});
    auto ck = wal::create_checkpoint(w, pool);
    check(ck.ok(), "create_checkpoint on idle db");

    auto limit = wal::compute_truncate_lsn(w, nullptr);
    std::printf("compute_truncate_lsn = %s (%llu)\n",
                limit.ok() ? "ok" : "err",
                static_cast<unsigned long long>(limit.ok() ? limit.value() : 0));
    check(limit.ok() && limit.value() != wal::kNullLsn,
          "idle db no longer yields truncate point 0 (S5 fixed)");
    if (limit.ok()) {
        auto before = w.scan(1, w.next_lsn());
        // BEGIN + COMMIT + CHECKPOINT_BEGIN + CHECKPOINT_END
        check(before.ok() && before.value().size() == 4, "wal has 4 records before truncate");

        // 0 必须被最低层拒绝（不能只靠上层修复）
        auto tr0 = w.truncate(wal::kNullLsn);
        check(!tr0.ok(), "truncate(kNullLsn) is rejected");

        auto tr = w.truncate(limit.value());
        std::printf("truncate(%llu): %s\n",
                    static_cast<unsigned long long>(limit.value()),
                    tr.ok() ? "OK" : tr.error().c_str());
        check(tr.ok(), "safe truncate point accepted");

        auto after = w.scan(1, w.next_lsn());
        std::printf("records after truncate = %zu\n",
                    after.ok() ? after.value().size() : static_cast<size_t>(-1));
        check(after.ok() && !after.value().empty(),
              "truncate no longer wipes the whole WAL (S5 fixed)");
    }
}

// ---------------------------------------------------------------------------
// T3: redo 阶段没有刷页压力：脏页不可驱逐，工作集超过 capacity 即失败。
// ---------------------------------------------------------------------------
static void test_redo_capacity_exhaustion() {
    std::printf("\n--- T3 redo working set > pool capacity ---\n");
    const std::string dir = "D:/share/wal/build_review/tmp/t3";
    const std::string pages = "D:/share/wal/build_review/tmp/t3.pages";
    fs::remove_all(dir);
    fs::remove(pages);
    fs::create_directories(dir);

    wal::WalEngine w(opts(dir));
    auto st = w.open();
    check(st.ok(), "engine open");

    wal::Lsn prev = wal::kNullLsn;
    for (uint64_t i = 1; i <= 10; ++i) {
        wal::DataChange c;
        c.page_id = i;
        c.offset_in_page = 0;
        c.old_value = {std::byte{0x11}};
        c.new_value = {std::byte{0x22}};
        auto body = wal::encode_data_change(c);
        auto l = w.append(wal::RecordType::UPDATE, 1, prev, std::move(body));
        if (!l.ok()) {
            std::printf("append(%llu) failed: %s\n",
                        static_cast<unsigned long long>(i), l.error().c_str());
            check(false, "append 10 updates");
            return;
        }
        prev = l.value();
    }
    w.flush(prev);

    // 4 帧的池，redo 需要触碰 10 个不同页。
    auto store = std::make_unique<wal::FilePageStore>(pages);
    wal::BufferPool pool(std::move(store), wal::BufferPoolOptions{4});

    auto rr = wal::redo(w, pool, 1, w.next_lsn());
    std::printf("redo: %s\n", rr.ok() ? "OK" : rr.error().c_str());
    check(rr.ok(), "redo must succeed with 10 distinct pages (S7 fixed)");
}

// ---------------------------------------------------------------------------
// T4: 运行期事务的工作集超过池容量（S7 的运行期部分）。
// ---------------------------------------------------------------------------
static void test_runtime_txn_capacity() {
    std::printf("\n--- T4 runtime txn working set > pool capacity ---\n");
    const std::string dir = "D:/share/wal/build_review/tmp/t4";
    const std::string pages = "D:/share/wal/build_review/tmp/t4.pages";
    fs::remove_all(dir);
    fs::remove(pages);
    fs::create_directories(dir);

    wal::WalEngine w(opts(dir));
    auto st = w.open();
    check(st.ok(), "engine open");

    auto store = std::make_unique<wal::FilePageStore>(pages);
    wal::BufferPool pool(std::move(store), wal::BufferPoolOptions{2});

    wal::Transaction txn(w, pool, wal::allocate_txn_id().value());
    auto b = txn.begin();
    check(b.ok(), "txn begin");
    std::byte oldv{0x11}, newv{0x22};
    bool all_ok = true;
    for (uint64_t i = 1; i <= 10; ++i) {
        auto u = txn.update(i, 0, &oldv, 1, &newv);
        if (!u.ok()) {
            std::printf("update(page %llu) failed: %s\n",
                        static_cast<unsigned long long>(i),
                        u.error().c_str());
            all_ok = false;
            break;
        }
    }
    check(all_ok, "10 updates across 10 pages with a 2-frame pool");
    auto c = txn.commit();
    std::printf("commit: %s\n", c.ok() ? "OK" : c.error().c_str());
    check(c.ok(), "commit after capacity-triggered flush");
}

int main() {
    test_torn_segment_header();
    test_truncate_zero_wipes_wal();
    test_redo_capacity_exhaustion();
    test_runtime_txn_capacity();
    std::printf("\n%s (%d failed)\n", g_failed == 0 ? "ALL PASS" : "SOME CHECKS FAILED", g_failed);
    return g_failed == 0 ? 0 : 1;
}
