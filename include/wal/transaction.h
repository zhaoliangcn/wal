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
    kCommitted, // 已提交，终态
    kAborted,   // 已回滚，终态
};

class Transaction {
public:
    // 不自动 BEGIN——显式调用 begin()，避免「构造即有副作用」。
    //
    // locks 可为 nullptr（单线程、无并发场景）。但**并发场景下必须传入**：
    // 没有锁，事务 A 的 abort 会把它的 before-image 写回，覆盖掉事务 B
    // 已提交的改动——这是静默的数据损坏，不是丢更新那么轻。见 lock_manager.h。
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

    WalEngine& wal_;
    BufferPool& pool_;
    uint64_t txn_id_;
    // 可为 nullptr：无并发保护。生产/并发场景必须提供。
    LockManager* locks_{nullptr};
    TxnRunState state_{TxnRunState::kNew};
    Lsn last_lsn_{kNullLsn};
};

// 分配一个当前未使用的事务号。仅测试与单机单写场景可用。
Result<uint64_t> allocate_txn_id();

// 恢复期 DPT 的便捷构造：从 FlushResult 取 rec_lsns。
DirtyPageTable dpt_from_flush(const FlushResult& fr);

}  // namespace wal