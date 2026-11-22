// soak_verdict.h —— soak 吞吐判据的**归因**逻辑
//
// 判据要回答的不是「吞吐掉没掉」（那是分子），而是「掉的是引擎还是机器」。
// 这两件事混在同一个比值里，只能靠供给量证据把它们分开：证据从哪来见
// tests/soak_test.cpp 文件头 C，口径见 docs/design-c++17.md §10.7。
//
// 这里刻意只放纯计算：不碰 /proc、不起线程、不看时钟。判据的正确性必须
// 能在一张表里穷举（tests/soak_verdict_test.cpp），而不是靠跑 20 秒压测去碰。
#pragma once

#include <cstddef>

namespace soak_verdict {

// 首段/尾段稳态窗口的供给量**中位数**。
//   *_core  「窗口内平均占用几个核」，1.0 = 一个满核
//   *_ms    窗口内的累计毫秒
struct Supply {
    double cpu_core{0.0};     // 本进程 user+sys
    double other_core{0.0};   // 他人进程（已剔除 steal，否则与下一项重复计数）
    double steal_core{0.0};   // 宿主（虚拟化层）抢走
    double throttle_ms{0.0};  // cgroup v2 限流时长
    double iowait_core{0.0};  // 全机 iowait——**只用于展示，不参与归因**
};

struct Evidence {
    double tps_ratio{0.0};  // 尾段吞吐中位数 / 首段中位数
    Supply head;            // 首段
    Supply tail;            // 尾段
    std::size_t windows{0}; // 参与比较的窗口数（仅供输出）
};

enum class Verdict { pass, warn, fail };

// 失败/降级的理由。文案由调用方按它选，判据本身不带字符串。
enum class Reason {
    none,
    cpu_taken_elsewhere,    // 尾段 CPU 被他人进程/steal/配额拿走 → 机器慢了
    engine_slower,          // CPU 没少，吞吐却掉了 → 引擎（含它自己的 I/O 阻塞）
    cpu_lost_unexplained,   // CPU 少了，但没人占用 → 不是「机器慢」能解释的
};

struct Decision {
    Verdict verdict{Verdict::pass};
    Reason reason{Reason::none};
};

// 阈值集中在此。**改任何一个数都必须同时改 soak_verdict_test 里对应的表项**，
// 否则这次调整就没有被任何东西锁住。
constexpr double kPassRatio = 0.70;   // 吞吐比 ≥ 此值直接通过
constexpr double kCpuShortRatio = 0.85;  // 尾段 CPU < 首段 85% 才算「CPU 少了」
constexpr double kLossExplained = 0.80;  // 损失要被解释到这个比例才算「机器拿走」
constexpr double kThrottleMsPerWindow = 50.0;  // 单窗口限流增量超此值算被配额按住

inline bool cpu_short(const Evidence& e) {
    return e.head.cpu_core > 0.0 &&
           e.tail.cpu_core < kCpuShortRatio * e.head.cpu_core;
}

// 尾段相对首段，被别人拿走的核数（他人进程 + 宿主 steal）。
// 只算增量、负数按 0：供给变多是「机器更快」，不能拿来抵账。
inline double explained_loss(const Evidence& e) {
    const double sum = (e.tail.other_core - e.head.other_core) +
                       (e.tail.steal_core - e.head.steal_core);
    return sum > 0.0 ? sum : 0.0;
}

inline Decision decide(const Evidence& e) {
    if (e.tps_ratio >= kPassRatio) return {Verdict::pass, Reason::none};

    // 1. CPU 没少：吞吐掉了与供给无关，是引擎自己慢了。这条先判——它是
    //    「分子分子都对不上」的唯一解释，不该被供给量噪声挡住。
    if (!cpu_short(e)) return {Verdict::fail, Reason::engine_slower};

    // 2. CPU 少了，且损失能被「他人进程 / steal / 配额」解释满：降的是机器。
    //    用「守恒」而不是「伴随」——多核机器上 foreign 的抖动本身就有半核，
    //    只要求它涨一点，等于给真回退留了一道后门。
    const double loss = e.head.cpu_core - e.tail.cpu_core;
    const bool throttled =
        e.tail.throttle_ms > e.head.throttle_ms + kThrottleMsPerWindow;
    if (throttled || explained_loss(e) >= kLossExplained * loss) {
        return {Verdict::warn, Reason::cpu_taken_elsewhere};
    }

    // 3. CPU 少了却没人占用：既不是「机器慢」，也不能算通过。
    return {Verdict::fail, Reason::cpu_lost_unexplained};
}

}  // namespace soak_verdict
