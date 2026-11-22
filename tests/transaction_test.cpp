// transaction_test.cpp —— 事务层测试
//
// 三条核心保证：
//   1. WAL-before-page 的**顺序**：日志先写、页才动。调用方无别的路径。
//   2. commit 返回时 COMMIT 已持久化 —— 否则「提交成功」是谎言
//   3. abort 真的把 before-image 恢复回去，且日志留下 CLR + ABORT
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "wal/checkpoint.h"
#include "wal/analysis.h"
#include "wal/buffer_pool.h"
#include "wal/fault_injector.h"
#include "wal/data_record.h"
#include "wal/redo.h"
#include "wal/transaction.h"
#include "wal/txn_registry.h"

#include "intentional_leak.h"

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
        auto it = pages.find(id);
        out = std::vector<std::byte>(kPageSize, std::byte{0});
        if (it != pages.end()) out = it->second;
        return Status::Ok();
    }
    Status write(PageId id, const std::vector<std::byte>& data) override {
        pending[id] = data;
        return Status::Ok();
    }
    Status sync() override {
        for (auto& kv : pending) pages[kv.first] = kv.second;
        pending.clear();
        return Status::Ok();
    }
    std::string text(PageId id, size_t off, size_t n) const {
        auto it = pages.find(id);
        std::vector<std::byte> tmp(kPageSize, std::byte{0});
        const std::vector<std::byte>* d =
            (it != pages.end()) ? &it->second : &tmp;
        return std::string(reinterpret_cast<const char*>(d->data()) + off, n);
    }
    std::map<PageId, std::vector<std::byte>> pages;
    std::map<PageId, std::vector<std::byte>> pending;
};

struct Fixture {
    std::string dir;
    WalEngine* wal{nullptr};
    MemStore* store{nullptr};
    std::unique_ptr<BufferPool> pool;

    void init(const std::string& base, const char* name, size_t cap = 16) {
        dir = base + "/" + name;
        std::error_code ec;
        clean_dir(dir);
        auto* w = new WalEngine(WalOptions{dir});
        CHECK(w->open().ok());
        wal = w;
        auto* s = new MemStore();
        store = s;
        pool.reset(new BufferPool(std::unique_ptr<PageStore>(s),
                                  BufferPoolOptions{cap}));
    }
    void done() {
        pool.reset();
        delete wal;
        wal = nullptr;
    }
    ~Fixture() { done(); }
};

std::string read_page(BufferPool& pool, PageId id, size_t off, size_t n) {
    Result<Page*> p = pool.fetch_page(id);
    CHECK(p.ok());
    if (!p.ok()) return std::string();
    std::string s(reinterpret_cast<const char*>(p.value()->data.data()) + off, n);
    CHECK(pool.unpin_page(id).ok());
    return s;
}

// T1: begin + update + commit 的正常路径
void test_basic_commit(const std::string& base) {
    Fixture f;
    f.init(base, "txn_basic");

    auto tid = allocate_txn_id();
    CHECK(tid.ok());
    Transaction txn(*f.wal, *f.pool, tid.value());
    CHECK(txn.state() == TxnRunState::kNew);
    CHECK(txn.begin().ok());
    CHECK(txn.state() == TxnRunState::kRunning);

    CHECK(txn.update(1, 0, "aaaa", 4, "bbbb").ok());
    CHECK_MSG(read_page(*f.pool, 1, 0, 4) == "bbbb", "update 应已改页");
    CHECK(txn.commit().ok());
    CHECK(txn.finished());

    // COMMIT 必须已持久化
    CHECK_MSG(f.wal->durable_lsn() >= txn.last_lsn(),
              "commit 返回时 COMMIT 必须已持久化");
    CHECK(f.pool->flush_dirty(*f.wal).ok());
    CHECK_MSG(f.store->text(1, 0, 4) == "bbbb", "提交后刷盘应持久化新值");
}

// T2: commit 返回时 durable_lsn >= commit_lsn（不可省的那次 fsync）
void test_commit_durability(const std::string& base) {
    Fixture f;
    f.init(base, "txn_durable");

    auto tid = allocate_txn_id();
    Transaction txn(*f.wal, *f.pool, tid.value());
    CHECK(txn.begin().ok());
    CHECK(txn.update(2, 10, "cccc", 4, "dddd").ok());
    const Lsn before_commit = f.wal->next_lsn();
    CHECK(txn.commit().ok());

    // 不做任何额外 flush：commit 自己必须已完成持久化
    CHECK_MSG(f.wal->durable_lsn() >= before_commit,
              "commit 返回后 durable_lsn 必须已覆盖 COMMIT 记录");
    CHECK_MSG(f.wal->durable_lsn() >= txn.last_lsn(),
              "durable_lsn 必须 >= commit_lsn");
}

// T3: abort 把 before-image 恢复回去，并留下 CLR + ABORT
void test_abort_restores_and_logs(const std::string& base) {
    Fixture f;
    f.init(base, "txn_abort");

    auto tid = allocate_txn_id();
    Transaction txn(*f.wal, *f.pool, tid.value());
    CHECK(txn.begin().ok());
    CHECK(txn.update(3, 0, "orig", 4, "mod1").ok());
    CHECK(txn.update(3, 4, "orig", 4, "mod2").ok());
    CHECK(read_page(*f.pool, 3, 0, 8) == "mod1mod2");

    const Status ab_st = txn.abort();
    CHECK_MSG(ab_st.ok(), "abort 应成功");
    if (!ab_st.ok()) std::fprintf(stderr, "abort error: %s\n", ab_st.error().c_str());
    CHECK(txn.state() == TxnRunState::kAborted);
    CHECK_MSG(read_page(*f.pool, 3, 0, 8) == "origorig",
              "abort 应恢复全部 before-image");

    // abort 必须已落盘
    CHECK_MSG(f.store->text(3, 0, 8) == "origorig",
              "abort 的回滚结果必须已持久化");

    // 日志里应有 CLR 与 ABORT，且链完整
    const auto recs = f.wal->scan(1, f.wal->next_lsn());
    CHECK(recs.ok());
    int clr = 0, ab = 0;
    for (const WalRecord& r : recs.value()) {
        const auto t = static_cast<RecordType>(r.header.type);
        if (t == RecordType::CLR) ++clr;
        if (t == RecordType::ABORT) ++ab;
    }
    CHECK_MSG(clr == 2, "两条更新应写 2 条 CLR");
    CHECK_MSG(ab == 1, "abort 应写 1 条 ABORT");
    CHECK_MSG(verify_txn_chains(*f.wal, 1, f.wal->next_lsn()).ok(),
              "abort 后的日志链必须完整");
}

// T4: 非 running 状态的操作一律被拒绝
void test_reject_updates_after_finish(const std::string& base) {
    Fixture f;
    f.init(base, "txn_state");

    auto tid = allocate_txn_id();
    Transaction txn(*f.wal, *f.pool, tid.value());

    // 未 begin 不得 update
    CHECK_MSG(!txn.update(1, 0, "a", 1, "b").ok(), "未 begin 不得 update");
    CHECK_MSG(!txn.commit().ok(), "未 begin 不得 commit");

    CHECK(txn.begin().ok());
    CHECK_MSG(!txn.begin().ok(), "已 begin 不得重复 begin");
    CHECK(txn.update(1, 0, "a", 1, "b").ok());
    CHECK(txn.commit().ok());

    // 已提交：任何写都必须拒绝
    CHECK_MSG(!txn.update(1, 0, "b", 1, "c").ok(), "已提交不得 update");
    CHECK_MSG(!txn.commit().ok(), "已提交不得重复 commit");
    CHECK_MSG(!txn.abort().ok(), "已提交不得 abort");
}

// T5: 等长约束 —— 变长更新必须被拒绝，且页不能变
void test_reject_variable_length_update(const std::string& base) {
    Fixture f;
    f.init(base, "txn_varlen");

    auto tid = allocate_txn_id();
    Transaction txn(*f.wal, *f.pool, tid.value());
    CHECK(txn.begin().ok());

    // 等长的应正常
    CHECK(txn.update(1, 0, "aaaa", 4, "bbbb").ok());
    CHECK(read_page(*f.pool, 1, 0, 4) == "bbbb");

    // 变长必须被拒绝。注意 API 只接受 (old, len, new) 三元组 —— new 与
    // old 共用 len，**根本没有表达变长的方式**。所以这条断言检查的是
    // 下层的 validate_update_lengths 是否拦得住绕开事务层的调用
    // （例如 redo 期间遇到外部产生的变长记录）。
    DataChange vc;
    vc.page_id = 1;
    vc.offset_in_page = 0;
    vc.old_value = std::vector<std::byte>(4, std::byte{0});
    vc.new_value = std::vector<std::byte>(5, std::byte{0});
    CHECK_MSG(!validate_update_lengths(vc).ok(),
              "变长 DataChange 必须被 validate_update_lengths 拒绝");

    // 被拒绝的变长记录不得影响页内容
    CHECK(read_page(*f.pool, 1, 0, 4) == "bbbb");
}

// T6: 边界检查 —— 越界与空区间
void test_update_bounds(const std::string& base) {
    Fixture f;
    f.init(base, "txn_bounds");

    auto tid = allocate_txn_id();
    Transaction txn(*f.wal, *f.pool, tid.value());
    CHECK(txn.begin().ok());

    CHECK_MSG(!txn.update(1, 0, nullptr, 0, "x").ok(), "空区间必须被拒绝");
    CHECK_MSG(!txn.update(1, kPageSize - 2, "ab", 4, "cd").ok(),
              "越过页尾必须被拒绝");
    CHECK_MSG(!txn.update(1, kPageSize - 4, "ab", 4, nullptr).ok(),
              "new_value 为 nullptr 必须被拒绝");

    // 恰好贴页尾应允许
    CHECK_MSG(txn.update(1, kPageSize - 4, "aaaa", 4, "bbbb").ok(),
              "恰好到页尾应允许");
}

// T7: 析构未提交事务必须回滚，不能把「放弃」变成「提交」
void test_destructor_aborts(const std::string& base) {
    Fixture f;
    f.init(base, "txn_dtor");

    auto tid = allocate_txn_id();
    {
        Transaction txn(*f.wal, *f.pool, tid.value());
        CHECK(txn.begin().ok());
        CHECK(txn.update(5, 0, "orig", 4, "modx").ok());
        CHECK(read_page(*f.pool, 5, 0, 4) == "modx");
        // 不 commit，直接析构
    }
    CHECK_MSG(read_page(*f.pool, 5, 0, 4) == "orig",
              "析构未提交事务应回滚，不能留下已提交的页");
    CHECK_MSG(f.store->text(5, 0, 4) == "orig",
              "析构回滚的结果必须已落盘");

    // 该事务在日志里应是已回滚状态
    const AnalysisResult an = analyze(*f.wal, 1, f.wal->next_lsn());
    CHECK_MSG(an.active_txns.empty(), "已 abort 的事务不应留在 ATT");
}

// T11: 链上出现 CLR 后紧跟 ABORT —— ATT 必须清空该事务
//
// 这条针对 analyze() 的一个真实缺陷：CLR 的 prev_lsn 复用为
// undo_next_lsn，若把它当普通记录做链校验就会判成「链断裂」，
// chain_broken 随后让 ABORT 被跳过，事务永远留在 ATT 里 —— 恢复时
// 会被反复回滚，且 ATT 永远非空。
void test_clr_then_abort_leaves_att(const std::string& base) {
    Fixture f;
    f.init(base, "txn_clr_att", 32);

    auto tid = allocate_txn_id();
    CHECK(tid.ok());
    Transaction txn(*f.wal, *f.pool, tid.value());
    CHECK(txn.begin().ok());
    CHECK(txn.update(70, 0, "aaa", 3, "bbb").ok());
    CHECK(txn.update(70, 3, "ccc", 3, "ddd").ok());
    CHECK(txn.abort().ok());          // 写 2 条 CLR + 1 条 ABORT

    const auto recs = f.wal->scan(1, f.wal->next_lsn());
    CHECK(recs.ok());
    int clr = 0, ab = 0;
    for (const WalRecord& r : recs.value()) {
        const auto t = static_cast<RecordType>(r.header.type);
        if (t == RecordType::CLR) ++clr;
        if (t == RecordType::ABORT) ++ab;
    }
    CHECK_MSG(clr == 2, "应有 2 条 CLR");
    CHECK_MSG(ab == 1, "应有 1 条 ABORT");

    const AnalysisResult an = analyze(*f.wal, 1, f.wal->next_lsn());
    CHECK_MSG(an.broken_chains == 0, "正常的 CLR+ABORT 不该被判为链断裂");
    CHECK_MSG(an.active_txns.empty(),
              "CLR 之后的 ABORT 必须让事务离开 ATT");
}

// T8: 多事务交错 —— 各自独立回滚，互不干扰
void test_interleaved_transactions(const std::string& base) {
    Fixture f;
    f.init(base, "txn_interleave", 32);

    auto t1 = allocate_txn_id();
    auto t2 = allocate_txn_id();
    Transaction a(*f.wal, *f.pool, t1.value());
    Transaction b(*f.wal, *f.pool, t2.value());
    CHECK(a.begin().ok());
    CHECK(b.begin().ok());

    CHECK(a.update(10, 0, "aaaa", 4, "A1__").ok());
    CHECK(b.update(20, 0, "bbbb", 4, "B1__").ok());
    CHECK(a.update(10, 4, "cccc", 4, "A2__").ok());
    CHECK(b.update(20, 4, "dddd", 4, "B2__").ok());

    // a 提交，b 回滚
    CHECK(a.commit().ok());
    CHECK(b.abort().ok());

    CHECK_MSG(read_page(*f.pool, 10, 0, 8) == "A1__A2__", "a 的改动应保留");
    CHECK_MSG(read_page(*f.pool, 20, 0, 8) == "bbbbdddd", "b 的改动应被撤销");

    CHECK_MSG(verify_txn_chains(*f.wal, 1, f.wal->next_lsn()).ok(),
              "交错事务的日志链必须完整");
}

// T9: 崩溃恢复 —— 未提交事务被恢复期 Undo 撤销，已提交事务保留
void test_crash_recovery_via_analysis(const std::string& base) {
    Fixture f;
    f.init(base, "txn_crash", 32);

    const auto t1 = allocate_txn_id();
    const auto t2 = allocate_txn_id();
    CHECK(t1.ok());
    CHECK(t2.ok());

    {
        Transaction a(*f.wal, *f.pool, t1.value());
        CHECK(a.begin().ok());
        CHECK(a.update(30, 0, "keep", 4, "CMTD").ok());
        CHECK(a.commit().ok());

        // b 不 commit：作用域结束时析构会 abort()，于是这条路径同时覆盖
        // 「析构回滚」与「回滚后 redo 仍幂等」。
        Transaction b(*f.wal, *f.pool, t2.value());
        CHECK(b.begin().ok());
        CHECK(b.update(40, 0, "keep", 4, "LOST").ok());
    }

    const AnalysisResult an = analyze(*f.wal, 1, f.wal->next_lsn());
    // t1 已提交、t2 已 abort → ATT 应为空
    CHECK_MSG(an.active_txns.empty(), "已结束事务不应留在 ATT");

    auto rr = redo(*f.wal, *f.pool, 1, f.wal->next_lsn());
    CHECK(rr.ok());
    CHECK_MSG(read_page(*f.pool, 30, 0, 4) == "CMTD", "已提交数据应保留");
    CHECK_MSG(read_page(*f.pool, 40, 0, 4) == "keep", "已回滚数据应保持原值");
}

// T10: 真崩溃 —— 绕过 Transaction 手工构造未提交状态，恢复期必须撤销
void test_real_uncommitted_undo(const std::string& base) {
    Fixture f;
    f.init(base, "txn_real_crash", 32);

    // 事务 1：已提交
    auto t1 = allocate_txn_id();
    {
        Transaction a(*f.wal, *f.pool, t1.value());
        CHECK(a.begin().ok());
        CHECK(a.update(50, 0, "orig", 4, "GOOD").ok());
        CHECK(a.commit().ok());
    }

    // 事务 2：只 begin + update，**不 commit 也不 abort**（保持 running）
    //
    // 不能靠「泄漏 Transaction」来模拟崩溃：析构函数会 abort()，那测的是
    // 正常回滚而非恢复。正确做法是手工 append 日志 + 直接改页，完全绕开
    // Transaction ——这才是崩溃后日志与页的真实状态。
    DataChange c;
    c.page_id = 60;
    c.offset_in_page = 0;
    c.old_value = std::vector<std::byte>(4, std::byte{0});
    c.new_value = std::vector<std::byte>(4, std::byte{0});
    const std::string oldv = "orig";
    const std::string newv = "BAD!";
    std::memcpy(c.old_value.data(), oldv.data(), oldv.size());
    std::memcpy(c.new_value.data(), newv.data(), newv.size());
    auto bgn = f.wal->append(RecordType::BEGIN, 777, kNullLsn, {});
    CHECK(bgn.ok());
    auto upd = f.wal->append(RecordType::UPDATE, 777, bgn.value(),
                             encode_data_change(c));
    CHECK(upd.ok());
    CHECK(apply_change(*f.pool, c, upd.value(), /*undo_action=*/false).ok());
    // 崩溃现场的前提是**日志已落盘**：append 只分配 LSN 并入队，不等待
    // 持久化；而 analyze/scan 读的是段文件，看不到还在 ring 里的记录。
    // 不显式 flush 就分析，ATT 里根本不会有 txn 777（探针实测：不 flush
    // 时 scanned=3/att=0，flush 后 scanned=5/att=1）。Windows 上写线程
    // 抢先落盘会掩盖这个缺口，于是同一份测试在 Linux 上稳定失败——本质
    // 是测试赌了异步刷盘的时序，而不是引擎行为差异。
    CHECK(f.wal->flush(upd.value()).ok());
    const Lsn end = f.wal->next_lsn();

    const AnalysisResult an = analyze(*f.wal, 1, end);
    CHECK_MSG(an.active_txns.size() == 1, "未提交事务应在 ATT 中");

    const Lsn redo_start = compute_redo_start(DirtyPageTable{{50, 1}, {60, 8}});
    auto rr = redo(*f.wal, *f.pool, redo_start, end);
    CHECK(rr.ok());

    auto ur = undo(*f.wal, *f.pool, an);
    CHECK_MSG(ur.ok(), "恢复期 undo 应成功");
    CHECK_MSG(read_page(*f.pool, 50, 0, 4) == "GOOD", "已提交事务应保留");
    CHECK_MSG(read_page(*f.pool, 60, 0, 4) == "orig",
              "未提交事务必须被撤销为原值");

    // 回滚后该事务不再活跃
    const AnalysisResult an2 = analyze(*f.wal, 1, f.wal->next_lsn());
    CHECK_MSG(an2.active_txns.empty(), "回滚后不应再有活跃事务");
}

// T11: 无锁事务误用的结构化防御 —— 运行时 abort 路径（roadmap 1.4a）
//
// 场景是 lock_test L4 的「无锁版本」：锁缺失时没有任何东西阻止这类交错，
// 而它的后果是**静默销毁已提交数据**。
//
//   T1（无锁）写 [0,4) "AAAA"→"BBBB"，保持 running
//   T2（无锁）读到 "BBBB"，写 "BBBB"→"CCCC"，commit
//   T1 abort → 若把 before-image "AAAA" 写回，T2 已提交的 CCCC 就没了
//
// 旧行为（WAL_UNDO_VERIFY=off 可复现）：abort 成功、页变成 AAAA、没有任何
// 报错——那是最坏的一种失败。现在 abort 在写 CLR **之前**校验
// 「页当前值 == 待回滚记录的 after-image」，不符即中止。
void test_abort_rejects_clobber_of_committed(const std::string& base) {
    Fixture f;
    f.init(base, "txn_undo_guard", 16);

    // 页 1 = "AAAA"（一条已提交的种子更新）
    {
        auto tid = allocate_txn_id();
        Transaction seed(*f.wal, *f.pool, tid.value());
        CHECK(seed.begin().ok());
        CHECK(seed.update(1, 0, "AAAA", 4, "AAAA").ok());
        CHECK(seed.commit().ok());
    }

    auto t1 = allocate_txn_id();
    Transaction loser(*f.wal, *f.pool, t1.value());   // 无锁
    CHECK(loser.begin().ok());
    CHECK(loser.update(1, 0, "AAAA", 4, "BBBB").ok());
    CHECK_MSG(read_page(*f.pool, 1, 0, 4) == "BBBB", "loser 的改动已上页");

    // winner：无锁，读到的就是 loser 写下的 BBBB
    {
        auto t2 = allocate_txn_id();
        Transaction winner(*f.wal, *f.pool, t2.value());
        CHECK(winner.begin().ok());
        CHECK(winner.update(1, 0, "BBBB", 4, "CCCC").ok());
        CHECK(winner.commit().ok());
    }
    CHECK_MSG(read_page(*f.pool, 1, 0, 4) == "CCCC", "winner 的提交已在页上");

    const Lsn lsn_before_abort = f.wal->next_lsn();
    const size_t mismatches_before = undo_verify_mismatches();
    const Status ab = loser.abort();

    if (undo_verify_policy() == UndoVerify::kStrict) {
        CHECK_MSG(!ab.ok(), "覆盖已提交值的回滚必须被拒绝，不能静默放行");
        CHECK_MSG(ab.ok() || ab.error().find("after-image") != std::string::npos,
                  "错误信息应指明「当前值 ≠ 待回滚记录的 after-image」");
        CHECK_MSG(read_page(*f.pool, 1, 0, 4) == "CCCC",
                  "被拒绝的回滚不得改页：已提交的 CCCC 必须还在");
        // 拒绝发生在写 CLR 之前：日志一条都不能多。若先写 CLR 再校验，
        // 这条 CLR 会在下一次恢复的 redo 里被无条件重放，把这次拒绝的
        // 覆盖换个时间点补上。
        CHECK_MSG(f.wal->next_lsn() == lsn_before_abort,
                  "拒绝的回滚不得追加任何记录（尤其不能留 CLR）");
        CHECK_MSG(undo_verify_mismatches() == mismatches_before + 1,
                  "不符计数应 +1");
        CHECK_MSG(loser.state() == TxnRunState::kRunning,
                  "回滚失败后事务保持 running：由恢复期或重开引擎裁决");
    } else {
        // A/B 取证路径：off 精确复现旧行为。这里断言的是「损坏确实会发生」，
        // 而不是通过——把它写出来是为了让 A/B 的差异可验证，而不是口头的。
        CHECK_MSG(ab.ok(), "WAL_UNDO_VERIFY=off 时应按旧行为放行");
        CHECK_MSG(read_page(*f.pool, 1, 0, 4) == "AAAA",
                  "旧行为：loser 的 before-image 覆盖了已提交的 CCCC");
    }

    // loser 作用域在这里结束：析构会再试一次 abort（同样被拒），并把事务
    // 留在活跃事务表里——这正是 fail-stop 的保守方向，不是缺陷。
}

// T9: 活跃事务表的生命周期
//
// 检查点的 ATT 来自这张表，所以「事务结束了却还留在表里」是个会持续
// 造成麻烦的缺陷：
//   · 检查点会记下一个已经提交/abort 的事务 → 恢复去 Undo 它（已提交数据
//     被改回去）
//   · 保留水位被一个不存在的活跃事务拉住 → WAL 永远不能回收
//   · 一个永不消失的僵尸事务会让每次恢复都尝试回滚它，而它的日志可能
//     已经被 truncate 掉了

// ---- 注入式 pending 状态机测试（需 ENABLE_FAULT_INJECTOR=ON）-------------
//
// 用 FaultInjector 的「非致命 sync 失败」走真实 fsync 失败的错误路径
//（写线程存活），闭环验证 kCommitPending / kAbortPending 的幂等重试：
// 重试**只重 flush**，绝不能再追加一条终态记录——那会让 Analysis 把
// 「ABORT 之后的 CLR」判成链断裂，整份 WAL 拒绝恢复。

// 统计日志里某事务某类型记录的条数（只看已持久化到段文件的部分）。
int count_records(WalEngine& wal, uint64_t txn_id, RecordType type) {
    int n = 0;
    const auto recs = wal.scan(1, wal.next_lsn());
    if (!recs.ok()) return -1;
    for (const WalRecord& r : recs.value()) {
        if (r.header.txn_id == txn_id &&
            static_cast<RecordType>(r.header.type) == type) {
            ++n;
        }
    }
    return n;
}

// 推进 durable 水位：追加一条 NOP 并**有界重试**等它落盘。
//
// fsync 失败后 error_lsn_ 会锁住所有 flush 等待者，直到出现一个成功的
// 写入批次。注意 wait_durable 的语义是「先看 durable、再看 error」：
// 在途批次尚未完成时，flush 会立即用**陈旧错误**返回 Err 而不是等下去
// ——所以解除锁存本质上是一个重试循环，这正是文档化的重试语义。
Status flush_until_ok(WalEngine& wal, Lsn lsn, const char* what) {
    for (int i = 0; i < 2000; ++i) {
        if (wal.flush(lsn).ok()) return Status::Ok();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return Status::Err(std::string(what) + ": flush did not converge");
}

void advance_durable(WalEngine& wal) {
    const auto nop = wal.append(RecordType::NOP, 0, kNullLsn, {});
    CHECK(nop.ok());
    const Status st = flush_until_ok(wal, nop.value(), "advance_durable");
    CHECK_MSG(st.ok(), ("NOP 批次迟迟未落盘（错误锁存未按预期解除）: " +
                        (st.ok() ? std::string() : st.error())).c_str());
}

#ifdef FAULT_INJECTOR
// T-inject-1: commit 的 flush 失败 → kCommitPending → 重试只重 flush
void test_commit_pending_retry(const std::string& base) {
    Fixture f;
    f.init(base, "txn_commit_retry");

    auto tid = allocate_txn_id();
    CHECK(tid.ok());
    Transaction txn(*f.wal, *f.pool, tid.value());
    CHECK(txn.begin().ok());
    CHECK(txn.update(1, 0, "aaaa", 4, "bbbb").ok());
    // update 记录先落盘，保证后面注入的失败恰好砸在 COMMIT 批次上
    CHECK(f.wal->flush(txn.last_lsn()).ok());

    FaultInjector::fail_syncs();
    const Status st1 = txn.commit();
    CHECK_MSG(!st1.ok(), "注入的 fsync 失败应让 commit 返回错误");
    CHECK_MSG(txn.state() == TxnRunState::kCommitPending,
              "COMMIT 已追加但未持久化：事务应停在 kCommitPending");
    FaultInjector::disarm_syncs();

    CHECK_MSG(count_records(*f.wal, tid.value(), RecordType::COMMIT) == 1,
              "失败后日志里应恰有 1 条 COMMIT");

    // 重试 1：错误锁存期内的重试应报错（组提交语义），且**不追加**第二条
    const Status st2 = txn.commit();
    CHECK_MSG(!st2.ok(), "错误锁存未解除前的重试应继续报错");
    CHECK_MSG(txn.state() == TxnRunState::kCommitPending,
              "重试失败不得改变状态");
    CHECK_MSG(count_records(*f.wal, tid.value(), RecordType::COMMIT) == 1,
              "幂等闸门：重试绝不能追加第二条 COMMIT");

    // 解除锁存后重试 2：只重 flush，循环重试直到收敛（文档化语义）
    advance_durable(*f.wal);
    Status st3 = Status::Err("not attempted");
    for (int i = 0; i < 2000; ++i) {
        st3 = txn.commit();
        if (st3.ok()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK_MSG(st3.ok(), ("水位推进后的重试应最终成功: " +
                         (st3.ok() ? std::string() : st3.error())).c_str());
    CHECK_MSG(txn.state() == TxnRunState::kCommitted, "重试成功后应为 kCommitted");
    CHECK_MSG(count_records(*f.wal, tid.value(), RecordType::COMMIT) == 1,
              "重试成功后日志里仍应只有 1 条 COMMIT");

    // 已提交事务不得留在活跃事务表
    CHECK_MSG(f.wal->txn_registry().snapshot().count(tid.value()) == 0,
              "commit 成功后应从 ATT 注销");
}

// T-inject-2: abort 的 flush 失败 → kAbortPending → 重试只重 flush
void test_abort_pending_retry(const std::string& base) {
    Fixture f;
    f.init(base, "txn_abort_retry");

    auto tid = allocate_txn_id();
    CHECK(tid.ok());
    Transaction txn(*f.wal, *f.pool, tid.value());
    CHECK(txn.begin().ok());
    CHECK(txn.update(1, 0, "orig", 4, "mod1").ok());
    CHECK(f.wal->flush(txn.last_lsn()).ok());

    FaultInjector::fail_syncs();
    const Status st1 = txn.abort();
    CHECK_MSG(!st1.ok(), "注入的 fsync 失败应让 abort 返回错误");
    CHECK_MSG(txn.state() == TxnRunState::kAbortPending,
              "ABORT 已追加但未持久化：事务应停在 kAbortPending");
    FaultInjector::disarm_syncs();

    CHECK_MSG(count_records(*f.wal, tid.value(), RecordType::ABORT) == 1,
              "失败后日志里应恰有 1 条 ABORT");
    // 关键旧缺陷断言：失败后的重试若重走回滚，会在 ABORT 之后追加 CLR
    // + 第二条 ABORT——Analysis 会判链断裂并拒绝恢复整份 WAL。

    // 错误锁存期内的重试：无论单次返回 Ok 还是 Err（与写线程批次完成
    // 时机竞态），**绝不能追加第二条记录、不能重走回滚**——这才是要锁住
    // 的回归点。状态要么停在 kAbortPending，要么已被成功收尾。
    (void)txn.abort();
    CHECK_MSG(txn.state() == TxnRunState::kAbortPending ||
                  txn.state() == TxnRunState::kAborted,
              "重试不得把状态退回 running");
    CHECK_MSG(count_records(*f.wal, tid.value(), RecordType::ABORT) == 1,
              "幂等闸门：重试绝不能追加第二条 ABORT");
    CHECK_MSG(count_records(*f.wal, tid.value(), RecordType::CLR) == 1,
              "重试不得再写 CLR（ABORT 之后的 CLR = 链断裂）");

    advance_durable(*f.wal);
    // 前面的重试可能已经把事务收尾成功（与写线程批次完成时机竞态）；
    // 只有仍停在 kAbortPending 时才需要继续重试。
    Status st3 = (txn.state() == TxnRunState::kAborted)
                     ? Status::Ok()
                     : Status::Err("not attempted");
    for (int i = 0; i < 2000 && txn.state() != TxnRunState::kAborted; ++i) {
        st3 = txn.abort();
        if (st3.ok()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK_MSG(st3.ok() && txn.state() == TxnRunState::kAborted,
              ("水位推进后的重试应最终成功: " +
               (st3.ok() ? std::string() : st3.error())).c_str());
    CHECK_MSG(txn.state() == TxnRunState::kAborted, "重试成功后应为 kAborted");
    CHECK_MSG(count_records(*f.wal, tid.value(), RecordType::ABORT) == 1,
              "重试成功后日志里仍应只有 1 条 ABORT");
    CHECK_MSG(count_records(*f.wal, tid.value(), RecordType::CLR) == 1,
              "成功后也不应出现第二条 CLR");
    CHECK_MSG(read_page(*f.pool, 1, 0, 4) == "orig", "回滚应已恢复旧值");

    // 日志链完整（下一次恢复能解析 CLR + ABORT 的交错链）
    CHECK_MSG(verify_txn_chains(*f.wal, 1, f.wal->next_lsn()).ok(),
              "pending 重试后的日志链必须完整");
    CHECK_MSG(f.wal->txn_registry().snapshot().count(tid.value()) == 0,
              "abort 成功后应从 ATT 注销");
}

// T-inject-3: kCommitPending 的事务调 abort() 必须被拒绝
// （再写 CLR 会让 Analysis 看到「已注销事务的后续记录」）
void test_abort_rejected_while_commit_pending(const std::string& base) {
    Fixture f;
    f.init(base, "txn_abort_reject");

    auto tid = allocate_txn_id();
    Transaction txn(*f.wal, *f.pool, tid.value());
    CHECK(txn.begin().ok());
    CHECK(txn.update(1, 0, "aaaa", 4, "bbbb").ok());
    CHECK(f.wal->flush(txn.last_lsn()).ok());

    FaultInjector::fail_syncs();
    CHECK(!txn.commit().ok());
    CHECK(txn.state() == TxnRunState::kCommitPending);
    FaultInjector::disarm_syncs();

    const Status st = txn.abort();
    CHECK_MSG(!st.ok(), "kCommitPending 时 abort 必须被拒绝");
    CHECK_MSG(count_records(*f.wal, tid.value(), RecordType::CLR) == 0,
              "被拒绝的 abort 不得写任何 CLR");
    advance_durable(*f.wal);
    CHECK(txn.commit().ok());
}
#endif  // FAULT_INJECTOR

void test_registry_lifecycle(const std::string& base) {
    {
        Fixture f;
        f.init(base, "registry");
        TxnRegistry& reg = f.wal->txn_registry();

        const auto t1 = allocate_txn_id();
        CHECK(t1.ok());
        // begin 前不在表里
        CHECK_MSG(!reg.contains(t1.value()), "begin 之前不该在活跃事务表里");

        {
            Transaction a(*f.wal, *f.pool, t1.value());
            CHECK(a.begin().ok());
            CHECK_MSG(reg.contains(t1.value()), "begin 之后必须在表里");
            CHECK_MSG(reg.size() == 1, "此时应恰好 1 个活跃事务");

            CHECK(a.update(1, 0, "aaaa", 4, "bbbb").ok());
            // touch 必须把 last_lsn 推进到最后一条，否则检查点会让 Undo
            // 从更早的地方起步 —— 漏掉最后这条改动。
            const std::map<uint64_t, TxnState> snap = reg.snapshot();
            const auto it = snap.find(t1.value());
            CHECK(it != snap.end());
            if (it != snap.end()) {
                CHECK_MSG(it->second.last_lsn == a.last_lsn(),
                          "事务表的 last_lsn 必须跟住最后一次 append");
                CHECK_MSG(it->second.first_lsn <= it->second.last_lsn,
                          "first_lsn 必须不大于 last_lsn");
            }

            CHECK(a.commit().ok());
            CHECK_MSG(!reg.contains(t1.value()), "commit 之后必须从表里移除");
        }
        // 析构后再确认一次（析构是最后一道兜底）
        CHECK_MSG(!reg.contains(t1.value()), "析构之后不得留下僵尸记录");
        CHECK_MSG(reg.size() == 0,
                  "表应为空，实际 " + std::to_string(reg.size()));
        f.done();
    }

    // abort 路径：同样必须清干净
    {
        Fixture f;
        f.init(base, "registry_abort");
        TxnRegistry& reg = f.wal->txn_registry();
        const auto t = allocate_txn_id();
        CHECK(t.ok());
        {
            Transaction a(*f.wal, *f.pool, t.value());
            CHECK(a.begin().ok());
            CHECK(reg.contains(t.value()));
            CHECK(a.abort().ok());
            CHECK_MSG(!reg.contains(t.value()), "abort 之后必须从表里移除");
        }
        CHECK_MSG(reg.size() == 0, "abort 后表应为空");
        f.done();
    }

    // 未 begin 就析构：不得凭空造出条目
    {
        Fixture f;
        f.init(base, "registry_unbegun");
        TxnRegistry& reg = f.wal->txn_registry();
        const auto t = allocate_txn_id();
        CHECK(t.ok());
        {
            Transaction a(*f.wal, *f.pool, t.value());
        }   // 从未 begin
        CHECK_MSG(reg.size() == 0, "从未 begin 的事务不该进表");
        f.done();
    }

    // 引擎关闭后表必须清空：不该有事务活过一次 open/close 周期
    {
        const std::string dir = base + "/registry_reopen";
        std::error_code ec;
        clean_dir(dir);
        WalEngine* w = new WalEngine(WalOptions{dir});
        CHECK(w->open().ok());
const auto t = allocate_txn_id();
        CHECK(t.ok());
        BufferPool pool(std::unique_ptr<PageStore>(new MemStore()),
                        BufferPoolOptions{16});
        // 故意泄漏：模拟事务还活跃着引擎就被销毁
        auto* a = new Transaction(*w, pool, t.value());
        WAL_TEST_ALLOW_LEAK(a);
        CHECK(a->begin().ok());
        CHECK_MSG(w->txn_registry().size() == 1, "begin 后表里应有 1 条");
        CHECK_MSG(w->txn_registry().contains(t.value()), "事务应仍在表里");
        // 引擎析构会清空整张表 —— 不该有事务活过一次引擎的生命周期，
        // 残留会让下一次 open() 后的检查点记下上一个引擎的僵尸事务。
        delete w;
        (void)a;   // 故意泄漏，见上
    }

    // touch 的单调性：迟到的旧 LSN 不能把 Undo 起点往回拉
    {
        TxnRegistry reg;
        reg.add(1, Lsn{10});
        reg.touch(1, Lsn{20});
        reg.touch(1, Lsn{15});   // 迟到，应被忽略
        const std::map<uint64_t, TxnState> snap = reg.snapshot();
        CHECK_MSG(snap.at(1).last_lsn == Lsn{20},
                  "last_lsn 必须单调：迟到的更小值要被忽略");
        CHECK_MSG(snap.at(1).first_lsn == Lsn{10}, "first_lsn 不得被 touch 改写");
        reg.touch(99, Lsn{5});   // 未登记的事务，忽略且不得凭空造条目
        CHECK_MSG(reg.size() == 1, "touch 不得为未登记事务创建条目");
        reg.remove(1);
        reg.remove(1);           // 幂等
        CHECK_MSG(reg.size() == 0, "remove 应生效且幂等");
        reg.add(2, Lsn{1});
        reg.clear();
        CHECK_MSG(reg.size() == 0, "clear 应清空整张表");
    }
}

}  // namespace

int main(int argc, char** argv) {
    const std::string base = (argc > 1) ? argv[1] : std::string("txn_data");

    struct Case {
        const char* name;
        void (*fn)(const std::string&);
    };
    const Case cases[] = {
        {"basic_commit", test_basic_commit},
        {"commit_durability", test_commit_durability},
        {"abort_restores_and_logs", test_abort_restores_and_logs},
        {"reject_updates_after_finish", test_reject_updates_after_finish},
        {"reject_variable_length_update", test_reject_variable_length_update},
        {"update_bounds", test_update_bounds},
        {"destructor_aborts", test_destructor_aborts},
        {"clr_then_abort_leaves_att", test_clr_then_abort_leaves_att},
        {"interleaved_transactions", test_interleaved_transactions},
        {"crash_recovery_via_analysis", test_crash_recovery_via_analysis},
        {"real_uncommitted_undo", test_real_uncommitted_undo},
        {"abort_rejects_clobber_of_committed",
         test_abort_rejects_clobber_of_committed},
        {"registry_lifecycle", test_registry_lifecycle},
#ifdef FAULT_INJECTOR
        {"commit_pending_retry", test_commit_pending_retry},
        {"abort_pending_retry", test_abort_pending_retry},
        {"abort_rejected_while_commit_pending",
         test_abort_rejected_while_commit_pending},
#endif
    };

    for (const Case& c : cases) {
        const int before = failures;
        c.fn(base);
        std::printf("  %-34s %s\n", c.name,
                    failures == before ? "ok" : "FAILED");
    }

    if (failures != 0) {
        std::fprintf(stderr, "TXN TESTS FAILED: %d checks\n", failures);
        return 1;
    }
    std::printf("TXN TESTS OK\n");
    return 0;
}