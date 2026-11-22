// retention.cpp —— WAL 保留策略实现
#include "wal/retention.h"

#include <algorithm>
#include <mutex>

namespace wal {

const char* consumer_name(WalConsumer c) {
    switch (c) {
        case WalConsumer::kReplication: return "replication";
        case WalConsumer::kBackup: return "backup";
    }
    return "?";
}

// ------------------------------------------------------------ RetentionRegistry

Status RetentionRegistry::register_consumer(WalConsumer c, std::string name) {
    if (name.empty()) {
        return Status::Err("register_consumer: name must not be empty");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    Entry e;
    e.name = std::move(name);
    // 重新注册时**不**继承旧水位：新消费者尚未确认任何 LSN。
    // 继承会让一个刚重启的复制端看起来「已经追上了」，从而允许提前删日志。
    entries_[c] = std::move(e);
    return Status::Ok();
}

Status RetentionRegistry::unregister_consumer(WalConsumer c) {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.erase(c);
    return Status::Ok();
}

Status RetentionRegistry::advance(WalConsumer c, Lsn required) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(c);
    if (it == entries_.end()) {
        return Status::Err(std::string("advance: ") + consumer_name(c) +
                           " consumer is not registered");
    }
    // 水位只应单调不减。倒退几乎总是消费者侧出了问题；若静默接受，水位回退
    // 会让截断水位提前，进而删掉消费者仍然需要的日志。
    if (it->second.advanced && required < it->second.required) {
        return Status::Err(std::string("advance: ") + consumer_name(c) +
                           " required lsn went backwards (" +
                           std::to_string(required) + " < " +
                           std::to_string(it->second.required) +
                           ") — refusing to move the watermark back");
    }
    it->second.required = required;
    it->second.advanced = true;
    return Status::Ok();
}

bool RetentionRegistry::has(WalConsumer c) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.find(c) != entries_.end();
}

RetentionRegistry::Entry RetentionRegistry::get(WalConsumer c) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(c);
    return it == entries_.end() ? Entry{} : it->second;
}

void RetentionRegistry::set_allow_unregistered_reclaim(bool allow) {
    std::lock_guard<std::mutex> lock(mutex_);
    allow_unregistered_ = allow;
}

bool RetentionRegistry::allow_unregistered_reclaim() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return allow_unregistered_;
}

// ------------------------------------------------------------------ 水位计算

namespace {

// 四个维度的合取。任一维度说「我还需要到这里」，就不能删到它之后。
// 返回 kNullLsn 表示无法确定（= 什么都不删）。
//
// 四个维度全部来自 registry / 检查点快照，不需要引擎本身——早先的
// WalEngine& 参数从未被读过，留着只会触发 -Wunused-parameter。
Result<Lsn> min_dimensions(const RetentionRegistry& registry,
                           const CheckpointData* last_ckpt,
                           bool include_checkpoint_record) {
    Lsn limit = kNullLsn;
    auto relax = [&limit](Lsn v, const char* why) {
        if (v == kNullLsn) return true;   // 该维度无约束
        if (limit == kNullLsn) {
            limit = v;
            return true;
        }
        if (v < limit) {
            limit = v;
            return true;
        }
        (void)why;
        return true;
    };

    // ---- 维度 1 + 2：检查点 redo 起点、活跃事务 first_lsn
    if (last_ckpt != nullptr) {
        // 检查点的 DPT 为空时，redo 起点就是 CHECKPOINT_BEGIN（见 8.1.2）
        const Lsn dpt_min = compute_redo_start(last_ckpt->dpt);
        const Lsn redo_start = (dpt_min == kNullLsn)
                                   ? last_ckpt->begin_lsn
                                   : std::min(last_ckpt->begin_lsn, dpt_min);
        relax(redo_start, "checkpoint redo start");

        // 检查点记录本身也在 WAL 里。删掉它 recover() 就找不到检查点，
        // 因此它的 LSN 也是硬下界——**与 redo 起点无关**，直觉上容易漏。
        if (include_checkpoint_record) {
            relax(last_ckpt->begin_lsn, "checkpoint record");
        }

        for (const auto& kv : last_ckpt->att) {
            if (!kv.second.finished()) relax(kv.second.first_lsn, "active txn");
        }
    }

    // ---- 维度 3 + 4：外部消费者水位
    //
    // 「未注册」不等于「不需要」。默认（allow_unregistered_reclaim == false）
    // 时，未注册任何外部消费者就直接判定不可回收。
    const bool has_rep = registry.has(WalConsumer::kReplication);
    const bool has_bak = registry.has(WalConsumer::kBackup);
    if (!has_rep && !has_bak) {
        if (!registry.allow_unregistered_reclaim()) {
            return Result<Lsn>::Ok(kNullLsn);
        }
    }
    if (has_rep) {
        const auto e = registry.get(WalConsumer::kReplication);
        if (!e.advanced) {
            // 已注册但还没报过水位：同样视为「未知」，不可回收。
            // 复制刚接上、还没确认任何 LSN 的窗口正是最容易误删的时候。
            return Result<Lsn>::Ok(kNullLsn);
        }
        relax(e.required, "replication");
    }
    if (has_bak) {
        const auto e = registry.get(WalConsumer::kBackup);
        if (!e.advanced) return Result<Lsn>::Ok(kNullLsn);
        relax(e.required, "backup");
    }

    return Result<Lsn>::Ok(limit);
}

}  // namespace

Result<Lsn> compute_reclaim_lsn(WalEngine& wal,
                                 const RetentionRegistry& registry) {
    bool found = false;
    const Result<CheckpointData> ck = find_last_checkpoint(wal, wal.next_lsn(),
                                                          &found);
    if (!ck.ok()) return Result<Lsn>::Err(ck.error());
    return min_dimensions(registry, found ? &ck.value() : nullptr,
                          /*include_checkpoint_record=*/false);
}

Result<Lsn> reclaim_protect_lsn(WalEngine& wal,
                                const RetentionRegistry& registry,
                                const CheckpointData* last_ckpt) {
    // wal 保留在签名里：这是对外 API，调用方的语义是「对哪个引擎算保护
    // 水位」，且将来若有引擎侧维度（如 shipper 的 durable 位置）会用到。
    // 当前四个维度全部来自 registry 与检查点快照，故这里不读取它。
    (void)wal;
    return min_dimensions(registry, last_ckpt,
                          /*include_checkpoint_record=*/true);
}

Result<ReclaimReport> reclaim_segments(WalEngine& wal,
                                       const RetentionRegistry& registry,
                                       const ReclaimOptions& opts) {
    ReclaimReport rep;

    bool found = false;
    const Result<CheckpointData> ck = find_last_checkpoint(wal, wal.next_lsn(),
                                                          &found);
    if (!ck.ok()) return Result<ReclaimReport>::Err(ck.error());

    const Result<Lsn> p = reclaim_protect_lsn(
        wal, registry, found ? &ck.value() : nullptr);
    if (!p.ok()) return Result<ReclaimReport>::Err(p.error());
    const Lsn candidate = p.value();

    if (candidate == kNullLsn) {
        rep.blocked = true;
        rep.blocked_reason =
            "no safe reclaim point (no checkpoint, or external consumers "
            "unregistered / 未报水位) — refusing to delete anything";
        return Result<ReclaimReport>::Ok(std::move(rep));
    }

    // ---- 保留窗口：先算出「最多能删几段」，再据此收紧水位 ------------------
    //
    // 注意 retention 是**段粒度**的（discard_before），所以窗口必须在调用
    // discard_before **之前**收紧；事后再检查窗口毫无意义——段已经删了。
    const std::vector<SegmentInfo> segs = wal.segment_list();
    size_t droppable = 0;
    uint64_t kept_bytes = 0;
    for (const SegmentInfo& s : segs) kept_bytes += s.valid_bytes;

    for (size_t i = 0; i < segs.size(); ++i) {
        if (segs[i].seg_no == segs.back().seg_no) break;   // 绝不删当前段
        if (segs[i].last_lsn != kNullLsn && segs[i].last_lsn >= candidate) break;
        const size_t remaining = segs.size() - (i + 1);
        if (remaining < opts.min_segments) break;
        const uint64_t after = kept_bytes - segs[i].valid_bytes;
        if (after < opts.min_bytes) break;
        kept_bytes = after;
        ++droppable;
    }

    if (droppable == 0) {
        rep.blocked = true;
        rep.blocked_reason =
            "reclaim point would not free a whole segment without violating "
            "the retention window (min_segments=" +
            std::to_string(opts.min_segments) +
            ", min_bytes=" + std::to_string(opts.min_bytes) + ")";
        return Result<ReclaimReport>::Ok(std::move(rep));
    }

    // 目标水位 = **第一个要保留的段**的第一条 LSN。
    // discard_before(X) 删掉的是 last_lsn < X 的段，所以 X 必须是保留段的
    // 起点，而不是被删段的起点（后者会让每一段的 last_lsn 都 >= X，一个都
    // 删不掉）。droppable >= 1 且绝不删当前段，故 segs[droppable] 一定存在。
    const Lsn discard_from = segs[droppable].first_lsn != kNullLsn
                                 ? segs[droppable].first_lsn
                                 : candidate;

    if (opts.dry_run) {
        rep.truncate_to = discard_from;
        rep.segments_deleted = droppable;
        return Result<ReclaimReport>::Ok(std::move(rep));
    }

    const Result<size_t> n = wal.discard_before(discard_from);
    if (!n.ok()) return Result<ReclaimReport>::Err(n.error());

    rep.truncate_to = discard_from;
    rep.segments_deleted = n.value();
    for (size_t i = 0; i < n.value() && i < segs.size(); ++i) {
        rep.deleted_seg_nos.push_back(segs[i].seg_no);
    }
    return Result<ReclaimReport>::Ok(std::move(rep));
}

}  // namespace wal