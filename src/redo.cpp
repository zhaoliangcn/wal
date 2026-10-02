// redo.cpp —— ARIES Redo 与 Undo
#include "wal/redo.h"

#include <algorithm>
#include <cstring>

namespace wal {

Lsn compute_redo_start(const DirtyPageTable& dpt) {
    Lsn start = kNullLsn;
    for (const auto& kv : dpt) {
        if (kv.second != kNullLsn) {
            start = (start == kNullLsn) ? kv.second : std::min(start, kv.second);
        }
    }
    return start;
}

Status apply_change(BufferPool& pool, const DataChange& c, Lsn lsn,
                    bool undo_action) {
    const auto& img = undo_action ? c.old_value : c.new_value;
    if (img.empty() && !undo_action) {
        // DELETE 的 after-image 为空：整段被删。此处不做截断——
        // 完整的行级删除语义需上层定义，见 design 7.9。
        return pool.mark_dirty(c.page_id, lsn);
    }

    Result<Page*> got = pool.fetch_page(c.page_id);
    if (!got.ok()) return Status::Err(got.error());

    Status result = Status::Ok();
    const size_t off = c.offset_in_page;
    // 页指针在 unpin 前一直有效。越界要**先 unpin 再返回**——
    // 漏掉会永久占住页帧，最终把页缓存耗尽（表现为莫名其妙的容量错误）。
    if (off + img.size() > got.value()->data.size()) {
        result = Status::Err("apply_change: offset " + std::to_string(off) +
                             " + len " + std::to_string(img.size()) +
                             " exceeds page size " +
                             std::to_string(got.value()->data.size()));
    } else if (!img.empty()) {
        std::memcpy(got.value()->data.data() + off, img.data(), img.size());
        result = pool.mark_dirty(c.page_id, lsn);
    }

    const Status up = pool.unpin_page(c.page_id);
    if (result.ok() && !up.ok()) return Status::Err(up.error());
    return result;
}

Result<RedoResult> redo(WalEngine& wal, BufferPool& pool, Lsn start_lsn,
                        Lsn end_lsn) {
    RedoResult res;
    if (start_lsn == kNullLsn || start_lsn >= end_lsn) {
        return Result<RedoResult>::Ok(std::move(res));
    }
    const Result<std::vector<WalRecord>> recs = wal.scan(start_lsn, end_lsn);
    if (!recs.ok()) return Result<RedoResult>::Err(recs.error());

    for (const WalRecord& rec : recs.value()) {
        const auto type = static_cast<RecordType>(rec.header.type);
        const bool is_clr = (type == RecordType::CLR);
        if (type != RecordType::UPDATE && type != RecordType::INSERT &&
            type != RecordType::DELETE && !is_clr) {
            continue;
        }
        ++res.scanned;
        if (is_clr) ++res.clr_seen;

        const Result<DataChange> c = decode_data_change(rec.body);
        if (!c.ok()) return Result<RedoResult>::Err(c.error());
        // 非 CLR 的记录必须是等长更新，否则 undo 会留下残留字节
        if (!is_clr) {
            const Status v = validate_update_lengths(c.value());
            if (!v.ok()) return Result<RedoResult>::Err(v.error());
        }

        // 幂等判据。必须先看 page_lsn 再决定是否应用。
        Result<Page*> probe = pool.fetch_page(c.value().page_id);
        if (!probe.ok()) return Result<RedoResult>::Err(probe.error());
        const Lsn cur = probe.value()->page_lsn;
        const Status unpin = pool.unpin_page(c.value().page_id);
        if (!unpin.ok()) return Result<RedoResult>::Err(unpin.error());

        if (cur >= rec.header.lsn) {
            ++res.skipped;
            continue;
        }

        // CLR 重放 before-image：它记录的是已完成的回滚动作
        const Status st = apply_change(pool, c.value(), rec.header.lsn, is_clr);
        if (!st.ok()) return Result<RedoResult>::Err(st.error());
        ++res.applied;
        if (is_clr) ++res.clr_applied;
    }
    return Result<RedoResult>::Ok(std::move(res));
}

Result<size_t> undo_transaction(WalEngine& wal, BufferPool& pool,
                                uint64_t txn_id, Lsn last_lsn,
                                size_t* clrs_written, Lsn* last_written,
                                bool skip_past_clr) {
    Lsn cur = last_lsn;
    Lsn undo_next = kNullLsn;
    size_t undone = 0;
    size_t clrs = 0;
    // 该事务最后一条「已写入」的记录。ABORT 的 prev_lsn 要指向它，
    // 而不是回滚前的 last_lsn——因为回滚期间已经追加了若干 CLR。
    Lsn tail = last_lsn;

    while (cur != kNullLsn) {
        const Result<std::vector<WalRecord>> one = wal.scan(cur, cur + 1);
        if (!one.ok()) return Result<size_t>::Err(one.error());
        if (one.value().empty()) {
            // 链上的记录不在日志里：无法继续回滚。必须报错，不能跳过
            return Result<size_t>::Err("undo: record missing at lsn " +
                                       std::to_string(cur) + " (txn " +
                                       std::to_string(txn_id) + ")");
        }
        const WalRecord& rec = one.value()[0];
        const auto type = static_cast<RecordType>(rec.header.type);

        if (type == RecordType::CLR) {
            // CLR 的 prev_lsn 即 undo_next_lsn。
            // skip_past_clr=false（运行时 abort）时**到此为止**：链上更早的
            // 部分已被本次运行内的回滚处理过，再往前会把正确旧值覆盖成
            // 更旧的旧值。
            if (!skip_past_clr) break;
            undo_next = rec.header.prev_lsn;
            cur = undo_next;
            continue;
        }
        if (type == RecordType::COMMIT || type == RecordType::ABORT) {
            return Result<size_t>::Err(
                "undo: txn " + std::to_string(txn_id) +
                " reached COMMIT/ABORT at lsn " + std::to_string(cur));
        }
        if (type == RecordType::BEGIN ||
            type == RecordType::CHECKPOINT_BEGIN ||
            type == RecordType::CHECKPOINT_END) {
            // BEGIN 在 prev_lsn 链上且 body 为空，无可回滚的动作。
            // 直接按它的 prev_lsn 继续——**不能**拿去 decode_data_change，
            // 那会把「正常记录」误判成「损坏记录」而报错。
            undo_next = rec.header.prev_lsn;
            cur = undo_next;
            continue;
        }

        const Result<DataChange> c = decode_data_change(rec.body);
        if (!c.ok()) return Result<size_t>::Err(c.error());
        const Status v = validate_update_lengths(c.value());
        if (!v.ok()) return Result<size_t>::Err(v.error());

        undo_next = rec.header.prev_lsn;

        // CLR 必须先写、后应用页。这样 page_lsn = CLR 的 LSN，
        // flush_dirty 会把 WAL 刷到 CLR 的位置才写页——CLR 的持久化
        // 由此被 WAL-before-page 自动保证，无需额外 fsync。
        const Result<Lsn> clr =
            wal.append(RecordType::CLR, txn_id, undo_next, rec.body);
        if (!clr.ok()) return Result<size_t>::Err(clr.error());
        ++clrs;
        tail = clr.value();

        const Status st =
            apply_change(pool, c.value(), clr.value(), /*undo_action=*/true);
        if (!st.ok()) return Result<size_t>::Err(st.error());
        ++undone;

        cur = undo_next;
    }

    if (clrs_written != nullptr) *clrs_written = clrs;
    if (last_written != nullptr) *last_written = tail;
    return Result<size_t>::Ok(undone);
}

Result<UndoResult> undo(WalEngine& wal, BufferPool& pool,
                        const AnalysisResult& analysis) {
    UndoResult res;

    // 按 last_lsn 降序处理（max-recLSN 起步，倒着走），使同一事务的
    // 逆操作顺序与原操作顺序相反——这是 ARIES Undo 的标准顺序。
    std::vector<std::pair<Lsn, uint64_t>> victims;
    victims.reserve(analysis.active_txns.size());
    for (const auto& kv : analysis.active_txns) {
        if (!kv.second.finished() && kv.second.last_lsn != kNullLsn) {
            victims.emplace_back(kv.second.last_lsn, kv.first);
        }
    }
    std::sort(victims.begin(), victims.end(),
              [](const std::pair<Lsn, uint64_t>& a,
                 const std::pair<Lsn, uint64_t>& b) { return a.first > b.first; });

    // 先回滚全部事务，再统一写 ABORT。ABORT 的 prev_lsn 必须指向该事务
    // 回滚后的最后一条日志（最后一条 CLR），否则链校验会把这次正常回滚
    // 误报成「链断裂」。
    std::unordered_map<uint64_t, Lsn> tail_by_txn;

    for (const auto& v : victims) {
        size_t clrs = 0;
        Lsn tail = kNullLsn;
        const Result<size_t> n =
            undo_transaction(wal, pool, v.second, v.first, &clrs, &tail,
                             /*skip_past_clr=*/true);
        if (!n.ok()) return Result<UndoResult>::Err(n.error());
        res.records_undone += n.value();
        res.clrs_written += clrs;
        tail_by_txn[v.second] = tail;
    }

    for (const auto& kv : analysis.active_txns) {
        if (kv.second.finished()) continue;
        const auto it = tail_by_txn.find(kv.first);
        const Lsn prev = (it == tail_by_txn.end()) ? kv.second.last_lsn
                                                   : it->second;
        const Result<Lsn> ab = wal.append(RecordType::ABORT, kv.first, prev, {});
        if (!ab.ok()) return Result<UndoResult>::Err(ab.error());
        res.abort_lsns.push_back(ab.value());
        ++res.txns_aborted;
    }

    // 回滚改了页 → 必须刷盘才生效。flush_dirty 内部先把 WAL 刷到覆盖所有
    // CLR/ABORT 的位置（页的 page_lsn 已是各 CLR 的 LSN），再写页。
    // ABORT 追加在所有 CLR 之后，LSN 比任何 CLR 都大。flush_dirty 只保证
    // WAL 刷到 max page_lsn（即最后一条 CLR 的 LSN），**不会**覆盖 ABORT。
    // 必须显式 flush，否则「回滚完成」是未兑现的承诺：此刻崩溃，恢复期
    // Analysis 会认为该事务仍活跃并重做一遍回滚（幂等，不损坏数据，
    // 但状态判断是错的）。
    for (Lsn ab_lsn : res.abort_lsns) {
        const Status st = wal.flush(ab_lsn);
        if (!st.ok()) return Result<UndoResult>::Err(st.error());
    }

    const Result<FlushResult> fr = pool.flush_dirty(wal);
    if (!fr.ok()) return Result<UndoResult>::Err(fr.error());

    return Result<UndoResult>::Ok(std::move(res));
}

}  // namespace wal