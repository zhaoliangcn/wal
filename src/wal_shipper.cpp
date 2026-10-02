// wal_shipper.cpp —— WAL 复制消费者
#include "wal/wal_shipper.h"

#include <algorithm>

namespace wal {

WalShipper::WalShipper(WalEngine& wal, RetentionRegistry& registry,
                       ShipSink sink, Options opts)
    : wal_(wal), registry_(registry), sink_(std::move(sink)), opts_(opts) {
    confirmed_ = opts_.start_after;
}

Status WalShipper::start() {
    if (!sink_) return Status::Err("shipper: sink is empty");
    if (!opts_.manage_registration) {
        std::lock_guard<std::mutex> lock(mutex_);
        started_ = true;
        return Status::Ok();
    }
    // 先注册，再允许推进水位。顺序反了会留下「未注册却已确认」的窗口，
    // 保留策略可能在这段时间里删掉尚未发出的日志。
    const Status st = registry_.register_consumer(WalConsumer::kReplication,
                                                  opts_.name);
    if (!st.ok()) return st;
    std::lock_guard<std::mutex> lock(mutex_);
    started_ = true;
    return Status::Ok();
}

Status WalShipper::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        started_ = false;
    }
    if (!opts_.manage_registration) return Status::Ok();
    // 注销会让该维度变回「未知」，此后保留策略默认拒绝回收 —— 这是正确的：
    // 我们不再保证那些日志已被下游保有。
    return registry_.unregister_consumer(WalConsumer::kReplication);
}

Result<Lsn> WalShipper::pump() {
    Lsn from = kNullLsn;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_) {
            return Result<Lsn>::Err("shipper: start() not called");
        }
        from = confirmed_ == kNullLsn ? 1 : confirmed_ + 1;
    }

    // **上界必须是 durable_lsn()，不是 next_lsn()。**
    // 未落盘的记录发出去并推进水位后，本地一旦崩溃就丢掉了「从库已确认」的
    // 数据 —— 复制协议里最不能容忍的一类不一致，而且不产生任何报错。
    const Lsn durable = wal_.durable_lsn();
    if (durable < from) return Result<Lsn>::Ok(kNullLsn);   // 没有可发的
    Lsn to = std::min<Lsn>(durable, from + static_cast<Lsn>(opts_.max_batch));

    const Result<std::vector<WalRecord>> recs = wal_.scan(from, to + 1);
    if (!recs.ok()) return Result<Lsn>::Err("shipper scan: " + recs.error());

    Lsn new_confirmed = kNullLsn;
    bool rejected = false;
    for (const WalRecord& rec : recs.value()) {
        const Status st = sink_(rec);
        if (!st.ok()) {
            // 水位停在**这条之前**。下一次 pump 从它重来，绝不跳过 ——
            // 跳过会在从库留下永久空洞，而空洞在从库上与正常数据无法区分。
            std::lock_guard<std::mutex> lock(mutex_);
            last_error_ = st.error();
            rejected = true;
            break;
        }
        new_confirmed = rec.header.lsn;
        std::lock_guard<std::mutex> lock(mutex_);
        ++shipped_;
    }

    if (new_confirmed == kNullLsn) {
        // 一条也没推进：要么没读到记录，要么第一条就被拒。
        std::lock_guard<std::mutex> lock(mutex_);
        return Result<Lsn>::Ok(kNullLsn);
    }

    // 先更新本地水位，再报给保留策略。反过来的话，保留策略会拿一个更旧的
    // 水位去算回收点 —— 那只是更保守，不会出错；但先更新本地可以让
    // 「已送达」与「已登记」保持同一次调用内一致。
    {
        std::lock_guard<std::mutex> lock(mutex_);
        confirmed_ = new_confirmed;
        // **只有真的全部送出才清错误。** 部分成功（送出了前 N 条、第 N+1 条被拒）
        // 同样处于「卡住」状态：水位停在 N，而 N+1 之后的数据一条都没发出去。
        // 若此时把 last_error_ 清掉，pump_until 会以为一切正常而继续推进，
        // 卡住的事实就被抹掉了。
        if (!rejected) last_error_.clear();
    }
    if (opts_.manage_registration) {
        // advance 只单调不减；new_confirmed 必然大于上次报的值。
        const Status st =
            registry_.advance(WalConsumer::kReplication, new_confirmed);
        if (!st.ok()) return Result<Lsn>::Err("shipper advance: " + st.error());
    }
    return Result<Lsn>::Ok(new_confirmed);
}

Status WalShipper::pump_until(Lsn target, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (confirmed_ >= target) return Status::Ok();
            if (!last_error_.empty()) {
                return Status::Err("shipper stalled at " +
                                    std::to_string(confirmed_) + ": " +
                                    last_error_);
            }
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return Status::Err("shipper: pump_until timed out before target " +
                               std::to_string(target));
        }
        const Result<Lsn> r = pump();
        if (!r.ok()) return Status::Err(r.error());
        if (r.value() == kNullLsn) {
            return Status::Err("shipper: no progress toward target " +
                               std::to_string(target) +
                               " (nothing durable to ship yet)");
        }
    }
}

Lsn WalShipper::confirmed_lsn() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return confirmed_;
}

uint64_t WalShipper::records_shipped() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return shipped_;
}

std::string WalShipper::last_error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_error_;
}

bool WalShipper::stalled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !last_error_.empty();
}

}  // namespace wal