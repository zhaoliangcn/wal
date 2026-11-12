// txn_registry.cpp —— 每引擎的活跃事务表
#include "wal/txn_registry.h"

namespace wal {

void TxnRegistry::add(uint64_t txn_id, Lsn first_lsn) {
    std::lock_guard<std::mutex> lock(mutex_);
    TxnState st;
    st.first_lsn = first_lsn;
    st.last_lsn = first_lsn;
    st.status = TxnStatus::kActive;
    active_[txn_id] = st;
}

void TxnRegistry::touch(uint64_t txn_id, Lsn last_lsn) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = active_.find(txn_id);
    if (it == active_.end()) return;   // 未登记（如手工 append），忽略
    // 日志只追加，last_lsn 不该回退。更小的值一律忽略——否则一个迟到的
    // touch 会把 Undo 起点往回拉，导致 Undo 漏掉该事务后续的记录。
    if (last_lsn > it->second.last_lsn) it->second.last_lsn = last_lsn;
}

void TxnRegistry::finish(uint64_t txn_id, TxnStatus status, Lsn commit_lsn,
                         Lsn last_lsn) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = active_.find(txn_id);
    if (it == active_.end()) return;   // 未登记（如手工 append），忽略
    it->second.status = status;
    it->second.commit_lsn = commit_lsn;
    // last_lsn 仍只前进：终态记录的 LSN 一定大于此前记录的 LSN；用 max
    // 防止调用方传入一个更小的值时把 Undo 起点往回拉。
    if (last_lsn > it->second.last_lsn) it->second.last_lsn = last_lsn;
}

void TxnRegistry::remove(uint64_t txn_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    active_.erase(txn_id);
}

void TxnRegistry::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    active_.clear();
}

bool TxnRegistry::contains(uint64_t txn_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_.find(txn_id) != active_.end();
}

size_t TxnRegistry::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_.size();
}

std::map<uint64_t, TxnState> TxnRegistry::snapshot() const {
    // 独占闸门：与所有「append + 更新本表」互斥，保证快照不会观察到
    // 「记录已落日志但 last_lsn 还没跟上」的中间态（见 append_gate 的说明）。
    std::unique_lock<std::shared_mutex> gate(gate_);
    return snapshot_locked();
}

std::map<uint64_t, TxnState> TxnRegistry::snapshot_locked() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_;   // 按 txn_id 有序，保证编码确定性
}

}  // namespace wal