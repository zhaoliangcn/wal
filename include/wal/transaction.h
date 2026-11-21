#pragma once
// transaction.h —— 事务层：把 WAL-before-page 从「约定」变成「结构」
//
// 之前 flush_dirty 已经强制了「写页前 WAL 必须先持久化」。但**调用方
// 仍可能先标脏、后写日志**——那样 flush_dirty 会永久等待（因为它会一直
// 等一条不存在的日志记录）。这是一个挂起风险，不是数据损坏风险，
// 但同样不可接受。
//
// Transaction 的职责就是消除这个顺序依赖：所有更新都必须经由 update()，
// 它内部保证「append 日志 → 应用到页」的顺序。调用方没有别的路径。
#include <cstdint>
#include <string>
#include <vector>

#include "wal/buffer_pool.h"
#include "wal/data_record.h"
#include "wal/lock_manager.h"
#include "wal/txn_registry.h"
#include "wal/redo.h"
#include "wal/result.h"
#include "wal/wal_engine.h"

namespace wal {

// 命名与 analysis.h 的 TxnStatus 区分开：那是**恢复期**从日志推导出的状态，
// 这是**运行时**事务对象的生命周期。两者不是一回事，不要合并。
enum class TxnRunState {
    kNew,       // 尚未 BEGIN
    kRunning,   // 可写
    // COMMIT 记录已 append，但 flush 尚未成功。此时事务既不能当已提交
    // （提交未持久化），也不能回滚（日志链上已有 COMMIT，再写 CLR 会让
    // Analysis 看到「已注销事务的后续记录」而拒绝恢复）。唯一安全的动作
    // 是重试 flush 或把引擎按 fail-stop 处理。
    kCommitPending,
    // ABORT 记录已 append（此前 CLR 已全部写完），但 flush / flush_dirty /
    // 注销 尚未完成。此时**绝不能重走回滚**：再写一遍 CLR + ABORT 会让
    // 日志里出现「ABORT 之后的 CLR/第二条 ABORT」，Analysis 把已注销事务
    // 的后续记录判成链断裂，整份 WAL 拒绝恢复。唯一安全的动作是重试
    // abort()（只重 flush + 收尾），或把引擎按 fail-stop 处理。
    kAbortPending,
    kCommitted, // 已提交，终态
    kAborted,   // 已回滚，终态
};

class Transaction {
public:
    // 不自动 BEGIN——显式调用 begin()，避免「构造即有副作用」。
    //
    // locks 可为 nullptr（单线程、区间不相交的场景）。但**并发场景下必须
    // 传入**，且这一约束没有实现层兜底：
    //   · 运行时：没有锁，事务 A 的 abort 会把它的 before-image 写回，覆盖
    //     掉事务 B 已提交的改动——静默数据损坏，不是丢更新那么轻。
    //   · 崩溃恢复：恢复期 Undo 按**全局 LSN 降序**回滚所有 loser（见
    //     redo.h），loser 之间的重叠可以一致地减掉；但 loser 与 **winner**
    //     （崩溃前已提交者）写过同一字节时，loser 的 before-image 仍会盖掉
    //     winner 的值——「读到的就是脏值」，任何回滚顺序都救不了。
    //   严格 2PL（传入 locks）下不存在这两种交错。见 lock_manager.h。
    //
    // 「没有兜底」指的是**没有自动修正**：交错一旦发生就无法还原正确答案。
    // 但它不再是静默的——两条回滚路径都经 redo.h 的 undo_change，在写
    // CLR 之前校验「页当前值 == 待回滚记录的 after-image」，不符即显式
    // 报错并中止回滚（roadmap 1.4a）。把无锁模式用于并发区间相交的代码
    // 会得到一条明确的失败，而不是一份看着正常的错误数据。
    Transaction(WalEngine& wal, BufferPool& pool, uint64_t txn_id);
    Transaction(WalEngine& wal, BufferPool& pool, uint64_t txn_id,
                LockManager& locks);
    ~Transaction();

    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;

    Status begin();

    // 把页内 [offset, offset+len) 改写为 new_value。
    //
    // **要求 old_value 与 new_value 等长**——Undo 是字节区间拷贝，无法缩短
    // 区间。变长更新需要额外的区间截断元数据，当前不支持（见 data_record.h）。
    //
    // 顺序保证：先 append 日志（成功后才可能改页），再应用到页。
    // 日志 append 失败则页完全不动。
    //
    // 并发下（构造时传了 locks）还会为该区间取独占锁。取锁失败则**完全
    // 不做**这次更新——宁可报错让调用方重启事务，也不能在没有锁的情况下
    // 改页。注意锁在 commit / abort 时才释放（严格 2PL），因此一个事务内
    // 的多次 update 必须按 (page, offset) 升序，否则第二次会被定序规则拒绝。
    Status update(PageId page, uint32_t offset, const void* old_value,
                  size_t len, const void* new_value);

    // 提交。**COMMIT 必须已持久化才返回**，否则崩溃会丢掉已确认的提交。
    Status commit();

    // 回滚：沿 prev_lsn 链写 CLR + 恢复 before-image，最后写 ABORT。
    // 与恢复期 Undo 共用 undo_transaction()——两份实现会漂移。
    Status abort();

    TxnRunState state() const noexcept { return state_; }
    uint64_t txn_id() const noexcept { return txn_id_; }
    Lsn last_lsn() const noexcept { return last_lsn_; }
    bool finished() const noexcept {
        return state_ == TxnRunState::kCommitted || state_ == TxnRunState::kAborted;
    }

private:
    // 非 running 状态时的操作一律拒绝——已提交的事务再写日志是逻辑错误。
    Status require_running(const char* what) const;

    // kAbortPending 的收尾：flush(ABORT) → flush_dirty → 注销 + 放锁。
    // 幂等：只重做持久化与收尾，不追加任何记录、不再回滚。
    // **不要求持有 append_gate**：收尾只做 I/O 与 ATT 收尾（注销已完成的
    // 条目不会让快照漏掉活跃事务）。在锁内做 fsync 会把检查点的独占请求
    // 饿死——长稳压测实测 13.5 秒，见 transaction.cpp 的 commit() 说明。
    Status finalize_abort();

    WalEngine& wal_;
    BufferPool& pool_;
    uint64_t txn_id_;
    // 可为 nullptr：无并发保护。生产/并发场景必须提供。
    LockManager* locks_{nullptr};
    TxnRunState state_{TxnRunState::kNew};
    Lsn last_lsn_{kNullLsn};
    // COMMIT 记录是否已经 append（用于 commit 的幂等重试：flush 失败后
    // 再次调用 commit 不得追加第二条 COMMIT）。
    bool commit_appended_{false};
    Lsn commit_lsn_{kNullLsn};
    // ABORT 记录是否已经 append（语义与 commit_appended_ 对称）：undo/CLR
    // 已全部完成、ABORT 已追加但持久化/收尾未确认。此后 abort() 只重做
    // flush(abort_lsn_) + flush_dirty + 注销，不再碰日志链。
    bool abort_appended_{false};
    Lsn abort_lsn_{kNullLsn};
};

// 分配一个当前未使用的事务号。仅测试与单机单写场景可用。
Result<uint64_t> allocate_txn_id();

// 恢复期 DPT 的便捷构造：从 FlushResult 取 rec_lsns。
DirtyPageTable dpt_from_flush(const FlushResult& fr);

}  // namespace wal