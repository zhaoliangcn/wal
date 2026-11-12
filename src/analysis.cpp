// analysis.cpp —— ARIES Analysis 阶段实现
#include "wal/analysis.h"

#include <algorithm>

namespace wal {

namespace {

bool is_data_record(uint32_t type) {
    switch (static_cast<RecordType>(type)) {
        case RecordType::UPDATE:
        case RecordType::INSERT:
        case RecordType::DELETE:
        case RecordType::CLR:
            return true;
        default:
            return false;
    }
}

}  // namespace

AnalysisResult analyze_seeded(WalEngine& wal,
                             const std::map<uint64_t, TxnState>& seed_att,
                             Lsn start_lsn, Lsn end_lsn) {
    AnalysisResult result;

    // 先装入检查点的 ATT 种子。Analysis 从检查点的事务表开始（ARIES 的规定），
    // 而不是从零开始——种子里的事务，其 BEGIN 合法地位于扫描区间之前，
    // 不该被当成「BEGIN 丢失」。
    //
    // expected_prev[txn] 也一并初始化为种子的 last_lsn，于是增量链校验
    // 依然成立：区间内第一条记录的 prev_lsn 应当正是检查点时记录的 last_lsn。
    std::unordered_map<uint64_t, Lsn> expected_prev;
    for (const auto& kv : seed_att) {
        // 种子里**已结束**的事务不能进 ATT。
        //
        // 这个窗口是真实存在的：commit() 先 append COMMIT，再把事务从注册表
        // 摘掉。若检查点正好插在两步之间，ATT 快照里就会有一个「已提交但
        // 还在表里」的事务。若不剔除，recover() 会照着 last_lsn 去 Undo 一个
        // 已提交事务 —— 把已提交数据改回去，而那笔回滚本身没人会再撤销。
        if (kv.second.finished()) continue;
        // 检查点 ATT 只描述「快照那一刻仍未结束」的事务，这类条目的
        // commit_lsn 必须是 kNullLsn。active 却带 commit_lsn 说明快照吞进了
        // 一个本该已结束的事务（生产者违约，或 body 被改过）：它到底该 Undo
        // 还是该保留无从判断，继续恢复只能靠猜。显式拒绝，并把原因经
        // scan_error 带给调用方（recover() 会据此中止，不会拿残缺 ATT 去 Undo）。
        if (kv.second.commit_lsn != kNullLsn) {
            result.scan_error =
                "seed ATT txn " + std::to_string(kv.first) +
                " is active but carries commit_lsn " +
                std::to_string(kv.second.commit_lsn) +
                " — ATT snapshot may only contain transactions that were still "
                "active at checkpoint time";
            return result;
        }
        result.active_txns[kv.first] = kv.second;
        expected_prev[kv.first] = kv.second.last_lsn;
    }

    // 流式扫描：Analysis 面对的可能是整份日志，全量物化是 O(日志长度) 的
    // 内存峰值（大 WAL 下 OOM）。逐条交给 sink，内存里只保留 ATT 本身。
    std::unordered_map<uint64_t, bool> chain_broken;
    const Result<size_t> scanned = wal.scan_stream(
        start_lsn, end_lsn,
        [&](const WalRecord& rec) -> Status {
        ++result.records_scanned;
        const uint64_t txn = rec.header.txn_id;
        const Lsn lsn = rec.header.lsn;
        const auto type = static_cast<RecordType>(rec.header.type);

        if (txn == 0) {
            // txn_id == 0 保留给非事务记录（NOP / 检查点 / 段切换）。
            // 它们不参与 ATT。
            ++result.n_other;
            return Status::Ok();
        }

        // prev_lsn 链校验：BEGIN 的 prev_lsn 应为 kNullLsn
        if (type == RecordType::BEGIN) {
            ++result.n_begin;
            if (rec.header.prev_lsn != kNullLsn) {
                ++result.broken_chains;
                chain_broken[txn] = true;
            }
            // 同一 txn_id 出现第二个 BEGIN（无论来自种子还是区间内）：
            // txn_id 必须唯一，重开必须换 id。否则两条记录会共用一条链，
            // Undo 会沿 prev_lsn 走进另一笔事务的记录里。
            if (result.active_txns.count(txn) != 0 || chain_broken.count(txn) != 0) {
                ++result.broken_chains;
                chain_broken[txn] = true;
            }
            TxnState st;
            st.first_lsn = lsn;
            st.last_lsn = lsn;
            st.status = TxnStatus::kActive;
            result.active_txns[txn] = st;
            expected_prev[txn] = lsn;
            chain_broken.erase(txn);
            return Status::Ok();
        }

        // 非 BEGIN 记录：事务必须已在 ATT 中
        auto it = result.active_txns.find(txn);
        if (it == result.active_txns.end()) {
            // BEGIN 不在扫描区间内（Analysis 从检查点 LSN 起扫，
            // 而事务的 BEGIN 早于该点），或日志本身不完整。
            // 绝不能用 operator[] 凭空造出 first_lsn = kNullLsn 的条目——
            // Undo 会从 kNullLsn 起步，等于什么都不回滚。
            ++result.broken_chains;
            chain_broken[txn] = true;
            expected_prev[txn] = lsn;
            return Status::Ok();
        }
        if (chain_broken[txn]) {
            // 已标记为不完整，不再更新其 first_lsn（避免掩盖问题）
            expected_prev[txn] = lsn;
            return Status::Ok();
        }

        // CLR 的 prev_lsn **复用为 undo_next_lsn**，指向该事务链上更早的
        // 位置，而不是上一条日志记录。因此不能拿它做链校验——那会把每次
        // 正常的回滚都判成「链断裂」，进而 chain_broken 让后续的 ABORT
        // 被跳过，事务永远留在 ATT 里，恢复时被反复回滚。
        if (type == RecordType::CLR) {
            it->second.last_lsn = lsn;
            ++result.n_clr;
            expected_prev[txn] = lsn;
            return Status::Ok();
        }

        // prev_lsn 必须等于同事务上一条日志的 LSN
        const auto prev_it = expected_prev.find(txn);
        if (prev_it != expected_prev.end() &&
            rec.header.prev_lsn != prev_it->second) {
            ++result.broken_chains;
            chain_broken[txn] = true;
        }
        expected_prev[txn] = lsn;

        // COMMIT/ABORT 之后事务不再留在 ATT（ATT 只含崩溃瞬间仍在进行的
        // 事务）。commit_lsn 记入 commit_lsns，供 Redo 阶段界定范围。
        switch (type) {
            case RecordType::COMMIT: {
                ++result.n_commit;
                it->second.status = TxnStatus::kCommitted;
                it->second.commit_lsn = lsn;
                it->second.last_lsn = lsn;
                result.commit_lsns.push_back(lsn);
                result.active_txns.erase(it);
                break;
            }
            case RecordType::ABORT: {
                ++result.n_abort;
                it->second.status = TxnStatus::kAborted;
                it->second.commit_lsn = lsn;
                it->second.last_lsn = lsn;
                result.active_txns.erase(it);
                break;
            }

            case RecordType::UPDATE:
            case RecordType::INSERT:
            case RecordType::DELETE: {
                ++result.n_update;
                it->second.last_lsn = lsn;
                break;
            }
            default:
                ++result.n_other;
                it->second.last_lsn = lsn;
                break;
        }
        return Status::Ok();
        });
    if (!scanned.ok()) {
        // 错误必须随结果带走。这里返回的 ATT 只含种子、缺全部增量，调用方
        // 若不检查 scan_error 就继续 Undo，会把检查点之后才提交的事务一并
        // 回滚掉。（此前错误被静默丢弃，仅靠 redo 阶段对超集的重复扫描
        // 间接兜底——那是脆弱的隐式耦合，不是保证。）
        result.scan_error = scanned.error();
        return result;
    }

    // Undo 起点 = 所有活跃事务 last_lsn 的最大值（max-recLSN）
    result.max_lsn = kNullLsn;
    for (const auto& kv : result.active_txns) {
        result.max_lsn = std::max(result.max_lsn, kv.second.last_lsn);
    }

return result;
}

AnalysisResult analyze(WalEngine& wal, Lsn start_lsn, Lsn end_lsn) {
    // 无种子的退化情形：ATT 完全从零重建。
    static const std::map<uint64_t, TxnState> kNoSeed;
    return analyze_seeded(wal, kNoSeed, start_lsn, end_lsn);
}

Status verify_txn_chains(WalEngine& wal, Lsn start_lsn, Lsn end_lsn) {
    std::unordered_map<uint64_t, Lsn> last_by_txn;
    uint64_t broken = 0;
    const Result<size_t> n = wal.scan_stream(
        start_lsn, end_lsn,
        [&](const WalRecord& rec) -> Status {
            if (rec.header.txn_id == 0) return Status::Ok();
            const auto type = static_cast<RecordType>(rec.header.type);
            if (type == RecordType::BEGIN) {
                if (rec.header.prev_lsn != kNullLsn) ++broken;
                last_by_txn[rec.header.txn_id] = rec.header.lsn;
                return Status::Ok();
            }
            if (type == RecordType::CLR) {
                // CLR 的 prev_lsn **复用为 undo_next_lsn**，指向的是该事务
                // 链上更早的位置，而不是上一条日志记录。因此不能拿它做链校验
                // ——那会把每次正常的回滚都误报成「链断裂」。
                last_by_txn[rec.header.txn_id] = rec.header.lsn;
                return Status::Ok();
            }
            const auto it = last_by_txn.find(rec.header.txn_id);
            if (it == last_by_txn.end()) {
                // 事务的第一条可见记录不是 BEGIN
                ++broken;
            } else if (rec.header.prev_lsn != it->second) {
                ++broken;
            }
            last_by_txn[rec.header.txn_id] = rec.header.lsn;
            return Status::Ok();
        });
    if (!n.ok()) return Status::Err(n.error());
    if (broken != 0) {
        return Status::Err("txn chain broken in " + std::to_string(broken) +
                           " place(s) within [" + std::to_string(start_lsn) +
                           ", " + std::to_string(end_lsn) + ")");
    }
    (void)is_data_record;
    return Status::Ok();
}

}  // namespace wal