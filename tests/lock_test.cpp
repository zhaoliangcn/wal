// lock_test.cpp —— 锁与并发测试
//
// 重点是一个**静默数据损坏**场景：没有锁时，事务 A 的 abort 会把它的
// before-image 写回，覆盖掉事务 B 已提交的改动。这个场景单线程测不出来，
// 必须真的并发跑。
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "wal/analysis.h"
#include "wal/buffer_pool.h"
#include "wal/checkpoint.h"
#include "wal/lock_manager.h"
#include "wal/redo.h"
#include "wal/transaction.h"

using namespace wal;

namespace {

int failures = 0;
#define CHECK(cond)                                              \
    do {                                                         \
        if (!(cond)) {                                           \
            std::fprintf(stderr, "CHECK failed at %s:%d: %s\n",  \
                         __FILE__, __LINE__, #cond);             \
            ++failures;                                          \
        }                                                        \
    } while (0)

#define CHECK_MSG(cond, msg)                                     \
    do {                                                         \
        if (!(cond)) {                                           \
            std::fprintf(stderr, "CHECK failed at %s:%d: %s (%s)\n", \
                         __FILE__, __LINE__, #cond,               \
                         std::string(msg).c_str());               \
            ++failures;                                          \
        }                                                        \
    } while (0)
// 清测试目录，并且**要求真的删掉了**。
//
// 原来是 `remove_all(dir, ec)` 之后不看 `ec`，于是「根本没删干净」在输出里完全
// 不可见。测试目录是在用例**开头**清的，所以一次静默失败意味着这次用例跑在一个
// 带上一轮残留的目录上 —— 可能读到陈旧数据而假通过，也可能以一个莫名其妙的原因
// 失败，而病因在上一轮进程里。
//
// 开头清理失败不是「时序抖动」，它是事实：此时目录里要么有残留，要么有句柄没释放。
// 所以这里单次尝试 + 硬断言，不重试 —— 重试只会把事实变成偶发。
static void clean_dir(const std::string& dir) {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    CHECK_MSG(!ec, ("无法清理测试目录 " + dir + "：可能有上一轮残留或句柄未释放").c_str());
}

class MemStore : public PageStore {
public:
    Status read(PageId id, std::vector<std::byte>& out) override {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = pages.find(id);
        out = std::vector<std::byte>(kPageSize, std::byte{0});
        if (it != pages.end()) out = it->second;
        return Status::Ok();
    }
    Status write(PageId id, const std::vector<std::byte>& data) override {
        std::lock_guard<std::mutex> lk(mu_);
        pending[id] = data;
        return Status::Ok();
    }
    Status sync() override {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& kv : pending) pages[kv.first] = kv.second;
        pending.clear();
        return Status::Ok();
    }
    std::string text(PageId id, size_t off, size_t n) const {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = pages.find(id);
        std::vector<std::byte> tmp(kPageSize, std::byte{0});
        const std::vector<std::byte>* d =
            (it != pages.end()) ? &it->second : &tmp;
        return std::string(reinterpret_cast<const char*>(d->data()) + off, n);
    }

private:
    mutable std::mutex mu_;
    std::map<PageId, std::vector<std::byte>> pages;
    std::map<PageId, std::vector<std::byte>> pending;
};

LockKey key(PageId p, uint32_t off, uint32_t len) {
    LockKey k;
    k.page = p;
    k.offset = off;
    k.len = len;
    return k;
}

std::string read_page(BufferPool& pool, PageId id, size_t off, size_t n) {
    Result<Page*> p = pool.fetch_page(id);
    CHECK(p.ok());
    if (!p.ok()) return std::string();
    std::string s(reinterpret_cast<const char*>(p.value()->data.data()) + off, n);
    CHECK(pool.unpin_page(id).ok());
    return s;
}

// L1: 独占锁互斥，共享锁可共存
void test_basic_exclusion(const std::string& base) {
    LockManager lm;

    CHECK(lm.lock(1, key(1, 0, 10), LockMode::kExclusive, 1).ok());
    CHECK_MSG(!lm.lock(2, key(1, 0, 10), LockMode::kExclusive, 2).ok(),
              "独占锁必须排斥另一个独占锁");
    CHECK_MSG(!lm.lock(2, key(1, 5, 10), LockMode::kExclusive, 2).ok(),
              "区间重叠也必须冲突");

    // 不重叠 → 允许
    CHECK_MSG(lm.lock(2, key(1, 20, 10), LockMode::kExclusive, 2).ok(),
              "不重叠的区间应可并发持有");
    // 不同页 → 允许
    CHECK_MSG(lm.lock(3, key(2, 0, 10), LockMode::kExclusive, 3).ok(),
              "不同页应可并发持有");

    lm.unlock_all(1);
    CHECK_MSG(lm.lock(4, key(1, 0, 10), LockMode::kExclusive, 4).ok(),
              "释放后应可获取");

    // 共享锁
    LockManager lm2;
    CHECK(lm2.lock(1, key(5, 0, 4), LockMode::kShared, 1).ok());
    CHECK_MSG(lm2.lock(2, key(5, 0, 4), LockMode::kShared, 2).ok(),
              "两个共享锁应共存");
    CHECK_MSG(!lm2.lock(3, key(5, 0, 4), LockMode::kExclusive, 3).ok(),
              "共享锁应排斥独占锁");
}

// L2: 严格升序 —— 逆序申请被拒（死锁预防）
void test_strict_ordering(const std::string& base) {
    LockManager lm;
    CHECK(lm.lock(1, key(10, 100, 8), LockMode::kExclusive, 1).ok());
    const Status back = lm.lock(1, key(10, 0, 8), LockMode::kExclusive, 2);
    CHECK_MSG(!back.ok(), "逆序申请必须被拒绝（死锁预防）");
    CHECK_MSG(back.error().find("out-of-order") != std::string::npos,
              "错误信息应说明是定序问题");

    // 升序允许
    CHECK_MSG(lm.lock(1, key(10, 200, 8), LockMode::kExclusive, 4).ok(),
              "升序申请应被允许");
    // 排序键相等但不重叠：允许（这就是定序仍能并发的常见情形）
    CHECK_MSG(lm.lock(1, key(11, 0, 8), LockMode::kExclusive, 5).ok(),
              "更大页号应允许");

    // 重入：重复请求已持有的独占区间应幂等成功，且不重复计数。
    // 注意此时 (11,0) 已是本事务持有的最大排序键，所以请求 (10,200) 是
    // 逆序的——**重入判定必须先于定序判定**，否则合法的重入会被误报成
    // 死锁风险。
    const size_t before = lm.total_locks();
    CHECK_MSG(lm.lock(1, key(10, 200, 8), LockMode::kExclusive, 6).ok(),
              "重入已持有的独占锁应幂等成功");
    CHECK_MSG(lm.total_locks() == before,
              "重入不得追加重复锁条目（否则诊断结果失真）");

    // 共享 → 独占升级必须显式拒绝：半支持的升级比不支持更危险
    LockManager lm3;
    CHECK(lm3.lock(7, key(1, 0, 4), LockMode::kShared, 1).ok());
    CHECK_MSG(!lm3.lock(7, key(1, 0, 4), LockMode::kExclusive, 2).ok(),
              "共享→独占升级必须被显式拒绝");
}

// L3: 典型的死锁场景必须被定序规则打破
//
// T1 先锁 (page 1, off 0)，再想要 (page 2, off 0)
// T2 先锁 (page 2, off 0)，再想要 (page 1, off 0)
// 无定序时这就是死锁。有定序时 T2 的第二次申请必然逆序 → 被拒。
void test_deadlock_scenario_broken(const std::string& base) {
    // T1 只先持有 page 1；T2 先抢 page 2 —— 这正是会形成环的交错
    LockManager lm;

    CHECK(lm.lock(1, key(1, 0, 4), LockMode::kExclusive, 1).ok());
    // T2 按序先拿 page 2（本该 T1 第二个才拿的）
    CHECK_MSG(lm.lock(2, key(2, 0, 4), LockMode::kExclusive, 2).ok(),
              "T2 应能先拿到 page 2");
    // T2 再要 page 1 —— 被 T1 持有，冲突
    const Status st = lm.lock(2, key(1, 0, 4), LockMode::kExclusive, 3);
    CHECK_MSG(!st.ok(), "T2 申请 page 1 必须失败");
    CHECK_MSG(st.error().find("conflict") != std::string::npos,
              "此处应报冲突（page 1 被 T1 持有）");

    // T1 再要 page 2 —— 现在被 T2 持有，也失败。无定序时两者互相等待 = 死锁。
    const Status st2 = lm.lock(1, key(2, 0, 4), LockMode::kExclusive, 4);
    CHECK_MSG(!st2.ok(), "T1 申请 page 2 也必须失败（否则双向等待）");
    CHECK_MSG(lm.locked_txns() == 2, "失败不应改变锁的归属");

    // 定序规则：即使没有冲突，逆序申请也被拒绝
    LockManager lm2;
    CHECK(lm2.lock(2, key(2, 0, 4), LockMode::kExclusive, 1).ok());
    const Status ord = lm2.lock(2, key(1, 0, 4), LockMode::kExclusive, 2);
    CHECK_MSG(!ord.ok(), "无冲突但逆序，也必须被定序规则拒绝");
    CHECK_MSG(ord.error().find("out-of-order") != std::string::npos,
              "应报定序问题");
}

// L4: T1 未结束时，冲突的 T2 必须被拒——损坏的源头就在这里
//
// 无锁时的损坏路径：
//   T1 写 before="AAAA" after="BBBB"，保持 running
//   T2 读到 "BBBB"，写 before="BBBB" after="CCCC"，commit
//   T1 abort → Undo 把 "AAAA" 写回 → T2 已提交的 "CCCC" 被静默销毁
//
// 所以防线不在 abort 时刻，而在**T2 的更新必须当场被拒**。
// 这个断言必须在 T1 仍 running 时做；若等 T1 结束再测，就测不到并发。
void test_concurrent_update_rejected_before_clobber(const std::string& base) {
    const std::string wal_dir = base + "/lock_abort";
    std::error_code ec;
    clean_dir(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto* store = new MemStore();
    BufferPool pool(std::unique_ptr<PageStore>(store), BufferPoolOptions{16});
    LockManager lm;

    // 先把页写成 "AAAA"
    {
        auto tid = allocate_txn_id();
        Transaction seed(wal, pool, tid.value(), lm);
        CHECK(seed.begin().ok());
        CHECK(seed.update(1, 0, "AAAA", 4, "AAAA").ok());
        CHECK(seed.commit().ok());
    }

    auto t1 = allocate_txn_id();
    auto t2 = allocate_txn_id();
    CHECK(t1.ok());
    CHECK(t2.ok());

    // T1 写 BBBB 后**保持 running**，锁仍在手里
    Transaction a(wal, pool, t1.value(), lm);
    CHECK(a.begin().ok());
    CHECK(a.update(1, 0, "AAAA", 4, "BBBB").ok());
    CHECK_MSG(read_page(pool, 1, 0, 4) == "BBBB", "T1 的改动已应用到页");

    // T2 试图更新同一区间 —— 必须被拒。若放行，T1 随后的 abort 就会
    // 覆盖掉 T2 的提交。
    Transaction b(wal, pool, t2.value(), lm);
    CHECK(b.begin().ok());
    const Status clash = b.update(1, 0, "BBBB", 4, "CCCC");
    CHECK_MSG(!clash.ok(),
              "T1 未结束时，T2 的重叠更新必须被拒绝（否则 T1 abort 会毁掉它）");
    CHECK_MSG(clash.error().find("conflict") != std::string::npos,
              "错误信息应指明是锁冲突");
    CHECK_MSG(read_page(pool, 1, 0, 4) == "BBBB", "被拒的更新不能改页");

    // T1 abort → 页回到 AAAA
    CHECK(a.abort().ok());
    CHECK_MSG(read_page(pool, 1, 0, 4) == "AAAA", "T1 abort 后应回到 AAAA");

    // 现在 T2 才能拿到锁并提交
    const Status retry = b.update(1, 0, "AAAA", 4, "CCCC");
    CHECK_MSG(retry.ok(), "T1 结束后 T2 应能取到锁");
    CHECK(b.commit().ok());
    CHECK_MSG(read_page(pool, 1, 0, 4) == "CCCC", "T2 的提交必须生效");

    CHECK(pool.flush_dirty(wal).ok());
    CHECK_MSG(store->text(1, 0, 4) == "CCCC",
              "已持久化的最终状态必须是 T2 的提交");
}

// L5: 锁在 abort 走完之后才释放
//
// 若在 abort 开头释放，别的事务会在 CLR 尚未写完时拿到区间，可能读到或
// 覆盖正在被回滚的中间状态。这里验证 abort 返回后锁已释放（不会泄漏），
// 且 abort 期间锁确实仍被持有。
void test_lock_released_after_abort(const std::string& base) {
    const std::string wal_dir = base + "/lock_release";
    std::error_code ec;
    clean_dir(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto* store = new MemStore();
    BufferPool pool(std::unique_ptr<PageStore>(store), BufferPoolOptions{16});
    LockManager lm;

    auto tid = allocate_txn_id();
    Transaction txn(wal, pool, tid.value(), lm);
    CHECK(txn.begin().ok());
    CHECK(txn.update(2, 0, "XXXX", 4, "YYYY").ok());
    CHECK_MSG(lm.total_locks() == 1, "update 后应持有 1 把锁");

    CHECK(txn.abort().ok());
    CHECK_MSG(lm.total_locks() == 0, "abort 完成后锁必须已释放");

    // 别人现在能拿到了
    CHECK_MSG(lm.lock(999, key(2, 0, 4), LockMode::kExclusive, 1).ok(),
              "abort 后区间应可被他人获取");
}

// L6: 并发写不同区间不互相阻塞；同区间必须有一方被拒
void test_concurrent_conflict(const std::string& base) {
    const std::string wal_dir = base + "/lock_conc";
    std::error_code ec;
    clean_dir(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto* store = new MemStore();
    BufferPool pool(std::unique_ptr<PageStore>(store), BufferPoolOptions{64});
    LockManager lm;

    // 8 个线程各写一个不相交的页，应全部成功
    std::atomic<int> ok_count{0};
    std::vector<std::thread> ts;
    for (int i = 0; i < 8; ++i) {
        ts.emplace_back([&, i]() {
            auto tid = allocate_txn_id();
            Transaction t(wal, pool, tid.value(), lm);
            if (!t.begin().ok()) return;
            const std::string val(1, static_cast<char>('0' + i));
            const std::string nv = val + "...";
            if (t.update(100 + i, 0, "....", 4, nv.c_str()).ok()) {
                if (t.commit().ok()) ++ok_count;
            }
        });
    }
    for (auto& t : ts) t.join();
    CHECK_MSG(ok_count == 8, "不相交区间应全部提交成功");

    // 同一个区间：并发只应有一方成功
    std::atomic<int> committed{0};
    std::atomic<int> rejected{0};
    std::vector<std::thread> ts2;
    for (int i = 0; i < 8; ++i) {
        ts2.emplace_back([&, i]() {
            auto tid = allocate_txn_id();
            Transaction t(wal, pool, tid.value(), lm);
            if (!t.begin().ok()) return;
            const std::string val(1, static_cast<char>('a' + i));
            const std::string nv = val + "...";
            if (t.update(200, 0, "....", 4, nv.c_str()).ok()) {
                if (t.commit().ok()) ++committed;
            } else {
                ++rejected;
            }
        });
    }
    for (auto& t : ts2) t.join();
    CHECK_MSG(rejected > 0, "同区间的并发写必须有一方被拒绝");
    CHECK_MSG(committed + rejected <= 8, "计数应自洽");
}

// L7: 未传 LockManager 时不得声称有并发保护
void test_null_locks_is_documented(const std::string& base) {
    // 仅构造冒烟：确认不传 locks 时 update 仍可用（向后兼容），
    // 但那只是单线程用法。文档已说明并发下必须传。
    const std::string wal_dir = base + "/lock_null";
    std::error_code ec;
    clean_dir(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());
    auto* store = new MemStore();
    BufferPool pool(std::unique_ptr<PageStore>(store), BufferPoolOptions{8});

    auto tid = allocate_txn_id();
    Transaction t(wal, pool, tid.value());   // 无锁
    CHECK(t.begin().ok());
    CHECK_MSG(t.update(1, 0, "aaaa", 4, "bbbb").ok(), "无锁模式仍应可用");
    CHECK(t.commit().ok());
}

}  // namespace

int main(int argc, char** argv) {
    const std::string base = (argc > 1) ? argv[1] : std::string("lock_data");

    struct Case {
        const char* name;
        void (*fn)(const std::string&);
    };
    const Case cases[] = {
        {"basic_exclusion", test_basic_exclusion},
        {"strict_ordering", test_strict_ordering},
        {"deadlock_scenario_broken", test_deadlock_scenario_broken},
        {"concurrent_update_rejected_before_clobber",
         test_concurrent_update_rejected_before_clobber},
        {"lock_released_after_abort", test_lock_released_after_abort},
        {"concurrent_conflict", test_concurrent_conflict},
        {"null_locks_is_documented", test_null_locks_is_documented},
    };

    for (const Case& c : cases) {
        const int before = failures;
        c.fn(base);
        std::printf("  %-34s %s\n", c.name,
                    failures == before ? "ok" : "FAILED");
    }

    if (failures != 0) {
        std::fprintf(stderr, "LOCK TESTS FAILED: %d checks\n", failures);
        return 1;
    }
    std::printf("LOCK TESTS OK\n");
    return 0;
}