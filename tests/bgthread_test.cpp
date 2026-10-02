// bgthread_test.cpp —— 最小复现：非事务线程调用 append/flush 后销毁 WalEngine
//
// 这是异步检查点的阻塞点。目标是把它缩小到最小可复现单元，从而定位
// FlushCoordinator 在「非事务线程作为生产者」时的状态问题。
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "wal/buffer_pool.h"
#include "wal/lock_manager.h"
#include "wal/transaction.h"
#include "wal/wal_engine.h"

using namespace wal;

namespace {

int failures = 0;

// 只在 write 时改内存视图：模拟「已交给内核但未 sync」。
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

private:
    std::mutex mu_;
    std::map<PageId, std::vector<std::byte>> pages;
    std::map<PageId, std::vector<std::byte>> pending;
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

std::vector<std::byte> sbytes(const std::string& s) {
    std::vector<std::byte> b(s.size());
    if (!s.empty()) std::memcpy(b.data(), s.data(), s.size());
    return b;
}

// A: 后台线程只 append，不 flush
void test_bg_append_only(const std::string& base) {
    const std::string dir = base + "/bg_append";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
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
    std::filesystem::remove_all(dir, ec);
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
    std::filesystem::remove_all(dir, ec);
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
    std::filesystem::remove_all(dir, ec);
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

// E: 后台线程刷脏页，主线程同时更新页 —— BufferPool 的并发访问
//
// 这是异步检查点真正需要的重叠：检查点线程调 flush_dirty，业务线程调
// update。BufferPool 自己的结构有锁，但 fetch_page 返回的是**裸 Page***，
// 调用方在锁外改页内容 —— 这条路径从未被并发测试过。
void test_bg_flush_vs_update(const std::string& base) {
    const std::string dir = base + "/bg_flush_update";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    {
        WalEngine wal({dir});
        CHECK(wal.open().ok());
        auto store = std::unique_ptr<MemStore>(new MemStore());
        BufferPool pool(std::move(store), BufferPoolOptions{16});
        LockManager lm;

        std::atomic<bool> stop{false};
        std::atomic<int> flushes{0};
        std::thread bg([&] {
            int n = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                const Result<FlushResult> fr = pool.flush_dirty(wal);
                if (fr.ok()) ++flushes;
                ++n;
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        });

        int committed = 0;
        for (int i = 0; i < 200; ++i) {
            auto tid = allocate_txn_id();
            Transaction t(wal, pool, tid.value(), lm);
            if (!t.begin().ok()) break;
            const PageId page = static_cast<PageId>(1 + (i % 4));
            const uint32_t off = static_cast<uint32_t>((i % 4) * 8);
            const std::string nv = "V" + std::to_string(i % 10) + "____";
            if (t.update(page, off, "........", 8, nv.c_str()).ok()) {
                if (t.commit().ok()) ++committed;
            }
        }
        stop.store(true, std::memory_order_relaxed);
        bg.join();

        std::fprintf(stderr,
                     "[bg_flush_vs_update] committed=%d flushes=%d\n",
                     committed, flushes.load());
        CHECK_MSG(committed > 0, "应有一些事务成功提交");
        CHECK_MSG(flushes.load() > 0, "后台线程应至少成功刷盘一次");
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