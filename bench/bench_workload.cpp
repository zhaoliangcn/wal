// bench_workload.cpp —— 吞吐 / 延迟 / 并发三个在线场景
//
// 共同的工作负载模型（三处必须一致，否则数字不可比）：
//   · 事务内的更新是**等长 8 字节**替换（引擎当前唯一支持的更新形态）；
//   · 页号与页内槽位由固定种子的 xorshift64* 决定，可复现；
//   · 每个事务都 commit（提交自己会 fsync），所以 txn/s 的上限就是
//     「每次提交一次 fsync」的倒数——读数字时先看这个天花板。
//
// 页热度（page hotness）的定义：
//   hot  = 32 页，全部装得进 256 帧的页缓存 → 稳态零缺页；
//   cold = 4096 页，远超缓存容量 → 每次访问大概率缺页，且脏页逼近容量
//          上限时引擎会走 update() 内的 flush_dirty 重试路径。
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "bench/bench.h"
#include "bench/bench_common.h"
#include "bench/bench_fixture.h"
#include "wal/buffer_pool.h"
#include "wal/transaction.h"

namespace walbench {
namespace {

// 预热：让页缓存与写线程进入稳态后再开始计数。预热样本一律丢弃——
// 第一批事务包含页文件初次创建、段文件初次扩展等一次性开销。
//
// 只热 16 个而不是更多：每次提交都要 fsync，慢盘上 64 个预热事务就要
// 多花三四秒，而 16 个已经足够让写线程与页缓存稳定。
constexpr size_t kWarmupTxns = 16;

// 一个基准实例：WAL 引擎 + 页缓存 + 与服务端页内容一致的影子副本。
class Harness {
public:
    Harness() = default;
    ~Harness() { close(); }

    Harness(const Harness&) = delete;
    Harness& operator=(const Harness&) = delete;

    Status init(const std::string& dir, size_t universe, size_t pool_cap) {
        std::string err;
        if (!wipe_dir(dir, &err)) return Status::Err(err);
        wal_.reset(new wal::WalEngine(wal::WalOptions{dir}));
        const Status st = wal_->open();
        if (!st.ok()) return st;
        auto* store = new CountingStore(dir + "/pages.dat");
        store_ = store;
        pool_.reset(new wal::BufferPool(std::unique_ptr<wal::PageStore>(store),
                                        wal::BufferPoolOptions{pool_cap}));
        // 页号从 1 开始（kInvalidPageId == 0），影子多留一格省掉下标减法。
        shadow_.assign(universe + 1,
                       std::vector<std::byte>(wal::kPageSize, std::byte{0}));
        universe_ = universe;
        return Status::Ok();
    }

    // 返回提交段耗时（微秒）；失败时 *ok=false 并记录错误。
    double run_txn(size_t updates, bool* ok) {
        double us = 0.0;
        const Status st = run_one_txn(*wal_, *pool_, nullptr, shadow_,
                                           universe_, updates, &rng_,
                                           &next_value_, &us);
        if (!st.ok()) {
            *ok = false;
            error_ = st.error();
            return 0.0;
        }
        *ok = true;
        return us;
    }

    void close() {
        if (pool_ && wal_ && wal_->is_open()) {
            // 收尾刷脏页：不刷会让最后一次测量停在「脏页还在内存」的状态，
            // 目录里的页文件与 WAL 不对应，事后无法复算。
            const Result<wal::FlushResult> fr = pool_->flush_dirty(*wal_);
            (void)fr;
        }
        pool_.reset();
        wal_.reset();
    }

    wal::WalEngine& wal() { return *wal_; }
    wal::BufferPool& pool() { return *pool_; }
    const CountingStore* store() const { return store_; }
    const std::string& error() const { return error_; }

    uint64_t wal_bytes() const {
        uint64_t total = 0;
        for (const wal::SegmentInfo& s : wal_->segment_list()) {
            total += s.valid_bytes;
        }
        return total;
    }

private:
    std::unique_ptr<wal::WalEngine> wal_;
    std::unique_ptr<wal::BufferPool> pool_;
    CountingStore* store_{nullptr};
    std::vector<std::vector<std::byte>> shadow_;
    size_t universe_{1};
    Rng rng_{0x5DEECE66Dull};
    uint64_t next_value_{1};
    std::string error_;
};

struct Config {
    const char* hotness;
    size_t universe;
    size_t updates;    // 每个事务的更新条数
};

}  // namespace

void run_throughput(const CommonOptions& opt, size_t txns) {
    const Config cfgs[] = {
        {"hot", 32, 1},    {"hot", 32, 4},    {"hot", 32, 16},
        {"cold", 4096, 1}, {"cold", 4096, 4}, {"cold", 4096, 16},
    };

    std::printf("\n## throughput — 提交吞吐随事务大小与页热度变化\n");
    std::printf("（每事务以 commit 收尾，commit 内含 fsync；txn/s 的上限是"
                " fsync 频率）\n");

    std::vector<std::vector<std::string>> rows;

    // 一次性预热：实测第一组配置会额外承担「目录与页文件首次创建、杀毒软件
    // 首次扫描新目录」的开销（同一组参数复跑时快 2–3 倍）。用一个丢弃目录
    // 先跑几个事务，把这份一次性成本从第一组数字里摘出去。
    {
        Harness prime;
        const Status st = prime.init(opt.data_dir + "/_prime", 32,
                                     opt.pool_capacity);
        if (st.ok()) {
            bool ok = true;
            for (size_t i = 0; i < kWarmupTxns && ok; ++i) prime.run_txn(1, &ok);
            prime.close();
        }
        cleanup_dir(opt.data_dir + "/_prime", false);
    }

    // 每配置跑 opt.repeat 轮，取各指标的中位数，并把吞吐极差一并打出来。
    // 极差是这次测量的**分辨力**：极差 30% 时，任何小于 30% 的优化都无法
    // 从这组数字里被证明。
    for (const Config& cfg : cfgs) {
        std::vector<double> rates;
        std::vector<double> p50s;
        std::vector<double> p99s;
        std::vector<double> hits;
        size_t samples = 0;
        uint64_t wal_bytes = 0;

        for (size_t rep = 0; rep < opt.repeat; ++rep) {
            Harness h;
            const std::string dir = opt.data_dir + "/tp_" + cfg.hotness + "_" +
                                    fmt_u(cfg.updates) + "_r" + fmt_u(rep);
            Status st = h.init(dir, cfg.universe, opt.pool_capacity);
            if (!st.ok()) {
                std::fprintf(stderr, "bench: init failed: %s\n",
                             st.error().c_str());
                std::exit(1);
            }

            bool ok = true;
            for (size_t i = 0; i < kWarmupTxns && ok; ++i) {
                h.run_txn(cfg.updates, &ok);
            }
            if (!ok) {
                std::fprintf(stderr, "bench: warmup failed: %s\n",
                             h.error().c_str());
                std::exit(1);
            }

            Samples commit_us;
            commit_us.reserve(txns);
            const uint64_t reads_before = h.store()->reads();
            const Clock::time_point deadline = deadline_after(opt.budget_ms);
            const Clock::time_point t0 = Clock::now();
            for (size_t i = 0; i < txns && ok; ++i) {
                if (over_budget(deadline, commit_us.size())) break;
                const double us = h.run_txn(cfg.updates, &ok);
                if (ok) commit_us.add(us);
            }
            const Clock::time_point t1 = Clock::now();
            if (!ok) {
                std::fprintf(stderr, "bench: workload failed: %s\n",
                             h.error().c_str());
                std::exit(1);
            }

            const double sec = sec_between(t0, t1);
            const size_t done = commit_us.size();
            const uint64_t updates = static_cast<uint64_t>(done) * cfg.updates;
            const uint64_t loads = h.store()->reads() - reads_before;
            const double miss_pct =
                updates == 0 ? 0.0
                             : 100.0 * static_cast<double>(loads) /
                                   static_cast<double>(updates);
            wal_bytes = h.wal_bytes();
            h.close();
            cleanup_dir(dir, opt.keep_files);

            samples += done;
            rates.push_back(static_cast<double>(done) / sec);
            p50s.push_back(commit_us.pct(0.50));
            p99s.push_back(commit_us.pct(0.99));
            hits.push_back(100.0 - miss_pct);
        }

        const double rate = median(rates);
        rows.push_back({
            cfg.hotness,
            fmt_u(cfg.updates),
            fmt_u(samples),
            fmt_d(rate, 1),
            "+/-" + fmt_d(spread_pct(rates), 0) + "%",
            fmt_d(rate * static_cast<double>(cfg.updates), 0),
            fmt_size(wal_bytes),
            fmt_d(median(p50s), 0),
            fmt_d(median(p99s), 0),
            fmt_d(median(hits), 1) + "%",
        });
    }

    print_table({"hotness", "upd/txn", "samples", "txn/s", "spread", "upd/s",
                 "wal", "p50us", "p99us", "pg hit"},
                rows);
    std::printf("注：samples 是 %zu 轮合计的实际采样数（每轮上限 --budget"
                " %zu ms）；txn/s/p50/p99 取各轮中位数。\n",
                opt.repeat, opt.budget_ms);
    std::printf("    spread = 各轮 txn/s 极差 / 中位数——它就是这组测量的"
                "分辨力下限。\n");
    std::printf("    pg hit = 1 - 缺页次数/更新次数；cold 组的缺失来自"
                " 4096 页 > %zu 帧。\n", opt.pool_capacity);
}

void run_latency(const CommonOptions& opt, size_t txns) {
    std::printf("\n## latency — 单更新事务的 commit 延迟分布\n");
    std::printf("（commit 返回即「COMMIT 已持久化」，所以这段等待必然含"
                "一次 fsync）\n");

    std::vector<double> p50s;
    std::vector<double> p90s;
    std::vector<double> p99s;
    std::vector<double> maxs;
    std::vector<double> means;
    std::vector<double> rates;
    size_t total_samples = 0;

    for (size_t rep = 0; rep < opt.repeat; ++rep) {
        Harness h;
        const std::string dir = opt.data_dir + "/lat_r" + fmt_u(rep);
        const Status st = h.init(dir, 32, opt.pool_capacity);
        if (!st.ok()) {
            std::fprintf(stderr, "bench: init failed: %s\n", st.error().c_str());
            std::exit(1);
        }
        bool ok = true;
        for (size_t i = 0; i < kWarmupTxns && ok; ++i) h.run_txn(1, &ok);
        if (!ok) {
            std::fprintf(stderr, "bench: warmup failed: %s\n",
                         h.error().c_str());
            std::exit(1);
        }

        Samples s;
        s.reserve(txns);
        const Clock::time_point deadline = deadline_after(opt.budget_ms);
        const Clock::time_point t0 = Clock::now();
        for (size_t i = 0; i < txns && ok; ++i) {
            if (over_budget(deadline, s.size())) break;
            const double us = h.run_txn(1, &ok);
            if (ok) s.add(us);
        }
        const Clock::time_point t1 = Clock::now();
        if (!ok) {
            std::fprintf(stderr, "bench: workload failed: %s\n",
                         h.error().c_str());
            std::exit(1);
        }
        const double sec = sec_between(t0, t1);
        h.close();
        cleanup_dir(dir, opt.keep_files);

        total_samples += s.size();
        rates.push_back(static_cast<double>(s.size()) / sec);
        p50s.push_back(s.pct(0.50));
        p90s.push_back(s.pct(0.90));
        p99s.push_back(s.pct(0.99));
        maxs.push_back(s.max());
        means.push_back(s.mean());
    }

    std::vector<std::vector<std::string>> rows;
    rows.push_back({"p50", fmt_d(median(p50s), 0)});
    rows.push_back({"p90", fmt_d(median(p90s), 0)});
    rows.push_back({"p99", fmt_d(median(p99s), 0)});
    rows.push_back({"max", fmt_d(median(maxs), 0)});
    rows.push_back({"mean", fmt_d(median(means), 0)});
    print_table({"quantile", "commit us"}, rows);
    std::printf("samples: %zu over %zu round(s); rate: %.1f txn/s (spread %s%%)\n",
                total_samples, opt.repeat, median(rates),
                fmt_d(spread_pct(rates), 0).c_str());
}

namespace {

struct WriterArg {
    wal::WalEngine* wal{nullptr};
    wal::BufferPool* pool{nullptr};
    wal::LockManager* locks{nullptr};
    // 每个写者独占一段页号区间：区间不相交 → 不产生锁冲突，
    // 测到的是组提交摊销而不是锁竞争。
    wal::PageId first_page{1};
    size_t pages{1};
    size_t txns{0};
    Clock::time_point deadline{Clock::time_point::max()};
    uint64_t seed{1};
    std::atomic<bool>* failed{nullptr};
    std::string* error{nullptr};
    std::vector<std::vector<std::byte>> shadow;
    Samples commit_us;
    size_t done{0};
};

void writer_main(WriterArg* a) {
    Rng rng(a->seed);
    uint64_t value = a->seed;
    for (size_t i = 0; i < a->txns; ++i) {
        if (a->failed->load(std::memory_order_acquire)) return;
        if (over_budget(a->deadline, a->done)) return;
        // 影子副本按「本写者的页区间」容量分配，页号从 first_page 起，
        // 因此每个写者都要做一次下标偏移。
        double us = 0.0;
        const Status st =
            run_one_txn_offset(*a->wal, *a->pool, a->locks, &a->shadow,
                               a->first_page, a->pages, 1, &rng, &value, &us);
        if (!st.ok()) {
            *a->error = st.error();
            a->failed->store(true, std::memory_order_release);
            return;
        }
        a->commit_us.add(us);
        ++a->done;
    }
}

}  // namespace

void run_concurrency(const CommonOptions& opt, size_t txns) {
    std::printf("\n## concurrency — 多写者组提交（写者页区间互不相交）\n");
    std::printf("（若组提交生效，txn/s 应随写者数上升而不是持平）\n");

    const size_t writers_list[] = {1, 2, 4};
    std::vector<std::vector<std::string>> rows;

    for (size_t writers : writers_list) {
        Harness h;
        const std::string dir = opt.data_dir + "/cc_" + fmt_u(writers);
        const size_t pages_per_writer = 64;
        const Status st = h.init(dir, pages_per_writer * writers + 1,
                                      opt.pool_capacity);
        if (!st.ok()) {
            std::fprintf(stderr, "bench: init failed: %s\n", st.error().c_str());
            std::exit(1);
        }

        wal::LockManager locks;
        std::atomic<bool> failed{false};
        std::string error;
        const size_t per_writer = txns / writers;

        std::vector<WriterArg> args(writers);
        std::vector<std::thread> threads;
        threads.reserve(writers);
        const Clock::time_point deadline = deadline_after(opt.budget_ms);
        for (size_t i = 0; i < writers; ++i) {
            args[i].wal = &h.wal();
            args[i].pool = &h.pool();
            args[i].locks = &locks;
            args[i].first_page =
                static_cast<wal::PageId>(1 + i * pages_per_writer);
            args[i].pages = pages_per_writer;
            args[i].txns = per_writer;
            args[i].deadline = deadline;
            args[i].seed = opt.seed + i * 7919u;
            args[i].failed = &failed;
            args[i].error = &error;
            args[i].shadow.assign(pages_per_writer + 1,
                                  std::vector<std::byte>(wal::kPageSize,
                                                         std::byte{0}));
            args[i].commit_us.reserve(per_writer);
        }
        const Clock::time_point t0 = Clock::now();
        for (size_t i = 0; i < writers; ++i)
            threads.emplace_back(writer_main, &args[i]);
        for (std::thread& t : threads) t.join();
        const Clock::time_point t1 = Clock::now();

        if (failed.load()) {
            std::fprintf(stderr, "bench: concurrent workload failed: %s\n",
                         error.c_str());
            std::exit(1);
        }
        const double sec = sec_between(t0, t1);
        size_t total = 0;
        for (const WriterArg& a : args) total += a.done;
        h.close();
        cleanup_dir(dir, opt.keep_files);

        // 每个写者的 p50 取平均：各写者样本量相同，取 p50 的均值比合并
        // 全部样本更不容易被单个写者的长尾带偏。p99 取各写者最大值。
        double p50_sum = 0.0;
        double p99_max = 0.0;
        for (const WriterArg& a : args) {
            p50_sum += a.commit_us.pct(0.50);
            if (a.commit_us.pct(0.99) > p99_max) p99_max = a.commit_us.pct(0.99);
        }
        rows.push_back({fmt_u(writers), fmt_u(total), fmt_d(sec, 2),
                        fmt_d(static_cast<double>(total) / sec, 1),
                        fmt_d(p50_sum / static_cast<double>(writers), 0),
                        fmt_d(p99_max, 0)});
    }

    print_table({"writers", "txns", "elapsed", "txn/s", "p50us(avg)", "p99us(max)"},
                rows);
}

void run_all(const CommonOptions& opt, size_t txns) {
    run_throughput(opt, txns);
    run_latency(opt, txns);
    run_concurrency(opt, txns);
    run_recovery(opt, txns);
    std::printf("\n（全部场景完成。数字只对本机成立——引用基线时请连同"
                "上面的环境信息一起记）\n");
}

}  // namespace walbench
