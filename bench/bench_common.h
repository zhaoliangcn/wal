#pragma once
// bench_common.h —— 基准测试的公共设施（计时 / 分位数 / 确定性随机 / 输出）
//
// 基准与测试的分工：测试断言正确性，基准只测量。因此这里没有 CHECK，
// 只有一条硬约束——**测量过程中出现任何错误都必须立刻中止并报错**。
// 把一次失败的工作负载静默算成一个「很快」的样本，是基准最容易犯的错：
// 失败路径往往比成功路径短路得多，混进样本会让数字看起来更好。
//
// 口径（解读数字前请先读）：
//   · 所有延迟都是**墙钟**，不是 CPU 时间——基准测的是「调用方等了多久」。
//   · 分位数用 nearest-rank，不做线性插值：样本量小时插值会给出一个
//     谁也没测到过的值。
//   · 随机数用固定种子的 xorshift64*，不用 std::mt19937_64：后者的
//     分布实现在不同标准库之间不保证一致，跨平台数字就不可复现了。
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace walbench {

using Clock = std::chrono::steady_clock;

inline double us_between(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::micro>(b - a).count();
}

inline double ms_between(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

inline double sec_between(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double>(b - a).count();
}

// 样本集：保存每次提交的耗时（微秒）。
class Samples {
public:
    void reserve(size_t n) { v_.reserve(n); }
    void add(double us) { v_.push_back(us); }
    size_t size() const { return v_.size(); }
    bool empty() const { return v_.empty(); }

    // nearest-rank 分位（q ∈ [0,1]）。q=0.5 → 中位数，q=0.99 → P99。
    double pct(double q) const {
        if (v_.empty()) return 0.0;
        std::vector<double> s = v_;
        std::sort(s.begin(), s.end());
        double rank = std::ceil(q * static_cast<double>(s.size()));
        size_t idx = rank < 1.0 ? 1 : static_cast<size_t>(rank);
        if (idx > s.size()) idx = s.size();
        return s[idx - 1];
    }

    double mean() const {
        if (v_.empty()) return 0.0;
        double sum = 0.0;
        for (double x : v_) sum += x;
        return sum / static_cast<double>(v_.size());
    }

    double max() const {
        if (v_.empty()) return 0.0;
        return *std::max_element(v_.begin(), v_.end());
    }

private:
    std::vector<double> v_;
};

// 确定性随机源：xorshift64*（维基百科版本，64 位状态、乘性输出）。
class Rng {
public:
    explicit Rng(uint64_t seed)
        : s_(seed != 0 ? seed : 0x9E3779B97F4A7C15ull) {}

    uint64_t next() {
        uint64_t x = s_;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        s_ = x;
        return x * 0x2545F4914F6CDD1Dull;
    }

    size_t below(size_t n) {
        return n == 0 ? 0 : static_cast<size_t>(next() % n);
    }

private:
    uint64_t s_;
};

// ---- 采样的时间预算 -----------------------------------------------------
//
// 至少采 min_samples 个样本（否则分位数没有意义），此后到点就停。
// budget_ms == 0 表示不设上限（跑满调用方给的样本数）。
constexpr size_t kMinSamples = 32;

inline Clock::time_point deadline_after(size_t budget_ms) {
    if (budget_ms == 0) return Clock::time_point::max();
    return Clock::now() + std::chrono::milliseconds(budget_ms);
}

inline bool over_budget(Clock::time_point deadline, size_t samples) {
    return samples >= kMinSamples && Clock::now() >= deadline;
}

// 中位数。用于把「同一配置跑多轮」的结果压成一个数——比均值更抗离群值，
// 而基准的离群值往往来自外部干扰（杀毒扫描、后台拷贝），不是被测代码。
inline double median(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    return (n % 2 == 1) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

inline double spread_pct(const std::vector<double>& v) {
    if (v.size() < 2) return 0.0;
    const auto mm = std::minmax_element(v.begin(), v.end());
    const double med = median(v);
    if (med <= 0.0) return 0.0;
    return 100.0 * (*mm.second - *mm.first) / med;
}

// ---- 输出 ---------------------------------------------------------------

inline std::string fmt_d(double v, int prec = 1) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", prec, v);
    return std::string(buf);
}

inline std::string fmt_u(uint64_t v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(v));
    return std::string(buf);
}

// 字节数 → "12.3 MB"（十进制 MB，与磁盘厂商口径一致）
inline std::string fmt_size(uint64_t bytes) {
    const double mb = static_cast<double>(bytes) / (1000.0 * 1000.0);
    if (mb >= 1.0) return fmt_d(mb, 1) + " MB";
    return fmt_d(static_cast<double>(bytes) / 1000.0, 1) + " kB";
}

// 极简定宽表格：ASCII 表头，数字左对齐。用于把多组参数并列比较。
inline void print_table(const std::vector<std::string>& header,
                        const std::vector<std::vector<std::string>>& rows) {
    std::vector<size_t> w(header.size());
    for (size_t i = 0; i < header.size(); ++i) w[i] = header[i].size();
    for (const auto& r : rows) {
        for (size_t i = 0; i < r.size() && i < w.size(); ++i) {
            if (r[i].size() > w[i]) w[i] = r[i].size();
        }
    }
    auto put = [&](const std::vector<std::string>& cells) {
        for (size_t i = 0; i < cells.size() && i < w.size(); ++i) {
            std::printf("%-*s", static_cast<int>(w[i]), cells[i].c_str());
            if (i + 1 < cells.size()) std::printf("  ");
        }
        std::printf("\n");
    };
    put(header);
    std::string sep;
    for (size_t i = 0; i < w.size(); ++i) {
        sep.append(w[i], '-');
        if (i + 1 < w.size()) sep.append("  ");
    }
    std::printf("%s\n", sep.c_str());
    for (const auto& r : rows) put(r);
}

// ---- 环境描述 -----------------------------------------------------------

inline std::string compiler_name() {
#if defined(_MSC_VER) && !defined(__clang__)
    return "MSVC " + fmt_u(static_cast<uint64_t>(_MSC_VER));
#elif defined(__clang__)
    std::string v = __clang_version__;
    return "clang " + v;
#elif defined(__GNUC__)
    return "gcc " + fmt_u(static_cast<uint64_t>(__GNUC__)) + "." +
           fmt_u(static_cast<uint64_t>(__GNUC_MINOR__));
#else
    return "unknown compiler";
#endif
}

inline std::string build_kind() {
#ifdef NDEBUG
    return "Release";
#else
    return "Debug";
#endif
}

// 打印一行环境信息。**绝对数字只对这台机器有意义**，所以每次运行都先
// 自报环境；文档里的基线必须连同环境一起引用。
inline void print_environment(const std::string& data_dir) {
    std::printf("compiler : %s (%s)\n", compiler_name().c_str(),
                build_kind().c_str());
    std::printf("cpu      : %u hardware threads\n",
                std::thread::hardware_concurrency());
    std::printf("data dir : %s\n", data_dir.c_str());
#if defined(_WIN32)
    std::printf("platform : Windows\n");
#else
    std::printf("platform : POSIX\n");
#endif
}

}  // namespace walbench
