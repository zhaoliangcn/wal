// bench_append.cpp —— append 热路径的锁开销（roadmap 2.2 的评估）
//
// 问题：每条记录写入都要过 maintenance_gate_ 的共享锁（S3「假持久化」修复
// 的代价）。无争用时一次共享获取只是一次原子 RMW，理论上很便宜——但它在
// **每一次**记录写入的路径上。roadmap 的立项判据是「该锁构成可测瓶颈
// (>5% CPU)」，所以这里必须给出可复现的差值，而不是「shared_mutex 应该
// 很快」这类直觉。
//
// 两段实验，回答两个不同的问题：
//
//   E1 纯 append（不建事务、不 fsync）：锁在**写入路径**上占多少。这是锁
//      的绝对成本，也是「优化掉它最多能省多少」的上界。
//   E2 完整事务（BEGIN + UPDATE + COMMIT，含 fsync）：锁在**真实负载的
//      CPU 时间**里占多少。这才是 roadmap 判据的口径——E1 的百分比看着
//      大，是因为分母只有写入路径本身；真实事务里还有页访问、CRC、fsync。
//
// 为什么 E2 看 CPU 时间而不是 txn/s：fsync 期间进程在等 IO、不烧 CPU，
// 墙钟口径会把锁的相对占比稀释到千分位以下，而判据问的是「CPU」。
//
// 抗噪措施（本机实测同一配置复跑墙钟可摆动 ±30%）：
//   · 配对测量——每轮连续跑 on / off 各一次，用**同轮的差值**做样本。
//     A 组跑满 5 轮再跑 B 组的做法会把期间的系统漂移算成锁的贡献。
//   · 批内 kBatch 条 append，批末 flush 等写线程排空。kBatch 必须显著小于
//     ring 深度（kRingCapacity=1024）——批内一撞上背压自旋，开销就比锁贵
//     两个数量级，测出来的东西与被测对象无关。
//   · 报极差：差值落进极差里就直说「分辨不出」，不把噪声读成结论。
//
// A/B：WAL_DIAG_NO_MAINT_GATE=1 让 append 跳过共享锁（诊断开关，见
// wal_engine.h 的成员说明）。两组之间唯一的差异就是那两行。
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

#include "bench/bench.h"
#include "bench/bench_common.h"
#include "bench/bench_fixture.h"
#include "wal/buffer_pool.h"
#include "wal/transaction.h"
#include "wal/wal_engine.h"

#if defined(_WIN32)
// NOMINMAX：<windows.h> 的 min/max 宏会把 `std::min(a, b)` 拆成
// `std::(((a)<(b))?(a):(b))`，编译器报 "expected unqualified-id"。
// 只在这个文件里关掉，不影响其它翻译单元。
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <ctime>
#endif

namespace walbench {
namespace {

// 批大小：800 是 ring 深度（1024）的四分之三，仍留出「上一批刚 flush 完、
// 写线程还没开始排空」的余量。取这么大的原因：批内 append 的总耗时
// （800 × 0.55 μs ≈ 440 μs）远大于 steady_clock 的分辨率与批末通知的抖动，
// 且批数少意味着 flush 的次数少——flush 是唯一会打断稳态的东西。
constexpr size_t kBatch = 800;

// E2 的页集：16 页（远小于默认 256 帧，稳态零缺页）。页集小是刻意的——
// 本实验要的是「一次真实提交的 CPU 构成」，缺页与换页属于另一个维度
// （throughput 场景覆盖）。
constexpr size_t kE2Pages = 16;

void set_env(const char* name, const char* value) {
#if defined(_MSC_VER)
    _putenv_s(name, value == nullptr ? "" : value);
#else
    if (value == nullptr || value[0] == '\0') {
        unsetenv(name);
    } else {
        setenv(name, value, 1);
    }
#endif
}

// 调用方线程消耗的 CPU —— 用 cycle 计数，不用 GetProcessTimes。
//
// 为什么不能用进程/线程 CPU 时间：Windows 的 FILETIME 单位虽是 100 ns，
// 但**更新粒度取决于时钟中断**（默认 15.6 ms）。在微秒级的批内窗口里
// 读出来要么是 0、要么一次跳 15625 μs，算出来的「差值」纯粹是量化噪声
// ——实测第一版就得到「跳过锁反而多花 305 ns/次」这种荒谬结果。
//
// QueryThreadCycleTime 给的是线程累计 cycle（含内核态），精度到单个 cycle，
// 且不受阻塞影响：fsync 期间线程在等 IO，cycle 不增长——这正好符合
// 「CPU 占比」的定义（分母是真正烧掉的 CPU，不是墙钟）。
//
// POSIX 侧用 CLOCK_THREAD_CPUTIME_ID，返回纳秒。两者单位不同，但都只用于
// **同口径相除**（占比），不做跨单位换算。
uint64_t thread_cpu_ticks() {
#if defined(_WIN32)
    ULONG64 cycles = 0;
    if (!QueryThreadCycleTime(GetCurrentThread(), &cycles)) return 0;
    return static_cast<uint64_t>(cycles);
#else
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return 0;
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
           static_cast<uint64_t>(ts.tv_nsec);
#endif
}

// 把 cycle 折成纳秒的比例。Windows 的 cycle 需要一次校准（TSC 频率因机器
// 而异）；POSIX 侧 thread_cpu_ticks() 返回的就是纳秒，比例恒为 1。
double g_ticks_per_ns = 1.0;

// 校准只做一次：忙等约 20 ms，用「cycle 增量 / 墙钟增量」估频率。忙等期间
// 线程不阻塞，两个量测的是同一段真实时间，所以这个比值就是 TSC 频率。
void calibrate_ticks() {
#if defined(_WIN32)
    const uint64_t c0 = thread_cpu_ticks();
    const Clock::time_point t0 = Clock::now();
    volatile double sink = 0.0;
    double x = 1.0;
    while (us_between(t0, Clock::now()) < 20000.0) {
        for (int i = 0; i < 4096; ++i) {
            x = x * 1.0000001 + 1e-9;
            sink = x;
        }
    }
    const uint64_t c1 = thread_cpu_ticks();
    const double ns = us_between(t0, Clock::now()) * 1000.0;
    (void)sink;
    if (ns > 0.0 && c1 > c0) {
        g_ticks_per_ns = static_cast<double>(c1 - c0) / ns;
    }
#endif
}

struct Round {
    double wall_ns{0.0};    // 每次操作的墙钟
    double cpu_ticks{0.0};  // 每次操作消耗的线程 CPU（cycle / ns，只用于比值）
    double flush_ms{0.0};   // 准备成本（E1 的 flush / E2 的 commit）
    size_t ops{0};
};

// E1：纯 append。返回 append 阶段的墙钟与线程 CPU。
Round run_append_round(const std::string& dir, size_t ops) {
    std::string err;
    if (!wipe_dir(dir, &err)) {
        std::fprintf(stderr, "bench: %s\n", err.c_str());
        std::exit(1);
    }

    wal::WalEngine wal(wal::WalOptions{dir});
    const Status open_st = wal.open();
    if (!open_st.ok()) {
        std::fprintf(stderr, "bench: open %s failed: %s\n", dir.c_str(),
                     open_st.error().c_str());
        std::exit(1);
    }

    // 24 字节 UPDATE 形态 body（page_id / offset / old / new 各 8 字节）。
    // 内容固定：本场景测写入路径的开销，不测 CRC 随内容变化的开销。
    const std::vector<std::byte> body(24, std::byte{0x5A});

    double append_us = 0.0;
    uint64_t append_ticks = 0;
    double flush_us = 0.0;
    wal::Lsn last = wal::kNullLsn;
    size_t done = 0;
    while (done < ops) {
        const size_t n = std::min(kBatch, ops - done);

        const uint64_t c0 = thread_cpu_ticks();
        const Clock::time_point t0 = Clock::now();
        for (size_t i = 0; i < n; ++i) {
            const Result<wal::Lsn> r =
                wal.append(wal::RecordType::UPDATE, 1, last, body);
            if (!r.ok()) {
                std::fprintf(stderr, "bench: append failed: %s\n",
                             r.error().c_str());
                std::exit(1);
            }
            last = r.value();
        }
        const Clock::time_point t1 = Clock::now();
        append_us += us_between(t0, t1);
        append_ticks += thread_cpu_ticks() - c0;

        const Clock::time_point t2 = Clock::now();
        const Status fs = wal.flush(last);
        if (!fs.ok()) {
            std::fprintf(stderr, "bench: flush failed: %s\n",
                         fs.error().c_str());
            std::exit(1);
        }
        flush_us += us_between(t2, Clock::now());

        done += n;
    }

    Round r;
    r.ops = done;
    r.wall_ns = append_us * 1000.0 / static_cast<double>(done);
    r.cpu_ticks = static_cast<double>(append_ticks) / static_cast<double>(done);
    r.flush_ms = flush_us / 1000.0;
    return r;
}

// E2：完整事务。返回每事务的墙钟与 CPU（覆盖 begin..commit 全程）。
//
// updates 是每事务的记录条数（append 次数 = 2 + updates：BEGIN、UPDATE×k、
// COMMIT）。扫它是为了判别：锁的成本必须随 append 次数**线性增长**，
// 若差值不随 k 变，那它是固定偏置（文件系统、冷启动、调度），不是锁。
Round run_txn_round(const std::string& dir, size_t txns, size_t updates) {
    std::string err;
    if (!wipe_dir(dir, &err)) {
        std::fprintf(stderr, "bench: %s\n", err.c_str());
        std::exit(1);
    }

    wal::WalEngine wal(wal::WalOptions{dir});
    Status st = wal.open();
    if (!st.ok()) {
        std::fprintf(stderr, "bench: open %s failed: %s\n", dir.c_str(),
                     st.error().c_str());
        std::exit(1);
    }
    std::unique_ptr<wal::BufferPool> pool(new wal::BufferPool(
        std::unique_ptr<wal::PageStore>(
            new wal::FilePageStore(dir + "/pages.dat")),
        wal::BufferPoolOptions{256}));

    // 影子副本：before-image 必须与页上真实内容一致（见 bench_fixture.h）。
    std::vector<std::vector<std::byte>> shadow(
        kE2Pages + 1, std::vector<std::byte>(wal::kPageSize, std::byte{0}));

    // 固定种子：on / off 两组必须跑同一串随机访问，否则差值是工作负载
    // 差异而不是锁。
    Rng rng(0x5DEECE66Dull);
    uint64_t value = 0;

    const uint64_t c0 = thread_cpu_ticks();
    const Clock::time_point t0 = Clock::now();
    for (size_t i = 0; i < txns; ++i) {
        st = run_one_txn(wal, *pool, nullptr, shadow, kE2Pages, updates,
                         &rng, &value, nullptr);
        if (!st.ok()) {
            std::fprintf(stderr, "bench: txn failed: %s\n", st.error().c_str());
            std::exit(1);
        }
    }
    const Clock::time_point t1 = Clock::now();
    const uint64_t ticks = thread_cpu_ticks() - c0;
    const double wall_us = us_between(t0, t1);

    const Result<wal::FlushResult> fr = pool->flush_dirty(wal);
    if (!fr.ok()) {
        std::fprintf(stderr, "bench: final flush failed: %s\n",
                     fr.error().c_str());
        std::exit(1);
    }

    Round r;
    r.ops = txns;
    r.wall_ns = wall_us * 1000.0 / static_cast<double>(txns);
    r.cpu_ticks = static_cast<double>(ticks) / static_cast<double>(txns);
    r.flush_ms = 0.0;
    return r;
}

struct PairStat {
    double diff{0.0};   // 中位配对差值（on - off）
    double lo{0.0};
    double hi{0.0};
    double on_ref{0.0};  // on 组的中位数（算百分比的分母）
};

// E3：`std::shared_mutex` 共享获取的伸缩性（纯锁，无 IO、无引擎）。
//
// 为什么单独测它：roadmap 2.2 的动机是「多写线程下是 cache-line 争用点」，
// 而那与单线程的绝对成本是两个问题。E1 给出单线程 17 ns，这里回答「多个
// 线程同时取共享锁时它会涨到多少」——共享模式并不互斥，但每次获取都是一次
// 对锁内部计数的原子 RMW，多核之间会 ping-pong 同一条 cache line。
//
// 这是**锁本身**的成本，不含 append 的其它环节，所以不能与 E1 的数字相加；
// 它的用途是划线：引擎定位单写者，若将来要支持多写者，这把锁就是第一个
// 要换掉的东西——需要多长的数据支撑这条判断。
struct ContentionRow {
    size_t threads{0};
    double ns_per_op{0.0};
};

double measure_shared_lock_ns(size_t threads, size_t ops_per_thread) {
    std::shared_mutex m;
    std::atomic<size_t> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> pool;
    pool.reserve(threads);

    for (size_t t = 0; t < threads; ++t) {
        pool.emplace_back([&m, &ready, &go, ops_per_thread, t]() {
            uint64_t local = 0;
            ready.fetch_add(1, std::memory_order_release);
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (size_t k = 0; k < ops_per_thread; ++k) {
                std::shared_lock<std::shared_mutex> lk(m);
                // 临界区里只做本地累加：不能放原子操作，否则测的是那条
                // 原子操作的争用，而不是锁的。
                local += k + t;
            }
            // 结果必须对外可见，否则编译器可以删掉整个循环。
            if (local == 0xFFFFFFFFull) {
                std::fprintf(stderr, "bench: impossible\n");
            }
        });
    }

    while (ready.load(std::memory_order_acquire) < threads) {
        std::this_thread::yield();
    }

    const Clock::time_point t0 = Clock::now();
    go.store(true, std::memory_order_release);
    for (std::thread& th : pool) th.join();
    const double us = us_between(t0, Clock::now());

    return us * 1000.0 /
           static_cast<double>(threads * ops_per_thread);
}

// 配对差值的统计。用配对而不是「两组各自的中位数相减」：轮与轮之间的
// 系统漂移（频率、后台 IO）在配对里被同轮相减消掉，只剩锁的贡献。
PairStat diff_stats(const std::vector<double>& on,
                     const std::vector<double>& off) {
    std::vector<double> d;
    d.reserve(on.size());
    for (size_t i = 0; i < on.size(); ++i) d.push_back(on[i] - off[i]);
    std::sort(d.begin(), d.end());
    PairStat s;
    s.diff = d[d.size() / 2];
    s.lo = d.front();
    s.hi = d.back();
    s.on_ref = median(on);
    return s;
}

// 配对跑 repeat 轮。
//
// **顺序必须交替**：第 0 轮先 on 后 off，第 1 轮先 off 后 on，依此类推。
// 固定「总是先 on」会把「先跑的那组承担冷启动」算进差值——目录与页文件
// 首次创建、NTFS 日志、页缓存预热的成本全落在 on 组，实测让差值从
// +16.8 ns 漂到 +30.8 ns（E1）、从 −0.6 μs 漂到 +2.5 μs（E2）。交替之后
// 这个偏置在配对差值里正负相消，剩下的才是锁本身。
struct PairedRounds {
    std::vector<double> wall_on, wall_off, cpu_on, cpu_off;
    double flush_ms{0.0};
};

template <typename Fn>
PairedRounds paired_run(const std::string& base, size_t units, size_t repeat,
                         bool keep, Fn fn) {
    PairedRounds out;
    for (size_t i = 0; i < repeat; ++i) {
        const std::string dir_on = base + "/on_" + std::to_string(i);
        const std::string dir_off = base + "/off_" + std::to_string(i);

        Round a, b;
        if (i % 2 == 0) {
            set_env("WAL_DIAG_NO_MAINT_GATE", nullptr);
            a = fn(dir_on, units);
            set_env("WAL_DIAG_NO_MAINT_GATE", "1");
            b = fn(dir_off, units);
        } else {
            set_env("WAL_DIAG_NO_MAINT_GATE", "1");
            b = fn(dir_off, units);
            set_env("WAL_DIAG_NO_MAINT_GATE", nullptr);
            a = fn(dir_on, units);
        }
        set_env("WAL_DIAG_NO_MAINT_GATE", nullptr);

        out.wall_on.push_back(a.wall_ns);
        out.wall_off.push_back(b.wall_ns);
        out.cpu_on.push_back(a.cpu_ticks);
        out.cpu_off.push_back(b.cpu_ticks);
        out.flush_ms = a.flush_ms;

        if (!keep) {
            cleanup_dir(dir_on, false);
            cleanup_dir(dir_off, false);
        }
    }
    return out;
}

}  // namespace

void run_append(const CommonOptions& opt, size_t txns) {
    // E1 的样本量固定，不跟随 --txns：它对样本量的需求由「锁 ~15 ns、
    // 要把它推到单轮抖动之上」决定（30 万次 ≈ 4.5 ms），与 E2 的事务数
    // 是两件事。让 --txns 只控制 E2，才能把 E2 的样本加大而不把 E1 拖成
    // 几分钟。
    const size_t kE1Ops = 307200;

    std::printf("\n## append — 热路径 maintenance_gate_ 的开销（roadmap 2.2 评估）\n");
    std::printf("（配对测量 %zu 轮：每轮先持锁跑一遍、再跳过锁跑一遍，"
                "用同轮差值做样本）\n", opt.repeat);

    calibrate_ticks();
    if (g_ticks_per_ns <= 1.0) {
        std::printf("    警告：线程 CPU 计数器不可用（ticks/ns = %.2f），"
                    "CPU 列不可信\n", g_ticks_per_ns);
    }

    // ---- E1：纯 append（不含 fsync） ----
    std::printf("\n### E1 纯 append（不建事务、不 fsync）· %zu 条 · 每批 %zu\n",
                kE1Ops, kBatch);
    {
        const PairedRounds r = paired_run(opt.data_dir + "/e1", kE1Ops,
                                          opt.repeat, opt.keep_files,
                                          run_append_round);
        const PairStat w = diff_stats(r.wall_on, r.wall_off);
        const PairStat c = diff_stats(r.cpu_on, r.cpu_off);
        std::printf("    %-22s 墙钟 %7.1f ns/次   线程CPU %7.1f ns/次\n",
                    "持共享锁（默认）", w.on_ref,
                    c.on_ref / g_ticks_per_ns);
        std::printf("    %-22s 墙钟 %7.1f ns/次   线程CPU %7.1f ns/次\n",
                    "跳过共享锁（诊断）", median(r.wall_off),
                    median(r.cpu_off) / g_ticks_per_ns);
        std::printf("    配对差值 墙钟 %+.1f ns/次（%.1f%%，极差 %+.1f .. %+.1f）\n",
                    w.diff, w.on_ref > 0 ? w.diff * 100.0 / w.on_ref : 0.0,
                    w.lo, w.hi);
        std::printf("    配对差值 线程CPU %+.1f ns/次（%.1f%%，极差 %+.1f .. %+.1f）\n",
                    c.diff / g_ticks_per_ns,
                    c.on_ref > 0 ? c.diff * 100.0 / c.on_ref : 0.0,
                    c.lo / g_ticks_per_ns, c.hi / g_ticks_per_ns);
        std::printf("    每批 flush 等排空 %.1f ms（准备成本，未计入上面的 ns）\n",
                    r.flush_ms);
    }

    // ---- E2：完整事务（含 fsync），按 updates 数扫描 ----
    std::printf("\n### E2 完整事务（BEGIN + k×UPDATE + COMMIT，含 fsync）· "
                "%zu 事务\n", txns);
    std::printf("    每事务的 append 次数 = 2 + k。锁的成本必须随 k 线性增长；\n"
                "    若差值不随 k 变，那是固定偏置，不是锁。\n");
    {
        const size_t kUpdates[] = {1, 4, 16};
        for (size_t k : kUpdates) {
            const PairedRounds r =
                paired_run(opt.data_dir + "/e2_k" + std::to_string(k), txns,
                           opt.repeat, opt.keep_files,
                           [k](const std::string& d, size_t n) {
                               return run_txn_round(d, n, k);
                           });
            const PairStat w = diff_stats(r.wall_on, r.wall_off);
            const PairStat c = diff_stats(r.cpu_on, r.cpu_off);
            std::printf("    k=%-2zu  %zu 次append | 线程CPU %7.2f us/txn | "
                        "差值 %+.3f us/txn (%+5.2f%%, 极差 %+.3f .. %+.3f)\n",
                        k, 2 + k, c.on_ref / g_ticks_per_ns / 1000.0,
                        c.diff / g_ticks_per_ns / 1000.0,
                        c.on_ref > 0 ? c.diff * 100.0 / c.on_ref : 0.0,
                        c.lo / g_ticks_per_ns / 1000.0,
                        c.hi / g_ticks_per_ns / 1000.0);
            std::printf("          墙钟 %7.1f us/txn | 差值 %+.1f us/txn "
                        "(%+.2f%%)\n",
                        w.on_ref / 1000.0, w.diff / 1000.0,
                        w.on_ref > 0 ? w.diff * 100.0 / w.on_ref : 0.0);
        }
    }

    // ---- E3：共享锁本身的伸缩性 ----
    std::printf("\n### E3 std::shared_mutex 共享获取的伸缩性（纯锁，无 IO、"
                "无引擎）\n");
    {
        const size_t kOpsPerThread = 200000;
        const size_t counts[] = {1, 2, 4, 8};
        for (size_t n : counts) {
            std::vector<double> runs;
            runs.reserve(opt.repeat);
            for (size_t i = 0; i < opt.repeat; ++i) {
                runs.push_back(measure_shared_lock_ns(n, kOpsPerThread));
            }
            std::sort(runs.begin(), runs.end());
            std::printf("    %zu 线程 %7.1f ns/次\n", n, runs[runs.size() / 2]);
        }
        std::printf("    （共享模式不互斥，多线程下的变化来自锁内部计数的"
                    "cache line 争用）\n");
    }

    std::printf("\n    判据（roadmap 2.2）：E2 的 CPU 占比 > 5%% 才立项。\n"
                "    E1 的百分比是「写入路径内部」的占比——分子相同、分母更小，\n"
                "    不能直接当立项依据。\n");
}

}  // namespace walbench
