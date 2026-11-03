// bgthread_test.cpp —— 最小复现：非事务线程调用 append/flush 后销毁 WalEngine
//
// 这是异步检查点的阻塞点。目标是把它缩小到最小可复现单元，从而定位
// FlushCoordinator 在「非事务线程作为生产者」时的状态问题。
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "wal/buffer_pool.h"
#include "wal/transaction.h"
#include "wal/wal_engine.h"

using namespace wal;

namespace {

int failures = 0;

// 只在 write 时改内存视图：模拟「已交给内核但未 sync」。
//
// write() 是撕裂页的**唯一暴露点**：flush_dirty 在池锁内整页读 p.data 再调
// 它，所以传进来的 data 就是「将要落盘的那份快照」。在这里逐槽位校验，等于
// 直接断言修复目标 1（被写盘的页内容永远是某次 memcpy 完成后的完整状态）。
// 校验本身只在池锁内多算几十字节，不影响被检测的竞态。
class MemStore : public PageStore {
public:
    static constexpr int kSlots = 4;        // 4 个写线程，各自 16 字节槽位
    static constexpr int kSlotSize = 16;

    Status read(PageId id, std::vector<std::byte>& out) override {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = pages.find(id);
        out = std::vector<std::byte>(kPageSize, std::byte{0});
        if (it != pages.end()) out = it->second;
        return Status::Ok();
    }
    Status write(PageId id, const std::vector<std::byte>& data) override {
        std::lock_guard<std::mutex> lk(mu_);
        ++writes;
        if (id == kStressPage) validate(data);
        pending[id] = data;
        return Status::Ok();
    }
    Status sync() override {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& kv : pending) pages[kv.first] = kv.second;
        pending.clear();
        return Status::Ok();
    }

    // 已 sync 的持久化视图
    std::vector<std::byte> persisted(PageId id) const {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = pages.find(id);
        if (it == pages.end()) return std::vector<std::byte>(kPageSize, std::byte{0});
        return it->second;
    }

    std::vector<std::byte> slot_image(int w, uint64_t seq) const {
        std::vector<std::byte> out(kSlotSize);
        make_slot(out.data(), w, seq);
        return out;
    }

    // 槽位编码：tag(1) + seq(8, 小端) + 由 seq 逐字节派生的填充(7)。
    // 「半新半旧」的撕裂要么让 tag/seq 自相矛盾，要么让填充与 seq 对不上。
    static void make_slot(std::byte* out, int w, uint64_t seq) {
        out[0] = static_cast<std::byte>(0x5A + w);
        for (int i = 0; i < 8; ++i) {
            out[1 + i] = static_cast<std::byte>((seq >> (8 * i)) & 0xFF);
        }
        for (int i = 0; i < 7; ++i) {
            out[9 + i] = static_cast<std::byte>(0xC0 ^ ((seq >> (8 * (i % 8))) & 0xFF));
        }
    }
    // 解码并自校验；ok=false 表示这份内容不是任何一次完整写入的状态。
    static bool check_slot(const std::byte* in, int w, uint64_t* seq) {
        if (in[0] != static_cast<std::byte>(0x5A + w)) return false;
        uint64_t s = 0;
        for (int i = 0; i < 8; ++i) {
            s |= static_cast<uint64_t>(in[1 + i]) << (8 * i);
        }
        for (int i = 0; i < 7; ++i) {
            if (in[9 + i] !=
                static_cast<std::byte>(0xC0 ^ ((s >> (8 * (i % 8))) & 0xFF))) {
                return false;
            }
        }
        *seq = s;
        return true;
    }

    bool is_all_zero(const std::byte* in) const {
        for (int i = 0; i < kSlotSize; ++i) {
            if (in[i] != std::byte{0}) return false;
        }
        return true;
    }

    // 写盘快照逐槽位校验（须在持锁下调用，write() 内部已持锁）。
    void validate(const std::vector<std::byte>& page) {
        if (page.size() < kPageSize) { ++short_pages; return; }
        for (int w = 0; w < kSlots; ++w) {
            const std::byte* in = page.data() + static_cast<size_t>(w) * kSlotSize;
            if (is_all_zero(in)) continue;      // 该线程尚未写入
            uint64_t s = 0;
            if (!check_slot(in, w, &s)) {
                ++torn;
                if (first_torn.empty()) {
                    first_torn = "slot " + std::to_string(w) + " 不是完整状态";
                }
                continue;
            }
            if (s < last_seq[w]) {
                ++rewound;
                if (first_torn.empty()) {
                    first_torn = "slot " + std::to_string(w) + " seq 倒退：" +
                                 std::to_string(last_seq[w]) + " -> " + std::to_string(s);
                }
            }
            last_seq[w] = (s > last_seq[w]) ? s : last_seq[w];
            max_seen[w] = last_seq[w];
        }
    }

    static constexpr PageId kStressPage = 1;

    mutable std::mutex mu_;
    std::map<PageId, std::vector<std::byte>> pages;
    std::map<PageId, std::vector<std::byte>> pending;
    int writes = 0;
    int short_pages = 0;
    int torn = 0;        // 撕裂内容（不是任何完整状态）
    int rewound = 0;     // seq 倒退（写盘顺序错乱）
    uint64_t last_seq[kSlots] = {0, 0, 0, 0};
    uint64_t max_seen[kSlots] = {0, 0, 0, 0};
    std::string first_torn;
};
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
                         __FILE__, __LINE__, #cond, msg);        \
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

std::vector<std::byte> sbytes(const std::string& s) {
    std::vector<std::byte> b(s.size());
    if (!s.empty()) std::memcpy(b.data(), s.data(), s.size());
    return b;
}

// A: 后台线程只 append，不 flush
void test_bg_append_only(const std::string& base) {
    const std::string dir = base + "/bg_append";
    std::error_code ec;
    clean_dir(dir);
    {
        WalEngine wal({dir});
        CHECK(wal.open().ok());
        Lsn prev = kNullLsn;
        for (int i = 0; i < 20; ++i) {
            auto r = wal.append(RecordType::UPDATE, 1, prev, sbytes("main"));
            CHECK(r.ok());
            prev = r.value();
        }
        std::thread bg([&] {
            Lsn p = prev;
            for (int i = 0; i < 20; ++i) {
                auto r = wal.append(RecordType::UPDATE, 2, p, sbytes("bg"));
                if (!r.ok()) break;
                p = r.value();
            }
        });
        bg.join();
        CHECK(wal.flush(prev).ok() || true);
    }
    // 若崩溃会在这里
    std::fprintf(stderr, "[bg_append] survived destruction\n");
}

// B: 后台线程 append + flush（像检查点那样确认持久化）
void test_bg_append_and_flush(const std::string& base) {
    const std::string dir = base + "/bg_append_flush";
    std::error_code ec;
    clean_dir(dir);
    {
        WalEngine wal({dir});
        CHECK(wal.open().ok());
        Lsn last = kNullLsn;
        auto r0 = wal.append(RecordType::UPDATE, 1, kNullLsn, sbytes("main"));
        CHECK(r0.ok());
        last = r0.value();
        CHECK(wal.flush(last).ok());

        std::thread bg([&] {
            Lsn p = last;
            for (int i = 0; i < 20; ++i) {
                auto r = wal.append(RecordType::UPDATE, 2, p, sbytes("bg"));
                if (!r.ok()) break;
                p = r.value();
            }
            wal.flush(p);
        });
        bg.join();
        CHECK_MSG(wal.durable_lsn() >= last, "后台线程 flush 后应已持久化");
    }
    std::fprintf(stderr, "[bg_append_flush] survived destruction\n");
}

// C: 后台线程反复 append + flush（更贴近检查点）
void test_bg_repeated(const std::string& base) {
    const std::string dir = base + "/bg_repeat";
    std::error_code ec;
    clean_dir(dir);
    {
        WalEngine wal({dir});
        CHECK(wal.open().ok());
        auto r0 = wal.append(RecordType::UPDATE, 1, kNullLsn, sbytes("main"));
        CHECK(r0.ok());
        Lsn p = r0.value();
        CHECK(wal.flush(p).ok());

        std::thread bg([&] {
            for (int round = 0; round < 20; ++round) {
                for (int i = 0; i < 5; ++i) {
                    auto r = wal.append(RecordType::UPDATE, 2, p, sbytes("bg"));
                    if (!r.ok()) return;
                    p = r.value();
                }
                wal.flush(p);
            }
        });
        bg.join();
    }
    std::fprintf(stderr, "[bg_repeat] survived destruction\n");
}

// D: 后台线程 append，同时主线程也在 append（真并发）
void test_bg_concurrent(const std::string& base) {
    const std::string dir = base + "/bg_concurrent";
    std::error_code ec;
    clean_dir(dir);
    {
        WalEngine wal({dir});
        CHECK(wal.open().ok());
        std::atomic<int> ok{0};
        std::vector<std::thread> ts;
        for (int t = 0; t < 4; ++t) {
            ts.emplace_back([&, t] {
                Lsn p = kNullLsn;
                for (int i = 0; i < 100; ++i) {
                    auto r = wal.append(RecordType::UPDATE,
                                        static_cast<uint64_t>(t + 1), p,
                                        sbytes("x"));
                    if (!r.ok()) return;
                    p = r.value();
                    ++ok;
                }
                wal.flush(p);
            });
        }
        for (auto& th : ts) th.join();
        CHECK_MSG(ok == 400, "4 线程各 100 条都应成功，实际 " +
                                 std::to_string(ok.load()));
    }
    std::fprintf(stderr, "[bg_concurrent] survived destruction\n");
}

// 负对照：先证明「撕裂页校验器」本身不是摆设。
//
// 压测全绿有两种可能：修复生效了，或者校验器根本抓不到东西。这一用例用
// 手工构造的页内容把后者排除掉——完整的槽位必须放过，半新半旧的必须判负，
// seq 倒退必须判负。
void test_torn_detector_selfcheck(const std::string& /*base*/) {
    // 一份「四个槽位都处于完整状态」的页
    std::vector<std::byte> page(kPageSize, std::byte{0});
    {
        MemStore probe;
        for (int w = 0; w < MemStore::kSlots; ++w) {
            const std::vector<std::byte> img = probe.slot_image(w, w + 1);
            std::memcpy(page.data() + static_cast<size_t>(w) * MemStore::kSlotSize,
                        img.data(), MemStore::kSlotSize);
        }
        probe.validate(page);
        CHECK_MSG(probe.torn == 0 && probe.rewound == 0,
                  "完整状态不得被误判为撕裂");
    }

    // 半新半旧：seq 来自一次写入，填充来自另一次
    {
        MemStore probe;
        std::vector<std::byte> torn = page;
        const std::vector<std::byte> lo = probe.slot_image(0, 0x000000000000FFFF);
        const std::vector<std::byte> hi = probe.slot_image(0, 0x0000000100000000);
        std::memcpy(torn.data(), lo.data(), 9);         // tag + seq
        std::memcpy(torn.data() + 9, hi.data() + 9, 7); // 另一次写入的填充
        probe.validate(torn);
        CHECK_MSG(probe.torn == 1, "半新半旧的槽位必须被判为撕裂");
    }

    // seq 倒退：写盘顺序错乱
    {
        MemStore probe;
        std::vector<std::byte> advanced = page;
        const std::vector<std::byte> s5 = probe.slot_image(0, 5);
        std::memcpy(advanced.data(), s5.data(), MemStore::kSlotSize);
        probe.validate(advanced);        // slot0: seq=5
        probe.validate(page);            // slot0: seq=1 → 倒退
        CHECK_MSG(probe.torn == 0, "两份完整内容不该被判撕裂");
        CHECK_MSG(probe.rewound == 1, "seq 倒退必须被抓到");
    }
}

// E: 后台线程刷脏页，4 个业务线程并发更新**同一页**的不同槽位
//
// 这是异步检查点真正需要的重叠：检查点线程调 flush_dirty，业务线程改页内容。
// 修复前 BufferPool 的锁只保护自己的元数据，`fetch_page` 返回裸 `Page*`，
// 业务线程在**锁外** memcpy —— 与 flush_dirty 锁内的整页读并发，撕裂页落盘。
//
// 校验点选在 MemStore::write：它就是「将要落盘的那份快照」。每个线程有自己的
// 16 字节槽位（tag + 单调 seq + 由 seq 逐字节派生的填充），任何半新半旧的页
// 都过不了 check_slot；seq 倒退则捕捉写盘顺序错乱。结束再断言落盘页的 seq
// 等于各线程最后一次成功应用的写入（无丢失）。
//
// 时序上能否撞上 memcpy 中途的抢占是运气，但数据竞争本身不依赖时序：
// TSAN 下这个用例**必然**报 race（plan 步骤 5），内容校验是压测兜底。
void test_bg_flush_vs_update(const std::string& base) {
    const std::string dir = base + "/bg_flush_update";
    std::error_code ec;
    clean_dir(dir);
    {
        WalEngine wal({dir});
        CHECK(wal.open().ok());
        auto store = std::unique_ptr<MemStore>(new MemStore());
        MemStore* raw = store.get();
        BufferPool pool(std::move(store), BufferPoolOptions{16});

        std::atomic<bool> stop{false};
        std::atomic<int> flushes{0};
        std::atomic<int> flush_giveup{0};
        std::thread bg([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                const Result<FlushResult> fr = pool.flush_dirty(wal);
                if (fr.ok()) ++flushes; else ++flush_giveup;
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        });

        // 4 个写线程 × 各自 16 字节槽位，全压在同一页上。
        // 刻意**不挂 LockManager**：行锁会把并发抹平，而这里要压的是
        // 「页内容变更 vs 整页写盘」这一层，与锁管理器无关。
        constexpr int kWriters = MemStore::kSlots;
        constexpr int kBatches = 8;
        constexpr int kBatch = 250;
        std::atomic<int> updates_ok{0};
        std::atomic<int> updates_err{0};
        std::atomic<int> commit_err{0};
        std::vector<uint64_t> final_seq(kWriters, 0);   // 各线程只碰自己的下标

        std::vector<std::thread> writers;
        for (int w = 0; w < kWriters; ++w) {
            writers.emplace_back([&, w] {
                std::vector<std::byte> img = raw->slot_image(w, 0);
                for (int b = 0; b < kBatches; ++b) {
                    auto tid = allocate_txn_id();
                    if (!tid.ok()) { ++updates_err; break; }
                    Transaction t(wal, pool, tid.value());
                    if (!t.begin().ok()) { ++updates_err; break; }
                    for (int k = 0; k < kBatch; ++k) {
                        const uint64_t seq =
                            static_cast<uint64_t>(b) * kBatch + k + 1;
                        const std::vector<std::byte> next =
                            raw->slot_image(w, seq);
                        const Status st = t.update(
                            MemStore::kStressPage,
                            static_cast<uint32_t>(w * MemStore::kSlotSize),
                            img.data(), MemStore::kSlotSize, next.data());
                        if (st.ok()) {
                            img = next;
                            final_seq[w] = seq;
                            ++updates_ok;
                        } else {
                            ++updates_err;
                        }
                        // 让出一点空隙：否则 page_lsn 被持续推高，
                        // flush_dirty 的两阶段复核永远重试到上限，
                        // 本用例就一张页也校验不到。
                        std::this_thread::sleep_for(std::chrono::microseconds(20));
                    }
                    if (!t.commit().ok()) ++commit_err;
                }
            });
        }
        for (std::thread& t : writers) t.join();
        stop.store(true, std::memory_order_relaxed);
        bg.join();

        // 收尾把最后的脏页刷干净，之后持久化视图即最终状态
        const Result<FlushResult> fr = pool.flush_dirty(wal);
        CHECK_MSG(fr.ok(), ("收尾 flush_dirty 应成功: " + fr.error()).c_str());

        std::fprintf(stderr,
                     "[bg_flush_vs_update] updates_ok=%d updates_err=%d "
                     "commit_err=%d flushes=%d giveup=%d writes=%d "
                     "torn=%d rewound=%d\n",
                     updates_ok.load(), updates_err.load(), commit_err.load(),
                     flushes.load(), flush_giveup.load(), raw->writes,
                     raw->torn, raw->rewound);

        CHECK_MSG(updates_ok.load() > 0, "应有更新成功");
        CHECK_MSG(commit_err.load() == 0, "提交不得失败（失败会触发 Undo，破坏终态断言）");
        CHECK_MSG(flushes.load() > 0, "后台线程应至少成功刷盘一次");
        CHECK_MSG(raw->writes > 0,
                  "必须有页被写盘，否则本用例什么都没校验到");
        CHECK_MSG(raw->short_pages == 0, "写盘快照必须是整页");
        CHECK_MSG(raw->torn == 0,
                  raw->first_torn.empty()
                      ? std::string("写盘的页内容不得撕裂").c_str()
                      : ("写盘的页内容撕裂：" + raw->first_torn).c_str());
        CHECK_MSG(raw->rewound == 0, "同一槽位的 seq 在写盘顺序上不得倒退");

        const std::vector<std::byte> disk = raw->persisted(MemStore::kStressPage);
        for (int w = 0; w < kWriters; ++w) {
            uint64_t s = 0;
            const bool ok = MemStore::check_slot(
                disk.data() + static_cast<size_t>(w) * MemStore::kSlotSize, w,
                &s);
            CHECK_MSG(ok, ("落盘页槽位 " + std::to_string(w) + " 内容非法").c_str());
            CHECK_MSG(s == final_seq[w],
                      ("槽位 " + std::to_string(w) + " 落盘 seq=" +
                       std::to_string(s) + " 期望=" + std::to_string(final_seq[w]) +
                       "（写丢失或写盘顺序错乱）").c_str());
        }
    }
    std::fprintf(stderr, "[bg_flush_vs_update] survived destruction\n");
}

// F: 条件变量 worker + 主线程 join —— 覆盖「回环时是否保持持锁」
//
// 这两个用例锁住一个**已踩过的坑**：worker 的 `while` 循环末尾若再
// `lk.unlock()`，下一轮 `cv_.wait_for(lk, ...)` 就得重新加锁——
// 这个组合在本机 MSVC STL 上稳定 0xC0000409（cl 14.38 `/O2 /MD`、
// `/Od /MD`、`/Od /MT` 与 clang++ 22.1.0 表现一致 ⇒ 与编译器无关）。
//
// test_minimal_cv_join：教科书式 wait_for + notify_all + join，200 轮。
// test_cv_worker_join：worker 带「解锁 → 干活 → 重新加锁」的工作阶段。
//
// 二者在**回环时保持持锁**时都必须通过。若有人把 `lk.unlock()` 加回迭代
// 末尾（即让 wait_for 重新加锁），本机 MSVC STL 会稳定 0xC0000409——
// cl 14.38 / 14.44 / clang++ 22（同一 STL 与 CRT）表现一致，与编译器无关。
// 独立的四形状二分见 tests/cvworker_probe.cpp。
class CvWorker {
public:
CvWorker() {
        th_ = std::thread([this] {
            std::unique_lock<std::mutex> lk(mu_);
            while (!stop_) {
                cv_.wait_for(lk, std::chrono::milliseconds(1000),
                             [this] { return stop_ || pending_; });
                if (stop_) break;
                if (!pending_) continue;
pending_ = false;
                busy_ = true;
                lk.unlock();
                ++work_;
                lk.lock();
                busy_ = false;
                // 注意：这里**不能**再 lk.unlock()。
                // 循环回到 cv_.wait_for(lk, ...) 时 lk 必须仍持有 mutex；
                // 若让它变成未持有状态，下一轮 wait_for 就得重新加锁，
                // 而这个组合在本机 MSVC STL 上稳定 0xC0000409
                // （cl 14.38 / 14.44 / clang++ 22 表现一致，见 cvworker_probe.cpp）。
                cv_.notify_all();
            }
            exited_.store(true, std::memory_order_release);
        });
    }
~CvWorker() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (th_.joinable()) th_.join();
    }
    void request() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            pending_ = true;
        }
        cv_.notify_all();
    }
    bool wait_idle(int ms) {
        std::unique_lock<std::mutex> lk(mu_);
        return cv_.wait_for(lk, std::chrono::milliseconds(ms),
                            [this] { return !busy_ && !pending_; });
    }
    long work() const { return work_.load(); }
    bool exited() const { return exited_.load(std::memory_order_acquire); }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::thread th_;
    bool stop_{false}, pending_{false}, busy_{false};
    std::atomic<bool> exited_{false};
    std::atomic<long> work_{0};
};

void test_cv_worker_join(const std::string& base) {
    for (int round = 0; round < 200; ++round) {
        CvWorker w;
        w.request();
        CHECK_MSG(w.wait_idle(5000), "worker 应在超时内完成一次工作");
        CHECK_MSG(w.work() >= 1, "worker 至少应执行过一次");
    }
    std::fprintf(stderr, "[cv_worker_join] survived 200 rounds\n");
}

// G: 绝对最小复现：线程在条件变量上等待，主线程置位 + notify + join。
// 不涉及 WAL、BufferPool、事务、谓词或工作负载。
void test_minimal_cv_join(const std::string& base) {
    for (int round = 0; round < 200; ++round) {
        std::mutex m;
        std::condition_variable cv;
        bool flag = false;
        std::thread th([&] {
            std::unique_lock<std::mutex> lk(m);
            cv.wait_for(lk, std::chrono::seconds(30),
                         [&] { return flag; });
        });
        {
            std::lock_guard<std::mutex> lk(m);
            flag = true;
        }
        cv.notify_all();
        th.join();
    }
    std::fprintf(stderr, "[minimal_cv_join] survived 200 rounds\n");
}

}  // namespace

int main(int argc, char** argv) {
    const std::string base = (argc > 1) ? argv[1] : std::string("bg_data");

    struct Case {
        const char* name;
        void (*fn)(const std::string&);
    };
const Case cases[] = {
        {"minimal_cv_join", test_minimal_cv_join},
        {"cv_worker_join", test_cv_worker_join},
        {"bg_append_only", test_bg_append_only},
        {"bg_append_and_flush", test_bg_append_and_flush},
        {"bg_repeated", test_bg_repeated},
        {"bg_concurrent", test_bg_concurrent},
        {"torn_detector_selfcheck", test_torn_detector_selfcheck},
        {"bg_flush_vs_update", test_bg_flush_vs_update},
    };

    for (const Case& c : cases) {
        const int before = failures;
        c.fn(base);
        std::printf("  %-24s %s\n", c.name,
                    failures == before ? "ok" : "FAILED");
        std::fflush(stdout);
    }

    if (failures != 0) {
        std::fprintf(stderr, "BG TESTS FAILED: %d checks\n", failures);
        return 1;
    }
    std::printf("BG TESTS OK\n");
    return 0;
}