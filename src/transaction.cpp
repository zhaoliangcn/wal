// transaction.cpp —— 事务层实现
#include "wal/transaction.h"

#include <atomic>
#include <cstdio>
#include <cstring>

namespace wal {

namespace {
std::atomic<uint64_t> g_next_txn{1};

std::vector<std::byte> as_bytes(const void* p, size_t n) {
    std::vector<std::byte> b(n);
    if (n != 0 && p != nullptr) std::memcpy(b.data(), p, n);
    return b;
}
}  // namespace

Result<uint64_t> allocate_txn_id() {
    return Result<uint64_t>::Ok(g_next_txn.fetch_add(1));
}

DirtyPageTable dpt_from_flush(const FlushResult& fr) {
    return DirtyPageTable(fr.rec_lsns.begin(), fr.rec_lsns.end());
}

Transaction::Transaction(WalEngine& wal, BufferPool& pool, uint64_t txn_id)
    : wal_(wal), pool_(pool), txn_id_(txn_id) {}

Transaction::Transaction(WalEngine& wal, BufferPool& pool, uint64_t txn_id,
                         LockManager& locks)
    : wal_(wal), pool_(pool), txn_id_(txn_id), locks_(&locks) {}

Transaction::~Transaction() {
    // 析构一个仍在 running 的事务 = 静默放弃。必须回滚，否则未提交的改动
    // 会一直留在页缓存里，最终被某个无关的 flush_dirty 刷盘——把「放弃」
    // 变成「提交」。析构函数不能返回错误，所以只能尽力而为并留下痕迹。
    if (state_ == TxnRunState::kRunning) {
        const Status st = abort();
        if (!st.ok()) {
            // **abort 失败时绝不能把事务从注册表摘掉。** 未回滚的改动还在
            // 页上、终将被刷盘；此刻把它移出活跃事务表，下一次检查点的 ATT
            // 就不再含它，恢复期也不会 Undo——未提交数据静默变成可见数据
            // （正是不变量 17 禁止的事故）。留在表里，恢复期会重试回滚
            // （幂等），这才是正确的方向。锁同理必须继续持有：区间一旦
            // 交还，别的事务就会覆盖正在回滚的中间状态。
            //
            // 析构函数无错可返，痕迹打到 stderr。代价是注册表里挂着一个
            // 「活跃」事务（保留策略的 first_lsn 下界被它拉住）——那是
            // 数据正确的保守方向，比静默泄漏未提交数据可取。
            std::fprintf(stderr,
                         "wal: txn %llu destructed but abort failed: %s "
                         "(kept in txn registry for recovery-time undo)\n",
                         static_cast<unsigned long long>(txn_id_),
                         st.error().c_str());
            std::fflush(stderr);
            return;
        }
    }
    // 走到这里：要么已正常结束，要么析构触发的 abort 已成功——
    // 都不能留在活跃事务表里：一条僵尸记录会让检查点记下一个「永远活跃」
    // 的事务，恢复时反复尝试 Undo 它（而它的日志可能已被截断），并让保留
    // 水位被无谓地拉住。
    wal_.txn_registry().remove(txn_id_);
    // 锁必须在回滚**之后**才释放。顺序反了会在 abort 还没写完 CLR 时就把
    // 区间交还给别的事务，它会读到/覆盖正在被回滚的中间状态。
    if (locks_ != nullptr) {
        locks_->unlock_all(txn_id_);
    }
}

Status Transaction::require_running(const char* what) const {
    if (state_ == TxnRunState::kRunning) return Status::Ok();
    return Status::Err(std::string(what) + ": txn " +
                       std::to_string(txn_id_) + " is not running (state=" +
                       std::to_string(static_cast<int>(state_)) + ")");
}

Status Transaction::begin() {
    if (state_ != TxnRunState::kNew) {
        return Status::Err("begin: txn " + std::to_string(txn_id_) +
                           " already started");
    }
    if (!wal_.is_open()) {
        return Status::Err("begin: WAL engine is not open");
    }
    // BEGIN 的 prev_lsn 为 kNullLsn —— 它是链的起点，没有前驱
    //
    // 闸门覆盖「append → 登记」这一对：否则检查点可能正好落在两者之间，
    // 看到「BEGIN 已落日志但事务还不在表里」的中间态。若该 BEGIN 的 LSN
    // 小于 CHECKPOINT_BEGIN，恢复的 Analysis 扫不到它，而 ATT 里也没有它
    // → 未提交改动泄漏。见 txn_registry.h 的 append_gate。
    {
        std::shared_lock<std::shared_mutex> gate(
            wal_.txn_registry().append_gate());
        const Result<Lsn> lsn =
            wal_.append(RecordType::BEGIN, txn_id_, kNullLsn, {});
        if (!lsn.ok()) return Status::Err("begin: " + lsn.error());
        last_lsn_ = lsn.value();
        state_ = TxnRunState::kRunning;
        // 登记进活跃事务表：检查点必须能查到本事务，否则恢复不会 Undo
        // 它，未提交改动会留在页上变成可见数据（见 txn_registry.h）。
        wal_.txn_registry().add(txn_id_, last_lsn_);
    }
    return Status::Ok();
}

Status Transaction::update(PageId page, uint32_t offset, const void* old_value,
                           size_t len, const void* new_value) {
    const Status guard = require_running("update");
    if (!guard.ok()) return guard;
    if (len == 0) {
        return Status::Err("update: len must be > 0 (use abort() to skip)");
    }
    if (offset + len > kPageSize) {
        return Status::Err("update: offset " + std::to_string(offset) +
                           " + len " + std::to_string(len) +
                           " exceeds page size " + std::to_string(kPageSize));
    }
    if (new_value == nullptr) {
        return Status::Err("update: new_value must not be null");
    }

    DataChange c;
    c.page_id = page;
    c.offset_in_page = offset;
    c.old_value = as_bytes(old_value, len);
    c.new_value = as_bytes(new_value, len);

    // 等长要求在这里就拒绝，而不是留到恢复时产生残留字节
    const Status len_ok = validate_update_lengths(c);
    if (!len_ok.ok()) return len_ok;

    // ---- 先取锁，再动任何东西 ------------------------------------------------
    // 必须在 append 日志**之前**：若日志已写而取锁失败，这次事务就带着一条
    // 「以为自己改过某页」的日志，但页其实没变。Undo 会拿这条日志的
    // before-image 去覆盖别人的数据——一次失败的 update 变成了数据损坏。
    if (locks_ != nullptr) {
        LockKey lk;
        lk.page = page;
        lk.offset = offset;
        lk.len = static_cast<uint32_t>(len);
        const Status ls = locks_->lock(txn_id_, lk, LockMode::kExclusive,
                                       last_lsn_);
        if (!ls.ok()) return Status::Err("update: " + ls.error());
    }

    // ---- 顺序保证的核心：日志先落，页才动 ------------------------------
    // append 失败则页完全不动：不会留下「改了页但没有对应日志」的状态。
    //
    // 闸门覆盖「append → touch」这一对，理由同 begin()：否则检查点可能看到
    // 过时的 last_lsn，Undo 会从那里起步而漏掉这条改动。
    {
        std::shared_lock<std::shared_mutex> gate(
            wal_.txn_registry().append_gate());
        const Result<Lsn> lsn =
            wal_.append(RecordType::UPDATE, txn_id_, last_lsn_,
                        encode_data_change(c));
        if (!lsn.ok()) {
            return Status::Err("update: append failed: " + lsn.error());
        }
        last_lsn_ = lsn.value();
        // 同步到活跃事务表：检查点的 ATT 需要每条记录的 LSN
        //（Undo 从 last_lsn 起步）
        wal_.txn_registry().touch(txn_id_, last_lsn_);
    }

    const Status applied = apply_change(pool_, c, last_lsn_, /*undo_action=*/false);
    if (!applied.ok()) {
        return Status::Err("update: applied to page but failed: " + applied.error());
    }
    return Status::Ok();
}

Status Transaction::commit() {
    const Status guard = require_running("commit");
    if (!guard.ok()) return guard;

    const Result<Lsn> lsn =
        wal_.append(RecordType::COMMIT, txn_id_, last_lsn_, {});
    if (!lsn.ok()) return Status::Err("commit: append failed: " + lsn.error());
    last_lsn_ = lsn.value();

    // COMMIT 必须已持久化才返回。这是整个 WAL 存在的前提：调用方拿到
    // 「提交成功」就必须能在崩溃后看到这次提交。少这一行 fsync，
    // 「提交成功」就成了谎言。
    const Status dur = wal_.flush(last_lsn_);
    if (!dur.ok()) {
        // 提交未落盘：事务仍处于「不确定」状态，日志里已有一条 COMMIT 但
        // 未持久化。此时既不能释放锁（事务可能仍会恢复为已提交），
        // 也不能返回成功。
        return Status::Err("commit: flush failed: " + dur.error());
    }

    state_ = TxnRunState::kCommitted;
    // 注销：已提交的事务不再需要 Undo，检查点的 ATT 里不应再有它
    wal_.txn_registry().remove(txn_id_);

    // 严格 2PL：锁持有到事务结束。commit 之后才释放。
    if (locks_ != nullptr) locks_->unlock_all(txn_id_);
    return Status::Ok();
}

Status Transaction::abort() {
    const Status guard = require_running("abort");
    if (!guard.ok()) return guard;

    // 沿 prev_lsn 链回滚：每条写 CLR + 恢复 before-image。
    // 与恢复期 Undo 走同一份实现（undo_transaction）。
    //
    // last_written_only=true：只回滚**本事务自己写的**记录，不越过 CLR
    // 的 undo_next_lsn 跳到更早的位置。恢复期的 Undo 需要「跳到
    // undo_next 并继续」，因为它面对的是上次崩溃留下的半截回滚；而运行时
    // abort 是第一次回滚这条链，若也跳过，就会把本事务早先已被回滚过的
    // 部分再回滚一遍——把正确的旧值覆盖成更旧的值。
    // 必须先让本事务的记录可读：undo_transaction 靠 scan() 遍历 prev_lsn 链，
    // 而 scan 读的是段文件——**只有已持久化的记录才看得见**。append 只是
    // 推进 ring buffer，所以不先 flush 的话，这条链对 undo 自己是不可见的，
    // 会得到「record missing at lsn N」。
    //
    // 这也顺带满足了一个更强的要求：回滚必须基于已持久化的日志，
    // 否则「回滚失败」与「崩溃」无法区分。
    const Status pre = wal_.flush(last_lsn_);
    if (!pre.ok()) return Status::Err("abort: flush before undo failed: " + pre.error());

    size_t clrs = 0;
    Lsn tail = kNullLsn;
    const Result<size_t> n = undo_transaction(wal_, pool_, txn_id_, last_lsn_,
                                              &clrs, &tail,
                                              /*skip_past_clr=*/false);
    if (!n.ok()) {
        // 回滚失败时**不写 ABORT**：日志里该事务仍是活跃的，下次恢复会
        // 重试回滚。写 ABORT 反而会让恢复认为它已经回滚完毕，丢下残留的
        // 未回滚改动。
        return Status::Err("abort: undo failed: " + n.error());
    }

    // prev_lsn 必须指向回滚后的最后一条日志（最后一条 CLR），不是回滚前的
    // last_lsn_ —— 后者会让链校验把这次正常回滚误判为链断裂。
    const Result<Lsn> ab = wal_.append(RecordType::ABORT, txn_id_, tail, {});
    if (!ab.ok()) return Status::Err("abort: append ABORT failed: " + ab.error());

    // ABORT 必须**先**持久化再返回。flush_dirty 只保证 WAL 刷到 max page_lsn，
    // 而 page_lsn 是各 CLR 的 LSN——ABORT 追加在它们之后，LSN 更大，
    // 不会被 flush_dirty 覆盖。所以必须显式 flush(ABORT)。
    //
    // 少这一步的后果：abort 返回「已回滚」但 ABORT 记录尚未落盘。此时崩溃，
    // 恢复期 Analysis 会认为该事务仍然活跃并重做一遍回滚。回滚本身幂等，
    // 所以不会损坏数据，但「abort 已完成」这个承诺是假的。
    const Status ab_dur = wal_.flush(ab.value());
    if (!ab_dur.ok()) {
        return Status::Err("abort: flush ABORT failed: " + ab_dur.error());
    }

    // 回滚改动了页 → 必须刷盘才生效。页的 page_lsn 已是各 CLR 的 LSN，
    // flush_dirty 会把 WAL 刷到那个位置才写页。
    const Result<FlushResult> fr = pool_.flush_dirty(wal_);
    if (!fr.ok()) return Status::Err("abort: flush failed: " + fr.error());

    last_lsn_ = ab.value();
    state_ = TxnRunState::kAborted;
    wal_.txn_registry().remove(txn_id_);

    // 锁在 abort 走完之后才释放。若在开头释放，别的事务会在 CLR 还没写完
    // 时就拿到该区间，读到或覆盖正在被回滚的中间状态。
    if (locks_ != nullptr) locks_->unlock_all(txn_id_);
    return Status::Ok();
}

}  // namespace wal