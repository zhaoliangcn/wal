// flush_coordinator.cpp - group commit writer thread: drain / sort / write / fsync / wake
#include "wal/flush_coordinator.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iterator>
#include <stdexcept>
#include <thread>
#include <utility>

#include "wal/segment_manager.h"

namespace wal {

FlushCoordinator::FlushCoordinator(SegmentManager& segments)
    : segments_(segments) {}

FlushCoordinator::~FlushCoordinator() {
    stop_and_join();
}

Status FlushCoordinator::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) return Status::Ok();
    // 与 segments_.file_end_lsn() 对齐。file_end_lsn 之前的所有记录都已
    // fsync 过（它们挺过了一次重启），因此 durable_lsn 必须从它起步。
    //
    // 若从 0 起步：flush(已持久化的 lsn) 会永久阻塞——durable_lsn_ 只能由
    // 写线程推进，而重启后没有新记录要写，它永远到不了目标值。
    const Lsn on_disk = segments_.file_end_lsn();
    durable_lsn_.store(on_disk, std::memory_order_release);
    // 下一条待写入记录的 LSN。kNullLsn 表示空文件，此时从 1 开始。
    next_expected_lsn_ = (on_disk == kNullLsn) ? 1 : on_disk + 1;
    // 写线程异常停止后，ring 里可能残留「已 push、未 drain」的条目。它们的
    // LSN 高于 file_end_lsn，而重启后分配器从 file_end_lsn + 1 重新发号——
    // 两边必然撞号，且 std::sort 不稳定意味着哪条被写盘不确定。这些条目
    // 从未持久化（durable 水位没到它们），诚实做法是丢弃并让对应 flush()
    // 报错（见 wait_durable 的停机语义）。只清 pending_ 不清 ring 是不够的。
    {
        std::vector<PendingEntry> discard;
        drain_all(discard);
    }
    error_lsn_.store(kMaxLsn, std::memory_order_release);
    error_msg_.clear();
    has_pending_ = false;
    retry_batch_.clear();
    pending_.clear();
    gap_spins_ = 0;
    gap_wakeup_.store(false, std::memory_order_relaxed);
    running_ = true;
    writer_thread_ = std::thread([this] { writer_loop(); });
    return Status::Ok();
}

bool FlushCoordinator::try_push(size_t stripe_idx, Lsn lsn,
                                const std::vector<std::byte>& data) {
    if (stripe_idx >= kStripeCount) return false;
    const bool ok = stripes_[stripe_idx].try_push(lsn, data);
    // 唤醒可能正在等待空洞被填平的写线程：它 sleep 期间不持有 mutex_，
    // 靠这个标志 + 自身的短睡复查来避免漏掉通知。
    if (ok) gap_wakeup_.store(true, std::memory_order_release);
    return ok;
}

void FlushCoordinator::notify_pending() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        has_pending_ = true;
    }
    writer_cv_.notify_one();
}

Status FlushCoordinator::wait_durable(Lsn target) {
    std::unique_lock<std::mutex> lock(mutex_);
    // wait predicate: durable / error / shutdown (guards spurious wakeup)
    waiter_cv_.wait(lock, [&] {
        return durable_lsn_.load(std::memory_order_acquire) >= target ||
               error_lsn_.load(std::memory_order_acquire) != kMaxLsn ||
               !running_;
    });
    // **顺序必须是「先看 durable、再看 error」。**
    //
    // error_lsn_ 是「毒化」标记，一旦置位，所有等待者都会被唤醒。但一个
    // 已经 durable 的目标与这个错误无关：写线程常常先把前一批成功 fsync
    //（durable 已推进），下一批才失败。旧实现先查 error、后查 durable，
    // 会把「已经持久化的提交」报成 flush 失败，调用方因此认为 commit 失败，
    // 而数据其实早已落盘——多报错误和少报一样是错误。
    const Lsn durable = durable_lsn_.load(std::memory_order_acquire);
    if (durable >= target) return Status::Ok();
    if (error_lsn_.load(std::memory_order_acquire) != kMaxLsn) {
        return Status::Err(error_msg_);
    }
    // 谓词里的 !running_ 只是为了让等待者**醒来**，不是让它**成功**。
    // 写线程干净停机（无错误，如 stop_and_join）时目标可能从未持久化，
    // 此时必须报错——返回 Ok 等于对从未落盘的数据承诺了持久化。
    if (durable < target) {
        return Status::Err("writer stopped before lsn " +
                           std::to_string(target) +
                           " became durable (durable_lsn=" +
                           std::to_string(durable) + ")");
    }
    return Status::Ok();
}

void FlushCoordinator::report_error(const std::string& msg, Lsn lsn) {
    std::lock_guard<std::mutex> lock(mutex_);
    // 发布顺序：先在锁内写好 error_msg_，再 release-store error_lsn_。
    // 若反序，等待者可能看到 error_lsn_ 已生效但 error_msg_ 仍是旧值/空串，
    // 丢失错误详情。
    error_msg_ = msg;
    error_lsn_.store(lsn, std::memory_order_release);
    waiter_cv_.notify_all();
}

std::string FlushCoordinator::error_message() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return error_msg_;
}

void FlushCoordinator::drain_all(std::vector<PendingEntry>& out) {
    for (auto& stripe : stripes_) {
        stripe.drain(out);
    }
}

void FlushCoordinator::writer_loop() {
    // FAULT_POINT 会在写入路径上抛异常。若不捕获，异常逃出线程函数会触发
    // std::terminate（0xC0000409），整个进程立即死亡——那就不是「模拟崩溃」
    // 而是「真的崩溃」，测试无法在崩溃后检查磁盘状态。
    // 捕获后停机：写线程不再推进，durable_lsn_ 冻结，已写入的字节留在
    // 页缓存/文件里（这正是真实崩溃时的状态），随后由测试重新 open 验证恢复。
    try {
        writer_loop_body();
    } catch (const std::exception&) {
        // 模拟崩溃：写线程就此终止。必须同时（a）置 running_=false 让
        // wait_durable 的等待者立即返回，（b）置错误标志让 flush() 明确
        // 报错而非误报成功——已写入但未 fsync 的记录不应被当作已持久化。
        std::lock_guard<std::mutex> lock(mutex_);
        running_ = false;
        error_msg_ = "wal writer aborted by fault injection";
        error_lsn_.store(next_expected_lsn_, std::memory_order_release);
        waiter_cv_.notify_all();
    }
}

void FlushCoordinator::writer_loop_body() {
    while (true) {
        bool shutting_down = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            // 有新条目、上轮写失败待重试、或要求退出时醒来。
            // retry_batch_ 参与谓词是必须的：写失败后若无人再触发 notify，
            // 重试永远不会开始，所有 flush() 等待者随之永久阻塞。
            writer_cv_.wait(lock, [&] {
                return has_pending_ || !retry_batch_.empty() || !running_;
            });
            shutting_down = !running_;
            if (!shutting_down) has_pending_ = false;
        }

        // 1. 收集：上轮失败的重试条目 + 各 stripe 新发布的条目
        if (!retry_batch_.empty()) {
            pending_.insert(pending_.end(),
                            std::make_move_iterator(retry_batch_.begin()),
                            std::make_move_iterator(retry_batch_.end()));
            retry_batch_.clear();
        }
        drain_all(pending_);

        if (pending_.empty()) {
            if (shutting_down) {
                waiter_cv_.notify_all();  // 唤醒仍在等待的 flush 调用方
                return;
            }
            continue;
        }

        // 2. 按 LSN 排序
        std::sort(pending_.begin(), pending_.end(),
                  [](const PendingEntry& a, const PendingEntry& b) {
                      return a.lsn < b.lsn;
                  });

        // 3. 只写入从 next_expected_lsn_ 开始的「连续前缀」。
        //
        //    drain() 遇未发布槽位即 break，会在 stripe 内留下空洞：LSN 6 可能
        //    已发布而 LSN 5 尚未发布。若此时把 6 写进段文件，之后再写 5 就
        //    破坏了「段文件内 LSN 严格递增」这一恢复所依赖的不变量。
        //    LSN 由 fetch_add 连续分配，且 append() 会自旋重试直到 push 成功，
        //    因此每个已分配 LSN 最终都会出现，连续前缀一定能被完整取出。
        size_t run = 0;
        while (run < pending_.size() &&
               pending_[run].lsn == next_expected_lsn_ + run) {
            ++run;
        }

        if (run == 0) {
            // 空洞尚未被填平。等待期间不能持有 mutex_（否则生产者无法推进
            // try_push），用「生产者置位 gap_wakeup_ + 写线程短睡复查」握手。
            if (shutting_down) {
                // 关停不再等空洞：等待它的生产者可能永远不来（分配了 LSN
                // 却在 push 前死掉）。这些条目从未持久化，丢弃后由
                // wait_durable 对相应 flush() 报错——关停路径的诚实语义。
                // 不丢弃的话，关停会在下面的自旋里花掉 kMaxGapSpins × 500µs。
                pending_.clear();
                waiter_cv_.notify_all();
                return;
            }
            if (++gap_spins_ > kMaxGapSpins) {
                // 生产者保证最终会 push 成功，走到这里说明不变量已被破坏
                // （LSN 永久丢失）。此时段文件即将出现 LSN 空洞，
                // durable_lsn 的「连续已落盘前缀」语义随之失效——继续跑
                // 只会用错误的水位让 flush() 误报成功。按 fail-stop 处理
                // （文档 13.2 的结论）：停写线程，所有等待者立即拿到错误，
                // 引擎视为不可用，直到重新 open()/recover()。
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    running_ = false;
                    error_msg_ =
                        "LSN gap: expected lsn " +
                        std::to_string(next_expected_lsn_) +
                        ", smallest pending " +
                        std::to_string(pending_.front().lsn) +
                        " — writer stopped (fail-stop)";
                    error_lsn_.store(pending_.front().lsn,
                                     std::memory_order_release);
                    waiter_cv_.notify_all();
                }
                return;
            }
            // 生产者 push 成功会置位 gap_wakeup_，据此提前结束 sleep
            gap_wakeup_.store(false, std::memory_order_relaxed);
            for (int i = 0; i < 10 && !gap_wakeup_.load(std::memory_order_acquire);
                 ++i) {
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
            continue;
        }
        gap_spins_ = 0;

        // 4. 顺序写入段文件。首条失败即中止本批：write_off_ 只在成功时
        //    推进，未写入的后缀留在 pending_ 中，下轮从断点续写。
        size_t appended = 0;
        for (; appended < run; ++appended) {
            const PendingEntry& e = pending_[appended];
            // e.data 是完整序列化的记录（header + body）
            WalRecord rec;
            std::memcpy(&rec.header, e.data.data(), sizeof(rec.header));
            rec.body.assign(e.data.begin() + sizeof(rec.header), e.data.end());
            if (!segments_.append(rec).ok()) break;
        }
        const bool append_failed = appended < run;
        const Lsn written_max =
            appended > 0 ? pending_[appended - 1].lsn : kNullLsn;
        pending_.erase(pending_.begin(), pending_.begin() + appended);

        // 5. 一次 fsync
        const Status st = segments_.sync();
        const bool sync_failed = appended > 0 && !st.ok();

        // 已成功 append 的前缀，其字节已进入文件。无论 fsync 成败都推进
        // next_expected_lsn_：绝不能重写这些 LSN（会写入重复记录）。
        // fsync 失败时这些记录处于「未知是否持久化」状态，诚实做法是上报
        // 错误让上层决定，而非猜测。重启后恢复扫描要么看到它们（正常），
        // 要么当作 torn 尾部截断，两种情况都不会产生空洞或重复。
        if (appended > 0) next_expected_lsn_ = written_max + 1;

        if (append_failed || sync_failed) {
            // append 失败时，pending_ 里剩下的第一条就是**没写进去**的那条。
            // 旧实现取 `written_max`（最后一条**写成功**的 LSN）当失败点，
            // 把错误归因到一条其实已经落盘（至少已写入）的记录上，报错
            // 信息与事实相反。sync 失败则整批未确认，归属 written_max。
            const Lsn first_failed =
                append_failed && !pending_.empty() ? pending_.front().lsn
                                                   : written_max;
            report_error(sync_failed
                             ? ("fsync failed after lsn " +
                                std::to_string(written_max))
                             : ("write failed at lsn " +
                                std::to_string(first_failed)),
                         first_failed);
            if (shutting_down) {
                // 关停 + 持续写失败（如磁盘写满）：不再重试。继续重试会让
                // writer_cv_ 的谓词（!running_）立即醒来、失败、再醒来……
                // stop_and_join 的 join 永不返回，析构随之挂死。未持久化的
                // 条目丢弃后由 wait_durable 对相应 flush() 报错。
                pending_.clear();
                waiter_cv_.notify_all();
                return;
            }
            // 关键：仍有未写入条目时必须再唤醒自己，否则下一轮
            // writer_cv_.wait(...) 会挂死。
            if (!pending_.empty()) {
                std::lock_guard<std::mutex> lock(mutex_);
                has_pending_ = true;
                writer_cv_.notify_one();
            }
            continue;
        }

        // 6. 推进 durable_lsn，清除错误标志并唤醒所有等待者
        durable_lsn_.store(written_max, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (error_lsn_.load(std::memory_order_relaxed) != kMaxLsn) {
                error_msg_.clear();
                error_lsn_.store(kMaxLsn, std::memory_order_release);
            }
        }
        waiter_cv_.notify_all();

            if (shutting_down) return;
    }
}
void FlushCoordinator::stop_and_join() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_ && !writer_thread_.joinable()) return;
        running_ = false;
    }
    writer_cv_.notify_all();
    if (writer_thread_.joinable()) {
        writer_thread_.join();
    }
}

}  // namespace wal
