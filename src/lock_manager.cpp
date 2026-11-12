// lock_manager.cpp —— 字节区间锁与死锁避免
#include "wal/lock_manager.h"

#include <algorithm>
#include <tuple>

namespace wal {

Status LockManager::lock(uint64_t txn_id, const LockKey& key, LockMode mode,
                         Lsn at_lsn) {
    if (key.len == 0) {
        return Status::Err("lock: len must be > 0");
    }

    std::lock_guard<std::mutex> lock(mutex_);

    auto mine = locks_.find(txn_id);
    const bool have = (mine != locks_.end());

    // ---- 1. 重入判定（必须最先）---------------------------------------------
    // 若已持有覆盖该区间的独占锁，重入无害，不应追加重复条目（否则
    // held_by 会报出同一把锁多次，诊断结果失真）。
    //
    // 顺序很重要：重入请求天然「排在自己后面」，若先做定序判定就会被误报
    // 成死锁风险。重入必须在定序之前。
    //
    // 共享→独占的升级不支持：升级需要判断自己还持有哪些共享锁，且并发
    // 升级的死锁分析会复杂化。显式拒绝比半支持更安全。
    if (have) {
        for (const HeldLock& h : mine->second) {
            if (!h.key.overlaps(key)) continue;
            // 已持有独占锁：任何请求都是重入（独占覆盖共享与独占）
            if (h.mode == LockMode::kExclusive) return Status::Ok();
            // 已持有共享锁、再请求共享：同样是重入。旧实现只认
            // 「独占→独占」，把一次合法的共享重入（例如同一事务分两次
            // 更新同一行）报成「shared->exclusive upgrade is not supported」，
            // 调用方会以为要升级而改代码，实际只是重复加锁。
            if (mode == LockMode::kShared) continue;   // 检查其余重叠项
            return Status::Err(
                "lock: txn " + std::to_string(txn_id) +
                " holds a shared lock on page " + std::to_string(key.page) +
                " overlapping the requested range — shared->exclusive "
                "upgrade is not supported");
        }
    }

    // ---- 2. 冲突检测 --------------------------------------------------------
    // 只查**重叠**区间。排序键相等但区间不重叠不算冲突——那正是定序
    // 允许并发的常见情形（同一页不同行）。
    //
    // 冲突优先于定序上报：冲突是可操作的（换个区间 / 等对方结束），
    // 定序只是预防性提示。同时命中两者时，先告诉调用方真正挡住它的是什么。
    for (const auto& kv : locks_) {
        if (kv.first == txn_id) continue;
        for (const HeldLock& h : kv.second) {
            if (!h.key.overlaps(key)) continue;
            const bool both_shared =
                (mode == LockMode::kShared && h.mode == LockMode::kShared);
            if (both_shared) continue;
            return Status::Err(
                "lock: conflict with txn " + std::to_string(kv.first) +
                " holding " +
                (h.mode == LockMode::kShared ? "shared" : "exclusive") +
                " lock on page " + std::to_string(h.key.page) + " [" +
                std::to_string(h.key.offset) + ", " +
                std::to_string(static_cast<uint64_t>(h.key.offset) + h.key.len) +
                "), requested " +
                (mode == LockMode::kShared ? "shared" : "exclusive") + " [" +
                std::to_string(key.offset) + ", " +
                std::to_string(static_cast<uint64_t>(key.offset) + key.len) +
                ")");
        }
    }

    // ---- 3. 死锁预防：严格升序 ----------------------------------------------
    // 本事务若已持有排序键更大的锁，再请求更小的锁就可能与别的事务形成环。
    // 这里直接拒绝。
    if (have && !mine->second.empty()) {
        const auto my_max = std::max_element(
            mine->second.begin(), mine->second.end(),
            [](const HeldLock& a, const HeldLock& b) {
                return a.key.order() < b.key.order();
            });
        if (key.order() < my_max->key.order()) {
            return Status::Err(
                "lock: out-of-order acquisition would risk deadlock (txn " +
                std::to_string(txn_id) + " already holds a lock at page " +
                std::to_string(my_max->key.page) + " offset " +
                std::to_string(my_max->key.offset) + ", requested page " +
                std::to_string(key.page) + " offset " +
                std::to_string(key.offset) +
                ") — acquire locks in ascending (page, offset) order");
        }
    }

    HeldLock hl;
    hl.key = key;
    hl.mode = mode;
    hl.acquired_at = at_lsn;
    if (!have) locks_[txn_id] = {};
    locks_[txn_id].push_back(hl);
    return Status::Ok();
}

void LockManager::unlock_all(uint64_t txn_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    locks_.erase(txn_id);
}

std::vector<HeldLock> LockManager::held_by(uint64_t txn_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = locks_.find(txn_id);
    if (it == locks_.end()) return {};
    return it->second;
}

std::vector<std::pair<uint64_t, HeldLock>> LockManager::conflicting_with(
    const LockKey& key, uint64_t exclude_txn) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::pair<uint64_t, HeldLock>> out;
    for (const auto& kv : locks_) {
        if (kv.first == exclude_txn) continue;
        for (const HeldLock& h : kv.second) {
            if (h.key.overlaps(key)) out.emplace_back(kv.first, h);
        }
    }
    return out;
}

size_t LockManager::total_locks() const {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t n = 0;
    for (const auto& kv : locks_) n += kv.second.size();
    return n;
}

size_t LockManager::txn_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return locks_.size();
}

}  // namespace wal