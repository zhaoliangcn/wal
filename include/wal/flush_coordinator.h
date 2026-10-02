#pragma once
// flush_coordinator.h —— 组提交：收集各 stripe 条目 → 按 LSN 排序 → 写段 → fsync → 唤醒等待者
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "wal/lsn.h"
#include "wal/result.h"
#include "wal/wal_ring_buffer.h"

namespace wal {

class SegmentManager;

// stripe 数量与容量（各 2 的幂）
constexpr size_t kStripeCount = 4;
constexpr size_t kRingCapacity = 1024;

class FlushCoordinator {
public:
    FlushCoordinator(SegmentManager& segments);
    ~FlushCoordinator();

    Status start();

    // 生产者入口：写入某个 stripe（stripes_ 由 WalEngine 按 thread id 选择后转发）
    bool try_push(size_t stripe_idx, Lsn lsn, const std::vector<std::byte>& data);

    // 生产者推入条目后调用：标记有 pending 并唤醒写线程
    void notify_pending();

    // 等待 durable_lsn_ >= target（组提交等待者）。
    // 写失败时以错误返回，不会永久阻塞。
    Status wait_durable(Lsn target);

    Lsn durable_lsn() const noexcept {
        return durable_lsn_.load(std::memory_order_acquire);
    }

    // 写线程是否仍在运行。append() 的背压自旋必须据此退出：
    // 写线程一旦停止（如故障注入触发），ring 不会再被排空，
    // 无条件自旋会永久挂死调用方。
    bool running() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return running_;
    }

    // 写/fsync 失败时记录首个失败 LSN（kMaxLsn 表示无错误）
    Lsn error_lsn() const noexcept {
        return error_lsn_.load(std::memory_order_acquire);
    }
    std::string error_message() const;

    WalRingBuffer<kRingCapacity>& stripe(size_t i) { return stripes_[i]; }

    // 停止写线程并 join（recover 前 / 析构时调用）；可安全重复调用
    void stop_and_join();

private:
    void writer_loop();
    void writer_loop_body();
    // 收集 stripe 中已发布的条目；写线程独占调用
    void drain_all(std::vector<PendingEntry>& out);
    // 向所有 flush() 等待者上报持久化错误（error_msg_ 须已写好）
    void report_error(const std::string& msg, Lsn lsn);

    // 上轮写失败、需重新写入的条目（仅写线程访问，无需加锁）
    std::vector<PendingEntry> retry_batch_;

    SegmentManager& segments_;
    std::array<WalRingBuffer<kRingCapacity>, kStripeCount> stripes_{};

    // 已从 ring 取出、但尚未写入段文件的条目。drain() 会释放槽位，因此
    // 这些条目必须由本成员持有，不能随 writer_loop 的局部 batch 一起丢弃。
    std::vector<PendingEntry> pending_;

    // 段文件中下一条待写入记录的 LSN。LSN 由 fetch_add 连续分配且每个已分配
    // LSN 最终都会被 push，故「从 next_expected_lsn_ 开始的连续前缀」总是
    // 可以被完整取出。drain() 遇未发布槽位即 break，会在 stripe 内留下空洞
    // （LSN 6 已发布而 LSN 5 未发布），因此只能写入连续前缀，剩余条目留在
    // pending_ 中等待空洞被填平——这是保证段文件内 LSN 严格递增的关键。
    Lsn next_expected_lsn_{1};
    // 等待空洞被填平的自旋上限：超过则说明有不变量被破坏（LSN 永久丢失），
    // 此时显式报错，而非让所有 flush() 永久挂死
    unsigned gap_spins_{0};
    static constexpr unsigned kMaxGapSpins = 100000000;

    alignas(64) std::atomic<Lsn> durable_lsn_{0};
    // 持久化失败标志：非 kMaxLsn 表示该 LSN 起的批次写失败
    alignas(64) std::atomic<Lsn> error_lsn_{kMaxLsn};
    std::string error_msg_;  // 仅写线程写，读方经 error_message() 加锁拷贝

    mutable std::mutex mutex_;  // error_message() const 也需加锁
    std::condition_variable writer_cv_;
    std::condition_variable waiter_cv_;
    bool has_pending_{false};
    bool running_{false};
    std::thread writer_thread_;

    // 写线程等待空洞被填平期间的唤醒标志。写线程等待时不能持有 mutex_
    // （否则生产者无法推进 try_push），故用「置位 + notify_one」的握手：
    // 生产者 push 成功后置位，写线程在短 sleep 后复查。
    std::atomic<bool> gap_wakeup_{false};
};

}  // namespace wal
