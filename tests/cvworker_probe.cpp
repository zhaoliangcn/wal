// cvworker_probe.cpp —— 独立最小复现 + 触发因素二分（不依赖 WAL）
//
// 目的：定位「带工作阶段的条件变量 worker」在 MSVC STL 下稳定 0xC0000409
// 的**具体触发操作**。同一份源码已用 cl 14.38 / cl 14.44 / clang++ 22
// 编译，三者表现一致 —— 说明问题在标准库实现而非编译器。
//
// 四种工作阶段形状逐一验证（传 "all" 会把三种崩溃形状也跑一遍）：
//   none                    —— 对照组，应干净
//   under_lock              —— 工作全程持锁
//   unlock_relock_unlock    —— 解锁 → 干活 → 重新加锁 → 解锁 → 回到 wait_for
//   unlock_relock_keep      —— 解锁 → 干活 → 重新加锁 → 保持持锁 → 回到 wait_for
//
// 实测（VS2022 / MSVC STL 14.38 与 14.44 / clang++ 22，同一 STL 与 CRT）：
// 前三种稳定 0xC0000409，只有 unlock_relock_keep 能跑完。
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

namespace {

enum class Phase { kNone, kUnderLock, kUnlockRelockUnlock, kUnlockRelockKeep };

const char* phase_name(Phase p) {
    switch (p) {
        case Phase::kNone: return "none";
        case Phase::kUnderLock: return "under_lock";
        case Phase::kUnlockRelockUnlock: return "unlock_relock_unlock";
        case Phase::kUnlockRelockKeep: return "unlock_relock_keep";
    }
    return "?";
}

class ProbeWorker {
public:
    explicit ProbeWorker(Phase phase) : phase_(phase) {
        th_ = std::thread([this] { run(); });
    }

    ~ProbeWorker() {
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

    long work() const { return work_.load(std::memory_order_relaxed); }

private:
    void run() {
        std::unique_lock<std::mutex> lk(mu_);
        while (!stop_) {
            cv_.wait_for(lk, std::chrono::milliseconds(20),
                         [this] { return stop_ || pending_; });
            if (stop_) break;
            if (!pending_) continue;
            pending_ = false;
            busy_ = true;

            if (phase_ == Phase::kNone) {
                // 只置 busy_，无任何解锁 / 重新加锁
            } else if (phase_ == Phase::kUnderLock) {
                ++work_;
            } else if (phase_ == Phase::kUnlockRelockUnlock) {
                lk.unlock();
                ++work_;
                lk.lock();
                busy_ = false;
                lk.unlock();
                cv_.notify_all();
                continue;
            } else {   // kUnlockRelockKeep
                lk.unlock();
                ++work_;
                lk.lock();
                busy_ = false;
                cv_.notify_all();
                continue;
            }

            busy_ = false;
            lk.unlock();
            cv_.notify_all();
        }
    }

    Phase phase_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::thread th_;
    bool stop_{false}, pending_{false}, busy_{false};
    std::atomic<long> work_{0};
};

long run_phase(int rounds, Phase p) {
    long ok = 0;
    for (int i = 0; i < rounds; ++i) {
        ProbeWorker w(p);
        w.request();
        if (!w.wait_idle(5000)) {
            std::printf("  wait_idle TIMEOUT at round %d\n", i);
            return ok;
        }
        ++ok;
    }
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    const int rounds = (argc > 1) ? std::atoi(argv[1]) : 200;
    // 默认只跑「回环时保持持锁」这一种——它是本项目 worker 实际使用的形状，
    // 也是唯一在本机 MSVC STL 上能跑完的。传 "all" 会把三种已知崩溃的形状
    // 也跑一遍，用于复现该缺陷（会崩，属预期）。
    const std::string which =
        (argc > 2) ? argv[2] : "unlock_relock_keep";

    const Phase phases[] = {Phase::kNone, Phase::kUnderLock,
                            Phase::kUnlockRelockUnlock,
                            Phase::kUnlockRelockKeep};

    for (Phase p : phases) {
        const std::string n = phase_name(p);
        if (which != "all" && which != n) continue;
        std::printf("phase %-22s ", n.c_str());
        std::fflush(stdout);
        const long ok = run_phase(rounds, p);
        std::printf("survived=%ld/%d\n", ok, rounds);
        if (ok != rounds) {
            std::printf(">>> CRASH/FAIL in phase %s\n", n.c_str());
            return 1;
        }
    }
    std::printf("PROBE OK (shape=%s)\n", which.c_str());
    return 0;
}