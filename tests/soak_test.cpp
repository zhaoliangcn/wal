// soak_test.cpp —— 长稳压测（roadmap 4.3）
//
// ## 为什么需要它
//
// 近期所有改动（doublewrite、Undo 前置校验、I/O 合并）的正确性都只在
// 「跑一遍 ctest」的尺度上验证过：几十秒、几千条记录、几个段。而**累积型**
// 问题需要时间才出现，且它们的共同特征是「单次操作完全正确，重复十万次后
// 整体错误」：
//
//   · fd / 句柄泄漏 —— 每次段滚动多留一个，几十次看不出来，几万次就耗尽；
//   · 注册表 / 锁表残留 —— 事务没注销，ATT 随检查点越来越大；
//   · 回收水位长期推进 —— 删到某个边界后突然删掉了还要用的段；
//   · shipper 与回收的竞态 —— 回收绝不能跑到「已确认水位」之前；
//   · 检查点失败重试的累积效应 —— 一次失败后状态没复位，后面全歪。
//
// 所以本用例不测「功能」，测**不变量随时间的稳定性**。
//
// ## 判据（全部显式、可数，不靠肉眼）
//
//   1. 零错误：任何 Status 失败、任何读己之写不一致都算失败；
//   2. 吞吐不衰减：无速率上限时比较首/尾三分位窗口的**中位数**（≥ 0.70）；
//      有速率上限时改为「达产率」（中位数 ≥ 0.90）——限速跑里吞吐恒等于
//      上限，用衰减判据毫无意义，必须换口径；
//   3. 句柄稳定：稳态窗口内 max - min ≤ 16，且尾部中位数 ≤ 头部 + 8；
//   4. 内存稳定：私有字节尾部中位数 ≤ 头部 + 32 MiB；
//   5. 磁盘有界：段数 ≤ 32、WAL 字节 ≤ 8 MiB —— 证明回收**真的在跑**，
//      否则长跑只是把磁盘写满（那时所有其它判据都会「通过」）；
//   6. 复制连续：sink 收到的 LSN 严格 +1，最终 confirmed == durable_lsn；
//   7. 收尾干净：txn_registry 为空、锁表为空；
//   8. 重启一致：恢复成功、用上检查点、无 loser、redo 有实际重放，
//      且**每个页槽的字节与影子模型完全一致**；恢复后刷盘再重开页文件，
//      字节仍一致（证明恢复结果本身是持久的）。
//
// ## 三个容易写错的地方（本文件刻意规避）
//
// **A. 检查点与回收不能并发。** `find_last_checkpoint` 会扫段，而
// `reclaim_segments` 会删段；两者在不同线程上并发时，一个线程可能正在读
// 另一个线程刚 unlink 的段。这不是被测对象，是测试自身的竞态，会把长跑
// 变成一个随机失败源。所以两者由**同一个维护线程串行**执行（检查点用
// 异步 request + wait_for_idle，仍保留「不阻塞写入」的语义）。
//
// **B. 吞吐判据必须先证明分母有意义。** 限速模式下 tps 等于设定值，衰减
// 判据会永远「通过」；因此限速模式改判达产率，并在输出里明写用的是哪个
// 口径。这与 roadmap 2.2 的教训是同一条：先证明差值随被测变量变化。
//
// **C. 吞吐判据还有第二个分母：机器给了多少 CPU。** 同一份二进制、同样的
// 参数，本机连跑 11 次落在 0.97–1.06，而共享 CI runner 上出现过 0.63——
// 引擎没动，机器动了。所以每窗口同时记录「进程 CPU / 他人占用 / 宿主 steal
// / cgroup 限流」，判据失败时先问一句：尾段的 CPU 是不是被拿走了？
// 判据要求损失被**解释满**——他人进程与 steal 的增量加起来 ≥ 损失的 80%，
// 或者进程被配额按住；解释满了是机器慢，降级为告警并打印证据，解释不满
// （CPU 没少，或少了却没人占用）仍判失败，那是引擎自己的问题。
// 全机 iowait **只打印、不判**：它是整机口径，邻居的磁盘负载同样抬高它。
// 这套归因逻辑在 tests/soak_verdict.h，由 soak_verdict_test 表驱动锁住。
//
// 用法：
//   wal_soak_test <data_dir> [seconds] [key=value ...]
//   key: threads / window_ms / ckpt_ms / reclaim_ms / segcap / rate / csv
//
// 24h 挂机（roadmap 验收口径）：
//   wal_soak_test soak_data 86400 rate=50 ckpt_ms=5000 reclaim_ms=2000
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "wal/buffer_pool.h"
#include "wal/checkpoint.h"
#include "wal/lock_manager.h"
#include "wal/retention.h"
#include "wal/transaction.h"
#include "wal/wal_engine.h"

// 判据的归因逻辑（纯函数，表驱动测试见 soak_verdict_test.cpp）
#include "soak_verdict.h"
#include "wal/wal_shipper.h"

#if defined(_WIN32)
// NOMINMAX：<windows.h> 的 min/max 宏会把 std::min(a,b) 拆成语法错误。
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")
#else
#include <dirent.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

using namespace wal;

// AddressSanitizer 构建下，内存判据必须换一个预算：ASan 的隔离区
// （quarantine）默认保留 256 MB 已释放块以便报告 use-after-free，长跑里
// 每次日志/段目录分配都会进隔离区，私有字节因此**单调上升且与泄漏无关**。
// 用同一个 32 MiB 预算会把「ASan 在正常工作」判成「内存泄漏」。
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SOAK_ASAN 1
#endif
#endif
#if !defined(SOAK_ASAN) && defined(__SANITIZE_ADDRESS__)
#define SOAK_ASAN 1
#endif

namespace {

#if defined(SOAK_ASAN)
constexpr uint64_t kMemoryBudget = 256ull * 1024 * 1024;
constexpr uint64_t kHandleSpan = 64;
#else
constexpr uint64_t kMemoryBudget = 32ull * 1024 * 1024;
constexpr uint64_t kHandleSpan = 16;
#endif

// ---------------------------------------------------------------------------
// 工作负载的形状
// ---------------------------------------------------------------------------

// 每个事务写 1–3 个槽，每槽 64 字节，等长更新（Transaction::update 的硬约束）。
// 等长是为了让 Undo 的字节区间拷贝可逆——这也是 redo 幂等的前提。
constexpr uint32_t kSlotSize = 64;
constexpr uint32_t kSlotsPerPage = 8;    // 只用页首 512 字节，便于整页比对
constexpr int kPagesPerThread = 8;       // 每个写线程独占 8 页（区间不相交）
constexpr int kMaxUpdatesPerTxn = 3;
constexpr int kBurstTxns = 64;           // 停维护后补写的尾部事务（保证 redo 有活干）

uint64_t make_value(uint64_t seq, uint32_t slot) {
    // splitmix64 的混合：相邻 seq / slot 产生差异极大的值，任何「半新半旧」
    // 的槽位都会在比对时露出来（全零或遗留旧值都不可能碰巧相等）。
    uint64_t x = seq * 0x9E3779B97F4A7C15ull + slot * 0xD6E8FEB86659FD93ull;
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBull;
    x ^= x >> 31;
    return x | 1;   // 永不为零：零是「从未写过」的页初值
}

void fill_slot(std::byte* out, uint64_t v) {
    // 值重复 8 遍并按位置异或：撕裂（只写了前一半）会同时破坏值与填充，
    // 单靠「前 8 字节对不对」查不出来。
    for (uint32_t i = 0; i < kSlotSize; ++i) {
        const uint8_t b = static_cast<uint8_t>((v >> (8 * (i % 8))) & 0xFFu);
        out[i] = static_cast<std::byte>(b ^ static_cast<uint8_t>(i * 31u));
    }
}

// ---------------------------------------------------------------------------
// 参数
// ---------------------------------------------------------------------------

struct Options {
    std::string dir{"soak_data"};
    double seconds{30.0};
    int threads{4};
    int window_ms{1000};
    int ckpt_ms{2000};
    int reclaim_ms{1000};
    uint64_t seg_cap{512 * 1024};
    int rate{0};            // 每个写线程的 txn/s 上限；0 = 不限速
    std::string csv;
    std::string wal_dir;
    std::string page_file;
    std::string ship_file;
};

Options parse_args(int argc, char** argv) {
    Options o;
    if (argc > 1) o.dir = argv[1];
    if (argc > 2) o.seconds = std::atof(argv[2]);
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        const size_t eq = a.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = a.substr(0, eq);
        const std::string v = a.substr(eq + 1);
        if (k == "threads") o.threads = std::atoi(v.c_str());
        else if (k == "window_ms") o.window_ms = std::atoi(v.c_str());
        else if (k == "ckpt_ms") o.ckpt_ms = std::atoi(v.c_str());
        else if (k == "reclaim_ms") o.reclaim_ms = std::atoi(v.c_str());
        else if (k == "segcap") o.seg_cap = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "rate") o.rate = std::atoi(v.c_str());
        else if (k == "csv") o.csv = v;
    }
    if (o.threads < 1) o.threads = 1;
    if (o.threads > 16) o.threads = 16;   // 页范围固定，越界会撞页
    if (o.window_ms < 100) o.window_ms = 100;
    o.wal_dir = o.dir + "/wal";
    o.page_file = o.dir + "/pages.dat";
    o.ship_file = o.dir + "/ship/shipped.bin";
    if (o.csv.empty()) o.csv = o.dir + "/metrics.csv";
    return o;
}

bool clean_dir(const std::string& dir) {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    if (ec) {
        std::fprintf(stderr, "[FAIL] 无法清理 %s：%s\n", dir.c_str(),
                     ec.message().c_str());
        return false;
    }
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        std::fprintf(stderr, "[FAIL] 无法创建 %s：%s\n", dir.c_str(),
                     ec.message().c_str());
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// 资源采样（fd/句柄 + 私有字节）
//
// 为什么是这两个：fd 泄漏在 Windows 上表现为句柄数单调上升（段文件、锁文件、
// 页文件都是句柄）；内存泄漏先体现在私有提交字节（private/PagefileUsage），
// 工作集会被系统裁剪，不适合做泄漏判据。
// ---------------------------------------------------------------------------

struct ResSample {
    uint64_t handles{0};
    uint64_t private_bytes{0};
    // ---- 机器侧供给（累计值，采样线程自己算窗口差值）-------------------
    //
    // 吞吐判据里其实混了两个自变量：**引擎有多快**、**机器给了多少 CPU**。
    // 20s 的短跑在共享 CI runner 上会把后者的波动记到前者账上——同一个
    // 二进制、同样的参数，本机 11 次跑出 0.97–1.06，而 CI 上出现过 0.63。
    // 只要不测「拿到了多少 CPU」，判据就无法把「引擎变慢」和「机器变慢」
    // 分开，只能红着等下一次复跑。故每窗口额外记五个量：
    //
    //   cpu_ms      本进程消耗的 CPU（user+sys）——换算成「用了几个核」；
    //   other_ms    全机忙、但既不属于本进程也不属于 steal 的 CPU；
    //   steal_ms    宿主（虚拟化层）抢走的 CPU——CI runner 上最可能的一项；
    //   throttle_ms cgroup v2 限流时长——配额把进程按住不放的证据；
    //   iowait_ms   全机 iowait——**只用于展示**：它是整机口径，邻居的磁盘
    //               负载同样会抬高它，拿它归因等于把别人的 I/O 记到我们账上。
    //
    // 前三者同口径可加（cpu + other + steal ≈ 全机忙），所以能当证据用；
    // 缺了它们，判据要么误杀要么放水。iowait 只能看，不能判。
    uint64_t cpu_ms{0};
    uint64_t other_ms{0};
    uint64_t steal_ms{0};
    uint64_t throttle_ms{0};
    uint64_t iowait_ms{0};
};

#if !defined(_WIN32)
// /proc/stat 首行的累计 jiffies（全机所有 CPU 之和），换回毫秒。
struct SystemCpu {
    uint64_t busy_ms{0};    // total - idle - iowait：真正在干活的 CPU
    uint64_t steal_ms{0};
    uint64_t iowait_ms{0};
    bool ok{false};
};

SystemCpu read_system_cpu() {
    SystemCpu c;
    std::FILE* f = std::fopen("/proc/stat", "r");
    if (f == nullptr) return c;
    char line[512];
    unsigned long long user = 0, nice = 0, sys = 0, idle = 0, iowait = 0,
                       irq = 0, softirq = 0, steal = 0;
    if (std::fgets(line, sizeof(line), f) != nullptr) {
        // 字段含义见 proc(5)：guest/guest_nice 已包含在 user/nice 里，不计入。
        if (std::sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                        &user, &nice, &sys, &idle, &iowait, &irq, &softirq,
                        &steal) == 8) {
            const long hz = ::sysconf(_SC_CLK_TCK);
            // 取不到 CLK_TCK 就整块放弃（ok 保持 false）：内核 HZ 有 100/250/
            // 1000 三档，按 100 硬算会在 250Hz 上把毫秒值缩小 2.5 倍——那比
            // 「没有主机侧指标」更糟，因为它看起来像有效数据。
            if (hz <= 0) {
                std::fclose(f);
                return c;
            }
            const uint64_t per = static_cast<uint64_t>(hz);
            // 先累加 jiffies 再一次性换算：逐个 jiffy 取整会在大计数上累积误差。
            const auto ms = [per](uint64_t jiffies) {
                return jiffies * 1000ull / per;
            };
            // busy 取「total - idle - iowait」而不是各分量相加：guest 的归属
            // 在不同内核版本上有差异，减法只依赖 idle/iowait 两个稳定字段。
            const uint64_t total =
                user + nice + sys + idle + iowait + irq + softirq + steal;
            c.busy_ms = ms(total - idle - iowait);
            c.steal_ms = ms(steal);
            c.iowait_ms = ms(iowait);
            c.ok = true;
        }
    }
    std::fclose(f);
    return c;
}

// cgroup v2 的 cpu.stat 路径：从 /proc/self/cgroup 取相对路径再拼。
// 只在 Linux 上有意义；取不到就当 0（判据退化为只看 CPU/other）。
const std::string& cgroup_cpu_stat_path() {
    static const std::string path = [] {
        std::FILE* f = std::fopen("/proc/self/cgroup", "r");
        if (f == nullptr) return std::string();
        char line[512];
        std::string rel;
        while (std::fgets(line, sizeof(line), f) != nullptr) {
            unsigned long long ver = 0;
            char rest[400] = {0};
            // v2 是单层：形如 "0::/user.slice/user-1000.slice/session.scope"
            if (std::sscanf(line, "%llu::%399s", &ver, rest) == 2) {
                rel = rest;
                break;
            }
        }
        std::fclose(f);
        if (rel.empty()) return std::string();
        return "/sys/fs/cgroup" + rel + "/cpu.stat";
    }();
    return path;
}

// 本 cgroup 累计被限流的时长。配额没用完时该值恒为 0；一旦限流，
// 它每秒涨几百毫秒——这是「机器按住我们」最硬的证据。
uint64_t read_cgroup_throttle_ms() {
    const std::string& path = cgroup_cpu_stat_path();
    if (path.empty()) return 0;
    std::FILE* f = std::fopen(path.c_str(), "r");
    if (f == nullptr) return 0;
    char line[256];
    unsigned long long usec = 0;
    while (std::fgets(line, sizeof(line), f) != nullptr) {
        if (std::sscanf(line, "throttled_usec %llu", &usec) == 1) break;
    }
    std::fclose(f);
    return usec / 1000;
}
#endif

ResSample sample_resources() {
    ResSample r;
#if defined(_WIN32)
    DWORD h = 0;
    if (GetProcessHandleCount(GetCurrentProcess(), &h)) r.handles = h;
    PROCESS_MEMORY_COUNTERS pmc{};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        r.private_bytes = static_cast<uint64_t>(pmc.PagefileUsage);
    }
    // Windows 用 GetProcessTimes 拿本进程 CPU；主机侧配额/steal 在这里
    // 没有等价物，留 0——判据在 Windows 上退化为「只看进程 CPU 与吞吐」，
    // 与改动前行为一致（Windows 作业没有出现过这个假阳性）。
    FILETIME ct{}, et{}, kt{}, ut{};
    if (GetProcessTimes(GetCurrentProcess(), &ct, &et, &kt, &ut)) {
        const auto to_ms = [](const FILETIME& t) {
            // FILETIME 是 100ns 单位
            return (static_cast<uint64_t>(t.dwHighDateTime) << 32 |
                    t.dwLowDateTime) /
                   10000ull;
        };
        r.cpu_ms = to_ms(kt) + to_ms(ut);
    }
#else
    if (DIR* d = ::opendir("/proc/self/fd")) {
        while (::readdir(d) != nullptr) ++r.handles;
        ::closedir(d);
    }
    if (std::FILE* f = std::fopen("/proc/self/status", "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), f)) {
            unsigned long long kb = 0;
            if (std::sscanf(line, "VmRSS: %llu kB", &kb) == 1) {
                r.private_bytes = static_cast<uint64_t>(kb) * 1024;
            }
        }
        std::fclose(f);
    }
    {
        struct rusage ru {};
        if (::getrusage(RUSAGE_SELF, &ru) == 0) {
            r.cpu_ms = static_cast<uint64_t>(ru.ru_utime.tv_sec) * 1000ull +
                       static_cast<uint64_t>(ru.ru_utime.tv_usec) / 1000ull +
                       static_cast<uint64_t>(ru.ru_stime.tv_sec) * 1000ull +
                       static_cast<uint64_t>(ru.ru_stime.tv_usec) / 1000ull;
        }
        const SystemCpu sc = read_system_cpu();
        if (sc.ok) {
            r.steal_ms = sc.steal_ms;
            r.iowait_ms = sc.iowait_ms;
            // other = 全机忙 - 本进程 - steal。**必须减掉 steal**：
            // /proc/stat 的 busy 已经把 steal 算在内，不减的话同一份 CPU 会
            // 在「他人占用」和「宿主 steal」两列各记一次——三列不再可加，
            // 而且 steal 一涨，判据就会误以为「别人在跑」而放过引擎回退。
            const uint64_t used = r.cpu_ms + sc.steal_ms;
            r.other_ms = sc.busy_ms > used ? sc.busy_ms - used : 0;
        }
        r.throttle_ms = read_cgroup_throttle_ms();
    }
#endif
    return r;
}

// ---------------------------------------------------------------------------
// 计数器
// ---------------------------------------------------------------------------

struct Metrics {
    std::atomic<uint64_t> commits{0};
    std::atomic<uint64_t> aborts{0};
    std::atomic<uint64_t> updates{0};
    std::atomic<uint64_t> errors{0};
    std::atomic<uint64_t> readbacks{0};
    std::atomic<uint64_t> readback_bad{0};

    std::mutex mu;
    std::string first_error;

    void fail(const std::string& e) {
        if (errors.fetch_add(1, std::memory_order_relaxed) == 0) {
            std::lock_guard<std::mutex> lk(mu);
            first_error = e;
        }
    }
};

struct MaintStats {
    std::atomic<uint64_t> ckpt_requests{0};
    std::atomic<uint64_t> ckpt_wait_errors{0};
    std::atomic<uint64_t> reclaim_calls{0};
    std::atomic<uint64_t> reclaim_blocked{0};
    std::atomic<uint64_t> reclaim_errors{0};
    std::atomic<uint64_t> segments_deleted{0};
    std::atomic<uint64_t> bytes_freed{0};
};

// ---------------------------------------------------------------------------
// 复制下游：写第二目录，并校验 LSN 连续
//
// 连续性就是「水位永远连续」这条语义的黑盒判据：一旦 shipper 跳过一条，
// 下游立刻看到 lsn != prev+1。而跳过恰恰是回收越界（删掉了还没发的段）
// 时最容易出现的后果——那种损坏在从库上看起来和正常数据一样。
// ---------------------------------------------------------------------------

struct ShipState {
    std::atomic<uint64_t> count{0};
    std::atomic<uint64_t> bytes{0};
    std::atomic<uint64_t> last_lsn{0};
    uint64_t first_lsn{0};
    bool dense{true};
    std::FILE* f{nullptr};

    Status on_record(const WalRecord& r) {
        const uint64_t lsn = r.header.lsn;
        const uint64_t prev = last_lsn.load(std::memory_order_relaxed);
        if (prev != 0 && lsn != prev + 1) {
            dense = false;
            return Status::Err("shipper saw a gap at lsn " + std::to_string(lsn) +
                               " (prev " + std::to_string(prev) + ")");
        }
        if (first_lsn == 0) first_lsn = lsn;
        const uint32_t len = static_cast<uint32_t>(r.body.size());
        if (std::fwrite(&lsn, sizeof(lsn), 1, f) != 1 ||
            std::fwrite(&len, sizeof(len), 1, f) != 1) {
            return Status::Err("ship sink write failed");
        }
        if (len != 0 && std::fwrite(r.body.data(), 1, len, f) != len) {
            return Status::Err("ship sink body write failed");
        }
        last_lsn.store(lsn, std::memory_order_relaxed);
        count.fetch_add(1, std::memory_order_relaxed);
        bytes.fetch_add(sizeof(lsn) + sizeof(len) + len,
                        std::memory_order_relaxed);
        return Status::Ok();
    }
};

struct Sample {
    double t{0};
    uint64_t commits{0}, aborts{0};
    // 窗口内**完成的事务数**（commit + abort）与折算速率。
    //
    // 用事务数而不是 commit 数做分子：工作负载里有 1/9 的 abort，拿 commit
    // 数去比「限速值」会天生少 11%（实测 0.89），那是分母与分子口径不一致，
    // 不是节拍没跑满。两个判据（衰减 / 达产率）都用这个口径。
    uint64_t txn_delta{0}, tps{0};
    uint64_t handles{0}, private_bytes{0};
    uint64_t wal_bytes{0}, segments{0};
    uint64_t ckpt_ok{0}, ckpt_fail{0}, deleted{0};
    uint64_t shipped{0}, lag{0};
    uint64_t att{0}, locks{0};
    // 机器侧供给（本窗口差值，不是累计值）：cpu/other/steal/iowait 已折算
    // 成「核」——1.0 表示窗口内平均占用一个满核；throttle_ms 是窗口内被
    // cgroup 限流的毫秒数。判据靠它们区分「引擎变慢」与「机器变慢」。
    double cpu_cores{0}, other_cores{0}, steal_cores{0}, iowait_cores{0};
    double throttle_ms{0};
};

// 资源曲线逐窗口落盘。
//
// **不能只在结束时写**：24h 挂机最需要曲线的时候恰恰是它中途失败的时候，
// 而那时内存里的 samples 随进程一起消失——留下的只有「进程退出码非零」，
// 没有失败前一刻的句柄/内存/段数。每行 fflush 的代价是每秒一次几十字节的
// 写，与 WAL 的 fsync 相比可以忽略。
class CsvWriter {
public:
    explicit CsvWriter(const std::string& path) {
        f_ = std::fopen(path.c_str(), "w");
        if (f_ == nullptr) return;
        std::fprintf(f_, "t_s,commits,aborts,txn_delta,tps,handles,"
                         "private_mib,wal_bytes,segments,ckpt_ok,ckpt_fail,"
                         "deleted,shipped,lag,att,locks,"
                         "cpu_cores,other_cores,steal_cores,iowait_cores,"
                         "throttle_ms\n");
        std::fflush(f_);
    }
    ~CsvWriter() {
        if (f_ != nullptr) std::fclose(f_);
    }
    CsvWriter(const CsvWriter&) = delete;
    CsvWriter& operator=(const CsvWriter&) = delete;

    bool ok() const { return f_ != nullptr; }

    void row(const Sample& s) {
        if (f_ == nullptr) return;
        std::fprintf(f_,
                     "%.2f,%llu,%llu,%llu,%llu,%llu,%.2f,%llu,%llu,%llu,"
                     "%llu,%llu,%llu,%llu,%llu,%llu,"
                     "%.2f,%.2f,%.2f,%.2f,%.1f\n",
                     s.t, static_cast<unsigned long long>(s.commits),
                     static_cast<unsigned long long>(s.aborts),
                     static_cast<unsigned long long>(s.txn_delta),
                     static_cast<unsigned long long>(s.tps),
                     static_cast<unsigned long long>(s.handles),
                     static_cast<double>(s.private_bytes) / 1048576.0,
                     static_cast<unsigned long long>(s.wal_bytes),
                     static_cast<unsigned long long>(s.segments),
                     static_cast<unsigned long long>(s.ckpt_ok),
                     static_cast<unsigned long long>(s.ckpt_fail),
                     static_cast<unsigned long long>(s.deleted),
                     static_cast<unsigned long long>(s.shipped),
                     static_cast<unsigned long long>(s.lag),
                     static_cast<unsigned long long>(s.att),
                     static_cast<unsigned long long>(s.locks),
                     s.cpu_cores, s.other_cores, s.steal_cores,
                     s.iowait_cores, s.throttle_ms);
        std::fflush(f_);
    }

private:
    std::FILE* f_{nullptr};
};

// ---------------------------------------------------------------------------
// 一个事务
//
// old_value 必须来自页上的**当前字节**（peek_bytes），不能靠调用方记账：
// Undo 写回的是日志里的 before-image，记错了就是恢复后数据错位，而运行时
// 一切正常——这正是「只有重启才暴露」的一类缺陷。
// ---------------------------------------------------------------------------

Status do_one_txn(WalEngine& wal, BufferPool& pool, LockManager& locks,
                  uint64_t txn_id, PageId page, uint32_t first_slot, int n,
                  uint64_t seq, bool do_abort, std::vector<uint64_t>& shadow,
                  Metrics& m) {
    uint64_t values[kMaxUpdatesPerTxn] = {0, 0, 0};
    std::vector<std::byte> news[kMaxUpdatesPerTxn];
    {
        Transaction txn(wal, pool, txn_id, locks);
        Status st = txn.begin();
        if (!st.ok()) return st;
        for (int k = 0; k < n; ++k) {
            const uint32_t slot = first_slot + static_cast<uint32_t>(k);
            const uint32_t off = slot * kSlotSize;
            const Result<std::vector<std::byte>> old =
                pool.peek_bytes(page, off, kSlotSize);
            if (!old.ok()) return Status::Err("peek_bytes: " + old.error());
            values[k] = make_value(seq, slot);
            news[k].assign(kSlotSize, std::byte{0});
            fill_slot(news[k].data(), values[k]);
            st = txn.update(page, off, old.value().data(), kSlotSize,
                            news[k].data());
            if (!st.ok()) return st;
            m.updates.fetch_add(1, std::memory_order_relaxed);
        }
        if (do_abort) {
            // 周期性 abort 是刻意的：它把 CLR 写入 + before-image 应用 + ABORT
            // 持久化这条路径反复跑，而恢复期只有「有 abort 记录」时才会去
            // 验证 CLR 的重放。只跑 commit 的长跑覆盖不到它。
            st = txn.abort();
            if (st.ok()) m.aborts.fetch_add(1, std::memory_order_relaxed);
            return st;
        }
        st = txn.commit();
        if (!st.ok()) return st;
        m.commits.fetch_add(1, std::memory_order_relaxed);
    }

    // 读己之写：commit 返回后页上必须是刚写的值。这是运行期唯一能抓到
    // 「页与日志脱节」的地方——恢复期会重放，可能把错误盖掉。
    const uint32_t last_slot = first_slot + static_cast<uint32_t>(n - 1);
    const Result<std::vector<std::byte>> rb =
        pool.peek_bytes(page, last_slot * kSlotSize, kSlotSize);
    m.readbacks.fetch_add(1, std::memory_order_relaxed);
    if (!rb.ok()) return Status::Err("readback: " + rb.error());
    std::byte expect[kSlotSize];
    fill_slot(expect, values[n - 1]);
    if (std::memcmp(rb.value().data(), expect, kSlotSize) != 0) {
        m.readback_bad.fetch_add(1, std::memory_order_relaxed);
    }

    for (int k = 0; k < n; ++k) {
        shadow[page * kSlotsPerPage + (first_slot + static_cast<uint32_t>(k))] =
            values[k];
    }
    return Status::Ok();
}

// ---------------------------------------------------------------------------
// 写线程
// ---------------------------------------------------------------------------

void writer_thread(const Options& o, int idx, WalEngine& wal, BufferPool& pool,
                   LockManager& locks, std::vector<uint64_t>& shadow,
                   Metrics& m, std::atomic<bool>& stop) {
    const PageId page0 = 1 + static_cast<PageId>(idx) * kPagesPerThread;
    const std::chrono::nanoseconds interval =
        o.rate > 0 ? std::chrono::nanoseconds(1000000000ull /
                                             static_cast<uint64_t>(o.rate))
                   : std::chrono::nanoseconds(0);
    auto deadline = std::chrono::steady_clock::now();
    uint64_t seq = 0;

    while (!stop.load(std::memory_order_relaxed)) {
        const PageId page = page0 + (seq % kPagesPerThread);
        const int n = 1 + static_cast<int>(seq % kMaxUpdatesPerTxn);
        const uint32_t first_slot =
            static_cast<uint32_t>((seq * 7) % (kSlotsPerPage - n + 1));
        const uint64_t txn_id =
            ((static_cast<uint64_t>(idx) + 1) << 32) | (seq + 1);
        const bool do_abort = (seq % 9) == 4;

        const Status st = do_one_txn(wal, pool, locks, txn_id, page, first_slot,
                                     n, seq, do_abort, shadow, m);
        if (!st.ok()) {
            m.fail("writer " + std::to_string(idx) + " seq " +
                   std::to_string(seq) + ": " + st.error());
            break;
        }
        ++seq;

        if (o.rate > 0) {
            deadline += interval;
            const auto now = std::chrono::steady_clock::now();
            if (now < deadline) {
                std::this_thread::sleep_until(deadline);
            } else if (now - deadline > std::chrono::milliseconds(500)) {
                // 只有落后超过半秒（真的停摆过）才重排时间表。小超时**必须
                // 保留**：Windows 的定时器粒度约 15.6ms，20ms 的节拍每次都会
                // 睡成 ~31ms；若每轮都把 deadline 拉回 now，实际速率就永远比
                // 设定值低三成（实测 112/200）。保留原始时间表则下一轮会在
                // 「已经过期」的状态下立即返回，用突发把平均值补回来。
                deadline = now;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// 维护线程：检查点 → 回收，串行（见文件头 A）
// ---------------------------------------------------------------------------

void maintenance_thread(const Options& o, WalEngine& wal, BufferPool& pool,
                        RetentionRegistry& registry, CheckpointManager& ck,
                        MaintStats& s, std::atomic<bool>& stop) {
    const auto ckpt_every = std::chrono::milliseconds(o.ckpt_ms);
    const auto reclaim_every = std::chrono::milliseconds(o.reclaim_ms);
    auto next_ckpt = std::chrono::steady_clock::now() + ckpt_every;
    auto next_reclaim = std::chrono::steady_clock::now() + reclaim_every;

    while (!stop.load(std::memory_order_relaxed)) {
        const auto now = std::chrono::steady_clock::now();

        if (now >= next_ckpt) {
            s.ckpt_requests.fetch_add(1, std::memory_order_relaxed);
            const auto t0 = std::chrono::steady_clock::now();
            const Status req = ck.request_checkpoint();
            if (req.ok()) {
                const Status w = ck.wait_for_idle(30000);
                if (!w.ok()) s.ckpt_wait_errors.fetch_add(1);
                const auto ms = std::chrono::duration_cast<
                    std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                               t0).count();
                // 检查点耗时是长跑的**核心观测量**：它一旦被写入压住，
                // 回收水位就停住，日志只会越长越多——而所有「吞吐/句柄」
                // 判据都还正常。只在超过一个窗口时打印，避免刷屏。
                if (ms >= 500) {
                    std::fprintf(stderr,
                                 "[soak] checkpoint took %lldms (wait ok=%d)\n",
                                 static_cast<long long>(ms), w.ok() ? 1 : 0);
                }
            } else {
                std::fprintf(stderr, "[soak] checkpoint request rejected: %s\n",
                             req.error().c_str());
            }
            next_ckpt = std::chrono::steady_clock::now() + ckpt_every;
        }

        if (std::chrono::steady_clock::now() >= next_reclaim) {
            s.reclaim_calls.fetch_add(1, std::memory_order_relaxed);
            const auto t0 = std::chrono::steady_clock::now();
            ReclaimOptions ro;
            ro.min_segments = 2;   // 至少留两段：当前段 + 一个可重放的窗口
            ro.min_bytes = 0;
            ro.dry_run = false;
            const Result<ReclaimReport> rep =
                reclaim_segments(wal, registry, ro);
            if (!rep.ok()) {
                s.reclaim_errors.fetch_add(1, std::memory_order_relaxed);
                std::fprintf(stderr, "[soak] reclaim failed: %s\n",
                             rep.error().c_str());
            } else if (rep.value().blocked) {
                s.reclaim_blocked.fetch_add(1, std::memory_order_relaxed);
            } else {
                s.segments_deleted.fetch_add(rep.value().segments_deleted,
                                             std::memory_order_relaxed);
                s.bytes_freed.fetch_add(rep.value().bytes_freed,
                                        std::memory_order_relaxed);
            }
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0).count();
            if (ms >= 500) {
                std::fprintf(stderr, "[soak] reclaim took %lldms\n",
                             static_cast<long long>(ms));
            }
            next_reclaim = std::chrono::steady_clock::now() + reclaim_every;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

// ---------------------------------------------------------------------------
// shipper 线程：尽量把已持久化的记录全部发出去
// ---------------------------------------------------------------------------

void shipper_thread(WalShipper& shipper, Metrics& m, std::atomic<bool>& stop) {
    while (!stop.load(std::memory_order_relaxed)) {
        const Result<Lsn> r = shipper.pump();
        if (!r.ok()) {
            m.fail("shipper: " + r.error());
            break;
        }
        if (r.value() == kNullLsn) {
            // 没有新记录可发：等一下。这里睡眠而不是忙等，否则 4 个写线程
            // 的 CPU 会被一个空转的复制线程抢走，吞吐判据测的就不是写了。
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
}

// ---------------------------------------------------------------------------
// 统计工具
// ---------------------------------------------------------------------------

uint64_t median(std::vector<uint64_t> v) {    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// 供给量是「核」与「毫秒」，本来就带小数，单独一个 double 版本。
double median_d(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// 判据文案里「核」出现十几遍，统一两位小数，省得每处手写一遍 snprintf。
std::string fmt_core(double v) {
    char b[32];
    std::snprintf(b, sizeof(b), "%.2f", v);
    return b;
}

uint64_t wal_bytes_on_disk(const WalEngine& wal) {
    uint64_t sum = 0;
    for (const SegmentInfo& s : wal.segment_list()) sum += s.valid_bytes;
    return sum;
}

int g_failures = 0;
int g_warnings = 0;

void verdict(bool ok, const std::string& msg) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", msg.c_str());
    if (!ok) ++g_failures;
}

// 告警：判据不成立但**有证据表明原因在被测对象之外**（见文件头 C）。
// 不计失败，但必须计数并在结果行里露出来——否则「降级」会变成静默放过。
void warning(const std::string& msg) {
    std::printf("[WARN] %s\n", msg.c_str());
    ++g_warnings;
}

// ---------------------------------------------------------------------------
// 单次较长运行的结果
// ---------------------------------------------------------------------------

struct RunResult {
    std::vector<Sample> samples;
    std::vector<uint64_t> shadow;
    uint64_t commits{0}, aborts{0}, updates{0}, errors{0}, readbacks{0},
        readback_bad{0};
    std::string first_error;
    uint64_t ckpt_ok{0}, ckpt_fail{0};
    uint64_t reclaim_calls{0}, reclaim_blocked{0}, reclaim_errors{0},
        segments_deleted{0};
    uint64_t shipped{0}, ship_last{0}, ship_first{0}, ship_bytes{0};
    bool ship_dense{true};
    Lsn durable{0}, confirmed{0};
    uint64_t att_size{0}, lock_count{0};
    uint64_t peak_segments{0}, peak_wal_bytes{0};
    uint64_t last_page_checks{0}, last_page_bad{0};
    bool used_checkpoint{false};
    uint64_t undo_txns{0}, redo_applied{0}, redo_scanned{0};
    uint64_t disk_checks{0}, disk_bad{0};
};

// 影子模型比对：读页上的每个槽，与「最后一次成功提交写入的值」比较。
bool compare_pages(BufferPool& pool, const std::vector<uint64_t>& shadow,
                   uint64_t* checks, uint64_t* bad, std::string* why) {
    *checks = 0;
    *bad = 0;
    const uint64_t max_page = (shadow.size() / kSlotsPerPage) - 1;
    for (PageId p = 1; p <= max_page; ++p) {
        for (uint32_t slot = 0; slot < kSlotsPerPage; ++slot) {
            const uint64_t want = shadow[p * kSlotsPerPage + slot];
            if (want == 0) continue;   // 从未写过：页初值是零，无需比对
            const Result<std::vector<std::byte>> got =
                pool.peek_bytes(p, slot * kSlotSize, kSlotSize);
            ++(*checks);
            if (!got.ok()) {
                ++(*bad);
                if (why->empty()) {
                    *why = "page " + std::to_string(p) + " slot " +
                           std::to_string(slot) + " 读取失败: " + got.error();
                }
                continue;
            }
            std::byte expect[kSlotSize];
            fill_slot(expect, want);
            if (std::memcmp(got.value().data(), expect, kSlotSize) != 0) {
                ++(*bad);
                if (why->empty()) {
                    *why = "page " + std::to_string(p) + " slot " +
                           std::to_string(slot) + " 字节与影子模型不符";
                }
            }
        }
    }
    return *bad == 0;
}

RunResult run_soak(const Options& o) {
    RunResult r;
    r.shadow.assign(static_cast<size_t>(o.threads * kPagesPerThread + 1) *
                        kSlotsPerPage,
                    0);

    CsvWriter csv(o.csv);
    if (!csv.ok()) {
        r.errors = 1;
        r.first_error = "无法写资源曲线: " + o.csv;
        return r;
    }

    Metrics m;
    MaintStats ms;
    ShipState ship;

    std::atomic<bool> stop_writers{false};
    std::atomic<bool> stop_maint{false};
    std::atomic<bool> stop_shipper{false};
    std::atomic<bool> stop_sampler{false};

    {
        WalEngine wal({o.wal_dir, o.seg_cap});
        const Status opened = wal.open();
        if (!opened.ok()) {
            std::fprintf(stderr, "[FAIL] wal.open: %s\n",
                         opened.error().c_str());
            r.errors = 1;
            r.first_error = opened.error();
            return r;
        }
        BufferPool pool(std::unique_ptr<PageStore>(new FilePageStore(o.page_file)),
                        BufferPoolOptions{64});

        RetentionRegistry registry;
        ship.f = std::fopen(o.ship_file.c_str(), "wb");
        if (ship.f == nullptr) {
            std::fprintf(stderr, "[FAIL] 无法创建 %s\n", o.ship_file.c_str());
            r.errors = 1;
            return r;
        }
        WalShipper shipper(wal, registry,
                           [&ship](const WalRecord& rec) {
                               return ship.on_record(rec);
                           },
                           WalShipper::Options{});
        const Status sst = shipper.start();
        if (!sst.ok()) {
            std::fprintf(stderr, "[FAIL] shipper.start: %s\n",
                         sst.error().c_str());
            r.errors = 1;
            r.first_error = sst.error();
            std::fclose(ship.f);
            return r;
        }

        CheckpointManager ck(wal, pool);
        LockManager locks;

        std::vector<std::thread> writers;
        for (int i = 0; i < o.threads; ++i) {
            writers.emplace_back(writer_thread, std::cref(o), i, std::ref(wal),
                                 std::ref(pool), std::ref(locks),
                                 std::ref(r.shadow), std::ref(m),
                                 std::ref(stop_writers));
        }
        std::thread maint(maintenance_thread, std::cref(o), std::ref(wal),
                          std::ref(pool), std::ref(registry), std::ref(ck),
                          std::ref(ms), std::ref(stop_maint));
        std::thread ship_thr(shipper_thread, std::ref(shipper), std::ref(m),
                             std::ref(stop_shipper));

        // ---- 采样线程 -----------------------------------------------------
        std::thread sampler([&] {
            const auto t0 = std::chrono::steady_clock::now();
            auto next = t0 + std::chrono::milliseconds(o.window_ms);
            uint64_t prev_txns = 0;
            uint64_t prev_cpu_ms = 0, prev_other_ms = 0, prev_steal_ms = 0,
                     prev_iowait_ms = 0, prev_throttle_ms = 0;
            while (!stop_sampler.load(std::memory_order_relaxed)) {
                std::this_thread::sleep_until(next);
                next += std::chrono::milliseconds(o.window_ms);

                const ResSample res = sample_resources();
                Sample s;
                const auto now = std::chrono::steady_clock::now();
                s.t = std::chrono::duration<double>(now - t0).count();
                s.commits = m.commits.load(std::memory_order_relaxed);
                s.aborts = m.aborts.load(std::memory_order_relaxed);
                const uint64_t txns = s.commits + s.aborts;
                s.txn_delta = txns - prev_txns;
                s.tps = static_cast<uint64_t>(
                    static_cast<double>(s.txn_delta) * 1000.0 / o.window_ms);
                prev_txns = txns;
                // 供给量取「本窗口差值 / 窗口长度」：累计值本身随运行时间
                // 单调上升，直接比较首尾只会得到「后面一定更大」的假象。
                {
                    const double win_ms =
                        static_cast<double>(std::max(1, o.window_ms));
                    const auto delta = [](uint64_t cur, uint64_t& prev) {
                        const uint64_t d = cur >= prev ? cur - prev : 0;
                        prev = cur;
                        return d;
                    };
                    const auto rate = [win_ms](uint64_t d) {
                        return static_cast<double>(d) / win_ms;
                    };
                    s.cpu_cores = rate(delta(res.cpu_ms, prev_cpu_ms));
                    s.other_cores = rate(delta(res.other_ms, prev_other_ms));
                    s.steal_cores = rate(delta(res.steal_ms, prev_steal_ms));
                    s.iowait_cores = rate(delta(res.iowait_ms, prev_iowait_ms));
                    s.throttle_ms = static_cast<double>(
                        delta(res.throttle_ms, prev_throttle_ms));
                }
                s.handles = res.handles;
                s.private_bytes = res.private_bytes;
                s.wal_bytes = wal_bytes_on_disk(wal);
                s.segments = wal.segment_list().size();
                s.ckpt_ok = ck.checkpoints_completed();
                s.ckpt_fail = ck.checkpoints_failed();
                s.deleted = ms.segments_deleted.load(std::memory_order_relaxed);
                s.shipped = ship.count.load(std::memory_order_relaxed);
                const Lsn d = wal.durable_lsn();
                const uint64_t sent = ship.last_lsn.load(std::memory_order_relaxed);
                s.lag = d > sent ? d - sent : 0;
                s.att = wal.txn_registry().size();
                s.locks = locks.total_locks();
                r.samples.push_back(s);
                csv.row(s);
                r.peak_segments = std::max(r.peak_segments, s.segments);
                r.peak_wal_bytes = std::max(r.peak_wal_bytes, s.wal_bytes);

                if ((r.samples.size() % 10) == 0) {
                    std::fprintf(stderr,
                                 "[soak] t=%5.1fs commits=%llu tps=%llu "
                                 "handles=%llu private=%.1fMB segs=%llu "
                                 "ckpt=%llu/%llu deleted=%llu lag=%llu "
                                 "cpu=%.2f核 other=%.2f throttle=%.0fms\n",
                                 s.t, static_cast<unsigned long long>(s.commits),
                                 static_cast<unsigned long long>(s.tps),
                                 static_cast<unsigned long long>(s.handles),
                                 static_cast<double>(s.private_bytes) / 1048576.0,
                                 static_cast<unsigned long long>(s.segments),
                                 static_cast<unsigned long long>(s.ckpt_ok),
                                 static_cast<unsigned long long>(s.ckpt_fail),
                                 static_cast<unsigned long long>(s.deleted),
                                 static_cast<unsigned long long>(s.lag),
                                 s.cpu_cores, s.other_cores, s.throttle_ms);
                }
            }
        });

        // ---- 主计时 -------------------------------------------------------
        const auto deadline =
            std::chrono::steady_clock::now() +
            std::chrono::milliseconds(static_cast<long long>(o.seconds * 1000.0));
        while (std::chrono::steady_clock::now() < deadline) {
            if (m.errors.load(std::memory_order_relaxed) != 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        stop_writers.store(true, std::memory_order_relaxed);
        for (auto& t : writers) t.join();
        stop_maint.store(true, std::memory_order_relaxed);
        maint.join();
        ck.stop();          // 停在最后一个已完成的检查点上
        r.ckpt_ok = ck.checkpoints_completed();
        r.ckpt_fail = ck.checkpoints_failed();

        stop_sampler.store(true, std::memory_order_relaxed);
        sampler.join();

        // ---- 尾部补写：保证恢复必须真的重放一段 ---------------------------
        //
        // 维护线程已停，这段事务只会进 WAL，不会被检查点刷进页文件。若省略
        // 这一步，「重启一致」可能在「检查点恰好刚刷完」的窗口里空过。
        if (m.errors.load(std::memory_order_relaxed) == 0) {
            for (int i = 0; i < kBurstTxns; ++i) {
                const uint64_t seq = 1000000 + static_cast<uint64_t>(i);
                const PageId page = 1 + static_cast<PageId>(i % kPagesPerThread);
                const int n = 1 + (i % kMaxUpdatesPerTxn);
                const uint32_t first_slot =
                    static_cast<uint32_t>((i * 3) % (kSlotsPerPage - n + 1));
                const Status st = do_one_txn(wal, pool, locks,
                                             0xB0000000ull + i, page, first_slot,
                                             n, seq, false, r.shadow, m);
                if (!st.ok()) m.fail("burst: " + st.error());
            }
        }

        // ---- 复制收尾：把 durable 之前的全部发完 ---------------------------
        stop_shipper.store(true, std::memory_order_relaxed);
        ship_thr.join();
        if (m.errors.load(std::memory_order_relaxed) == 0) {
            const Lsn target = wal.durable_lsn();
            int guard = 0;
            while (shipper.confirmed_lsn() < target && guard++ < 10000) {
                const Result<Lsn> p = shipper.pump();
                if (!p.ok()) {
                    m.fail("final pump: " + p.error());
                    break;
                }
                if (p.value() == kNullLsn) break;   // 没有更多可发
            }
            r.confirmed = shipper.confirmed_lsn();
        }
        r.durable = wal.durable_lsn();
        r.att_size = wal.txn_registry().size();
        r.lock_count = locks.total_locks();
        shipper.stop();
        std::fflush(ship.f);

        r.ship_dense = ship.dense;
        r.shipped = ship.count.load(std::memory_order_relaxed);
        r.ship_bytes = ship.bytes.load(std::memory_order_relaxed);
        r.ship_first = ship.first_lsn;
        r.ship_last = ship.last_lsn.load(std::memory_order_relaxed);
    }

    // 关闭 ship 文件（引擎作用域之外，避免任何句柄泄漏干扰后续统计）
    if (ship.f != nullptr) {
        std::fclose(ship.f);
        ship.f = nullptr;
    }

    r.commits = m.commits.load();
    r.aborts = m.aborts.load();
    r.updates = m.updates.load();
    r.errors = m.errors.load();
    r.readbacks = m.readbacks.load();
    r.readback_bad = m.readback_bad.load();
    {
        std::lock_guard<std::mutex> lk(m.mu);
        r.first_error = m.first_error;
    }
    r.reclaim_calls = ms.reclaim_calls.load();
    r.reclaim_blocked = ms.reclaim_blocked.load();
    r.reclaim_errors = ms.reclaim_errors.load();
    r.segments_deleted = ms.segments_deleted.load();

    // ---- 重启恢复 ---------------------------------------------------------
    if (r.errors == 0) {
        WalEngine wal2({o.wal_dir, o.seg_cap});
        const Status st = wal2.open();
        if (!st.ok()) {
            r.errors = 1;
            r.first_error = "reopen: " + st.error();
        } else {
            BufferPool pool2(
                std::unique_ptr<PageStore>(new FilePageStore(o.page_file)),
                BufferPoolOptions{64});
            const Result<RecoveryReport> rep = recover(wal2, pool2);
            if (!rep.ok()) {
                r.errors = 1;
                r.first_error = "recover: " + rep.error();
            } else {
                r.used_checkpoint = rep.value().used_checkpoint;
                r.undo_txns = rep.value().undo.txns_aborted;
                r.redo_applied = rep.value().redo.applied;
                r.redo_scanned = rep.value().redo.scanned;
                std::string why;
                compare_pages(pool2, r.shadow, &r.last_page_checks,
                              &r.last_page_bad, &why);
                if (!why.empty()) r.first_error = why;

                // 恢复结果必须自己能落盘：刷脏后重开页文件再比一次。
                const Result<FlushResult> fr = pool2.flush_dirty(wal2);
                if (!fr.ok()) {
                    r.errors = 1;
                    r.first_error = "flush after recover: " + fr.error();
                }
            }
        }
    }

    if (r.errors == 0 && r.last_page_bad == 0) {
        FilePageStore store(o.page_file);
        uint64_t checks = 0, bad = 0;
        std::string why;
        const uint64_t max_page = (r.shadow.size() / kSlotsPerPage) - 1;
        for (PageId p = 1; p <= max_page; ++p) {
            for (uint32_t slot = 0; slot < kSlotsPerPage; ++slot) {
                const uint64_t want = r.shadow[p * kSlotsPerPage + slot];
                if (want == 0) continue;
                std::vector<std::byte> buf;
                if (!store.read(p, buf).ok()) {
                    ++bad;
                    if (why.empty()) why = "page file read failed";
                    continue;
                }
                std::byte expect[kSlotSize];
                fill_slot(expect, want);
                ++checks;
                if (std::memcmp(buf.data() + slot * kSlotSize, expect,
                                kSlotSize) != 0) {
                    ++bad;
                    if (why.empty()) {
                        why = "page " + std::to_string(p) + " slot " +
                              std::to_string(slot) + " 恢复后未持久";
                    }
                }
            }
        }
        r.disk_checks = checks;
        r.disk_bad = bad;
        if (!why.empty()) r.first_error = why;
    }
    return r;
}

// 限速模式下的定时器精度。
//
// Windows 的默认定时器粒度约 15.6ms，`sleep_until(20ms)` 实际睡成
// 15.6/31.2ms 两档，平均 23.4ms —— 节拍 50 txn/s 只能跑到 43 左右，
// 达产率判据会被这个纯机械误差判失败（实测 0.88）。限速跑本来就不测
// 「能跑多快」，而是测「能不能长期稳定跑到设定值」，所以这里把粒度降到
// 1ms；只在 rate>0 时启用，并在析构时还原（timeBeginPeriod 是进程级
// 全局状态，不还原会影响同进程其它计时）。
class TimerResolution {
public:
    explicit TimerResolution(bool enable) : on_(enable) {
#if defined(_WIN32)
        if (on_) timeBeginPeriod(1);
#endif
    }
    ~TimerResolution() {
#if defined(_WIN32)
        if (on_) timeEndPeriod(1);
#endif
    }
    TimerResolution(const TimerResolution&) = delete;
    TimerResolution& operator=(const TimerResolution&) = delete;

private:
    bool on_{false};
};

}  // namespace

int main(int argc, char** argv) {
    const Options o = parse_args(argc, argv);
    // 作用域覆盖整次运行：采样与节拍都依赖同一个定时器精度。
    const TimerResolution timer_boost(o.rate > 0);

    std::printf("[soak] dir=%s seconds=%.0f threads=%d window=%dms ckpt=%dms "
                "reclaim=%dms segcap=%llu rate=%d\n",
                o.dir.c_str(), o.seconds, o.threads, o.window_ms, o.ckpt_ms,
                o.reclaim_ms, static_cast<unsigned long long>(o.seg_cap),
                o.rate);

    if (!clean_dir(o.dir)) return 1;
    if (!clean_dir(o.dir + "/ship")) return 1;

    RunResult r = run_soak(o);

    std::printf("\n==== soak 结果 ====\n");
    std::printf("commits=%llu aborts=%llu updates=%llu errors=%llu "
                "readbacks=%llu (bad %llu)\n",
                static_cast<unsigned long long>(r.commits),
                static_cast<unsigned long long>(r.aborts),
                static_cast<unsigned long long>(r.updates),
                static_cast<unsigned long long>(r.errors),
                static_cast<unsigned long long>(r.readbacks),
                static_cast<unsigned long long>(r.readback_bad));
    if (!r.first_error.empty()) {
        std::printf("first_error=%s\n", r.first_error.c_str());
    }
    std::printf("checkpoints ok=%llu fail=%llu | reclaim calls=%llu blocked=%llu "
                "errors=%llu deleted=%llu | peak_segments=%llu peak_wal=%.2fMB\n",
                static_cast<unsigned long long>(r.ckpt_ok),
                static_cast<unsigned long long>(r.ckpt_fail),
                static_cast<unsigned long long>(r.reclaim_calls),
                static_cast<unsigned long long>(r.reclaim_blocked),
                static_cast<unsigned long long>(r.reclaim_errors),
                static_cast<unsigned long long>(r.segments_deleted),
                static_cast<unsigned long long>(r.peak_segments),
                static_cast<double>(r.peak_wal_bytes) / 1048576.0);
    std::printf("shipped=%llu bytes=%.2fMB dense=%d last=%llu durable=%llu "
                "confirmed=%llu\n",
                static_cast<unsigned long long>(r.shipped),
                static_cast<double>(r.ship_bytes) / 1048576.0,
                r.ship_dense ? 1 : 0,
                static_cast<unsigned long long>(r.ship_last),
                static_cast<unsigned long long>(r.durable),
                static_cast<unsigned long long>(r.confirmed));

    std::printf("\n==== soak verdict ====\n");

    verdict(r.errors == 0,
            "零错误：errors=" + std::to_string(r.errors) +
                (r.first_error.empty() ? "" : "（首个：" + r.first_error + "）"));
    verdict(r.readback_bad == 0,
            "读己之写一致：抽查 " + std::to_string(r.readbacks) + " 次，不符 " +
                std::to_string(r.readback_bad) + " 次");

    // ---- 吞吐：两种口径，见文件头 B -------------------------------------
    std::vector<uint64_t> tps;
    if (r.samples.size() > 4) {
        for (size_t i = 2; i < r.samples.size(); ++i) tps.push_back(r.samples[i].tps);
    }
    if (o.rate > 0) {
        // 限速跑：判「达产率」。分母是设定值，不是实测值——用实测值当分母
        // 会让判据恒真。
        const double expect = static_cast<double>(o.rate) * o.threads;
        const uint64_t med = median(tps);
        const double ratio = expect > 0 ? static_cast<double>(med) / expect : 0.0;
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "达产率（限速 %d txn/s × %d 线程）：中位数 %llu txn/s = "
                      "%.2f（判据 ≥ 0.90）",
                      o.rate, o.threads, static_cast<unsigned long long>(med),
                      ratio);
        verdict(ratio >= 0.90, buf);
    } else if (tps.size() >= 6) {
        const size_t third = tps.size() / 3;
        std::vector<uint64_t> head(tps.begin(), tps.begin() + third);
        std::vector<uint64_t> tail(tps.end() - third, tps.end());
        const uint64_t h = median(head), t = median(tail);
        const double ratio = h > 0 ? static_cast<double>(t) / h : 0.0;

        // 与 tps 同一批窗口的供给量：口径不一致的比较等于没比较。
        std::vector<double> cpu_h, cpu_t, other_h, other_t, steal_h, steal_t,
            io_h, io_t, thr_h, thr_t;
        const size_t first = 2;   // 与上面 tps 丢掉前两个预热窗口保持一致
        for (size_t i = first; i < r.samples.size(); ++i) {
            const Sample& s = r.samples[i];
            const size_t k = i - first;
            const bool in_head = k < third;
            const bool in_tail = k + third >= tps.size();
            if (!in_head && !in_tail) continue;
            (in_head ? cpu_h : cpu_t).push_back(s.cpu_cores);
            (in_head ? other_h : other_t).push_back(s.other_cores);
            (in_head ? steal_h : steal_t).push_back(s.steal_cores);
            (in_head ? io_h : io_t).push_back(s.iowait_cores);
            (in_head ? thr_h : thr_t).push_back(s.throttle_ms);
        }
        soak_verdict::Supply sh, st;
        sh.cpu_core = median_d(cpu_h);
        st.cpu_core = median_d(cpu_t);
        sh.other_core = median_d(other_h);
        st.other_core = median_d(other_t);
        sh.steal_core = median_d(steal_h);
        st.steal_core = median_d(steal_t);
        sh.throttle_ms = median_d(thr_h);
        st.throttle_ms = median_d(thr_t);
        sh.iowait_core = median_d(io_h);
        st.iowait_core = median_d(io_t);

        // 供给量无论判据过不过都打印：绿色跑也要能看出「机器在变慢」。
        // iowait 在这里只是给人看的——它是整机口径，不参与归因（见下面）。
        std::printf("[soak] 机器侧：进程 CPU %.2f → %.2f 核 | 他人占用 %.2f → "
                    "%.2f 核 | 宿主 steal %.2f → %.2f 核 | cgroup 限流 %.0f → "
                    "%.0f ms/窗口 | 全机 iowait %.2f → %.2f 核（仅供展示）\n",
                    sh.cpu_core, st.cpu_core, sh.other_core, st.other_core,
                    sh.steal_core, st.steal_core, sh.throttle_ms, st.throttle_ms,
                    sh.iowait_core, st.iowait_core);

        // 归因交给纯函数（tests/soak_verdict.h）：判据的正确性靠表驱动测试
        // 锁住，而不是靠「跑一遍看看」。三种结局——通过 / 告警 / 失败。
        soak_verdict::Evidence ev;
        ev.tps_ratio = ratio;
        ev.head = sh;
        ev.tail = st;
        ev.windows = tps.size();
        const soak_verdict::Decision d = soak_verdict::decide(ev);

        char buf[640];
        const auto txn_ratio_prefix = "吞吐不衰减：首段中位数 %llu txn/s → "
                                      "尾段 %llu txn/s = %.2f（判据 ≥ 0.70，"
                                      "%zu 个窗口）";
        if (d.verdict == soak_verdict::Verdict::pass) {
            std::snprintf(buf, sizeof(buf), txn_ratio_prefix,
                          static_cast<unsigned long long>(h),
                          static_cast<unsigned long long>(t), ratio, tps.size());
            verdict(true, buf);
        } else if (d.verdict == soak_verdict::Verdict::warn) {
            // 判据不成立，但证据指向被测对象之外：不计失败，但必须露出来。
            std::snprintf(buf, sizeof(buf),
                          "吞吐不可比：首段 %llu → 尾段 %llu txn/s = %.2f，"
                          "但尾段 CPU 供给从 %.2f 核降到 %.2f 核，其中他人进程 "
                          "%+.2f 核、宿主 steal %+.2f 核、限流 %.0f → %.0f "
                          "ms/窗口——降的是机器，不是引擎，本次不判失败",
                          static_cast<unsigned long long>(h),
                          static_cast<unsigned long long>(t), ratio,
                          sh.cpu_core, st.cpu_core,
                          st.other_core - sh.other_core,
                          st.steal_core - sh.steal_core, sh.throttle_ms,
                          st.throttle_ms);
            warning(buf);
        } else {
            // 失败：按证据选原因，再拼上吞吐那条老文案。
            std::string why;
            if (d.reason == soak_verdict::Reason::engine_slower) {
                why = "；CPU 供给未减少（" + fmt_core(sh.cpu_core) + " → " +
                      fmt_core(st.cpu_core) +
                      " 核）→ 引擎变慢（含引擎自己的 I/O 阻塞）";
            } else {
#if defined(_WIN32)
                // Windows 没有主机侧指标：能说的是「CPU 少了」，不能说的是
                // 「没人占用」——那句话需要 /proc/stat 才能成立。
                why = "；CPU 供给从 " + fmt_core(sh.cpu_core) + " 降到 " +
                      fmt_core(st.cpu_core) +
                      " 核，但本平台没有主机侧指标，无法区分机器与引擎";
#else
                why = "；CPU 少了 " + fmt_core(sh.cpu_core - st.cpu_core) +
                      " 核却只被他人/steal 解释掉 " +
                      fmt_core(soak_verdict::explained_loss(ev)) +
                      " 核 → 不是「机器慢」能解释的";
#endif
            }
            char head[384];
            std::snprintf(head, sizeof(head), txn_ratio_prefix,
                          static_cast<unsigned long long>(h),
                          static_cast<unsigned long long>(t), ratio, tps.size());
            std::snprintf(buf, sizeof(buf), "%s%s", head, why.c_str());
            verdict(false, buf);
        }
    } else {
        std::printf("[SKIP] 吞吐判据：窗口太少（%zu），不足以比较首尾\n",
                    tps.size());
    }

    // ---- 句柄 / 内存 ----------------------------------------------------
    std::vector<uint64_t> handles, priv;
    for (size_t i = 2; i < r.samples.size(); ++i) {
        handles.push_back(r.samples[i].handles);
        priv.push_back(r.samples[i].private_bytes);
    }
    if (handles.size() >= 4) {
        const uint64_t hmin = *std::min_element(handles.begin(), handles.end());
        const uint64_t hmax = *std::max_element(handles.begin(), handles.end());
        const size_t third = handles.size() / 3;
        const uint64_t hhead = median(std::vector<uint64_t>(
            handles.begin(), handles.begin() + third));
        const uint64_t htail = median(std::vector<uint64_t>(
            handles.end() - third, handles.end()));
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "句柄稳定：范围 [%llu, %llu] 跨度 %llu（判据 ≤ %llu），"
                      "首/尾中位数 %llu → %llu（判据 +8 以内）",
                      static_cast<unsigned long long>(hmin),
                      static_cast<unsigned long long>(hmax),
                      static_cast<unsigned long long>(hmax - hmin),
                      static_cast<unsigned long long>(kHandleSpan),
                      static_cast<unsigned long long>(hhead),
                      static_cast<unsigned long long>(htail));
        verdict((hmax - hmin) <= kHandleSpan && htail <= hhead + 8, buf);

        const uint64_t phead = median(std::vector<uint64_t>(
            priv.begin(), priv.begin() + third));
        const uint64_t ptail = median(std::vector<uint64_t>(
            priv.end() - third, priv.end()));
        std::snprintf(buf, sizeof(buf),
                      "内存稳定：私有字节首/尾中位数 %.1f MB → %.1f MB"
                      "（判据 +%llu MiB 以内%s）",
                      static_cast<double>(phead) / 1048576.0,
                      static_cast<double>(ptail) / 1048576.0,
                      static_cast<unsigned long long>(kMemoryBudget >> 20),
                      kMemoryBudget > 32ull * 1024 * 1024 ? "，ASan 隔离区预算"
                                                          : "");
        verdict(ptail <= phead + kMemoryBudget, buf);
    }

    // ---- 磁盘有界 = 回收真的在跑 ---------------------------------------
    //
    // 「删过段」是回收**确实执行过**的直接证据，但它需要日志长到能整段回收：
    // 短跑（CI 的 20 秒）或很慢的构建（ASan）可能只产生 2–3 段，此时
    // 「一段都没删」是正确的保留行为，不是缺陷。所以判据是二选一：
    //   段数有界（说明没失控）且（删过段 或 段本来就少）。
    {
        const bool deleted_or_small = r.segments_deleted > 0 || r.peak_segments <= 4;
        char buf[320];
        std::snprintf(buf, sizeof(buf),
                      "磁盘有界：峰值段数 %llu（判据 ≤ 32）、峰值 WAL %.2f MB"
                      "（判据 ≤ 8 MB）、已删段 %llu（>0 或段数 ≤4 时免判）",
                      static_cast<unsigned long long>(r.peak_segments),
                      static_cast<double>(r.peak_wal_bytes) / 1048576.0,
                      static_cast<unsigned long long>(r.segments_deleted));
        verdict(r.peak_segments <= 32 && r.peak_wal_bytes <= 8ull * 1024 * 1024 &&
                    deleted_or_small,
                buf);
    }

    // ---- 复制 ----------------------------------------------------------
    {
        char buf[320];
        std::snprintf(buf, sizeof(buf),
                      "复制连续：发出 %llu 条，LSN [%llu, %llu]，dense=%d，"
                      "confirmed=%llu == durable=%llu",
                      static_cast<unsigned long long>(r.shipped),
                      static_cast<unsigned long long>(r.ship_first),
                      static_cast<unsigned long long>(r.ship_last),
                      r.ship_dense ? 1 : 0,
                      static_cast<unsigned long long>(r.confirmed),
                      static_cast<unsigned long long>(r.durable));
        verdict(r.ship_dense && r.shipped > 0 && r.confirmed == r.durable, buf);
    }

    // ---- 收尾干净 ------------------------------------------------------
    verdict(r.att_size == 0 && r.lock_count == 0,
            "收尾干净：ActiveTransactionTable=" + std::to_string(r.att_size) +
                "（应 0），持锁数=" + std::to_string(r.lock_count) + "（应 0）");

    // ---- 重启恢复 ------------------------------------------------------
    {
        char buf[320];
        std::snprintf(buf, sizeof(buf),
                      "重启一致：used_checkpoint=%d，undo_aborted=%llu（应 0），"
                      "redo applied=%llu / scanned=%llu（应 > 0）",
                      r.used_checkpoint ? 1 : 0,
                      static_cast<unsigned long long>(r.undo_txns),
                      static_cast<unsigned long long>(r.redo_applied),
                      static_cast<unsigned long long>(r.redo_scanned));
        verdict(r.used_checkpoint && r.undo_txns == 0 && r.redo_applied > 0, buf);

        std::snprintf(buf, sizeof(buf),
                      "恢复后页内容 == 影子模型：比对 %llu 槽，不符 %llu",
                      static_cast<unsigned long long>(r.last_page_checks),
                      static_cast<unsigned long long>(r.last_page_bad));
        verdict(r.last_page_bad == 0 && r.last_page_checks > 0, buf);

        std::snprintf(buf, sizeof(buf),
                      "恢复结果已持久：页文件比对 %llu 槽，不符 %llu",
                      static_cast<unsigned long long>(r.disk_checks),
                      static_cast<unsigned long long>(r.disk_bad));
        verdict(r.disk_bad == 0 && r.disk_checks > 0, buf);
    }

    if (g_warnings > 0) {
        std::printf("\nRESULT: %s（%d 项告警：判据在被测对象之外失效，详见上方 WARN）\n",
                    g_failures == 0 ? "PASS" : "FAIL", g_warnings);
    } else {
        std::printf("\nRESULT: %s\n", g_failures == 0 ? "PASS" : "FAIL");
    }
    return g_failures == 0 ? 0 : 1;
}
