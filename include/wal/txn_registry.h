#pragma once
// txn_registry.h —— 进程内活跃事务表
//
// ## 为什么必须有它
//
// 检查点必须记录**崩溃瞬间仍在运行的事务**（ATT）。若漏记，损坏是静默的：
//
//   事务 T 的 BEGIN 早于检查点
//     → 检查点之后的增量扫描看不到 T
//     → 若检查点的 ATT 里也没有 T，恢复认为「没有活跃事务」
//     → Redo 之后不 Undo
//     → **T 的未提交改动留在页上，变成可见数据**
//
// 这不是「恢复多扫一点日志」的效率问题，而是未提交数据泄漏。检查点因此
// 必须能查到真实的活跃事务，而不是靠调用方自己维护一份列表。
//
// ## 与锁管理器的关系
//
// `LockManager` 也跟踪活跃事务，但那是**为了加锁**（锁持有到事务结束），
// 不为快照服务。两者若混用，会把「持有锁的事务」误当成「需要 Undo 的事务」——
// 例如一个已 abort 但尚未释放锁的事务。因此这里是独立的一份表。
//
// ## 生命周期
//
// `Transaction` 自动维护：`begin()` 登记、每次 append 后更新 `last_lsn`、
// `commit()` / `abort()` 注销。手工 append 日志的调用方（测试、恢复期）
// 不在此表中——它们也不需要出现在检查点里。
//
// **每个 WalEngine 一份**，由 `WalEngine::txn_registry()` 取出。同进程里
// 开多个 WAL 时不能共用一张表：A 的检查点若记下 B 的事务，恢复 A 会去
// 回滚 B 的日志，而那些 LSN 在 A 里根本不存在。
//
// **不是持久的**：重启后表自然为空，这正是对的——重启后的活跃事务由
// Analysis 从检查点 + 日志重建，不靠内存表。
#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <shared_mutex>

#include "wal/analysis.h"
#include "wal/lsn.h"

namespace wal {

// 活跃事务表（ATT 的运行期来源）。
//
// 线程安全：所有操作在同一把互斥量下完成。检查点线程与业务线程并发访问。
class TxnRegistry {
public:
    TxnRegistry() = default;

    // 「append 闸门」：`Transaction` 在 append 日志与更新本表之间持有
    // **共享**锁，`snapshot()` 持有**独占**锁。
    //
    // 为什么需要：单独一把 mutex_ 只能保证单次操作原子，无法保证
    // 「append 日志」与「更新 last_lsn」这一对操作相对于快照是原子的。
    // 于是存在这样的窗口：
    //
    //     线程 A: append(UPDATE) 成功        ← 记录已可见，LSN = L
    //     线程 A: （尚未 touch）
    //     线程 B: snapshot() 看到 last_lsn 还是旧值
    //
    // 若 L < CHECKPOINT_BEGIN 的 LSN，恢复的 Analysis（从 begin_lsn+1 起扫）
    // 扫不到这条记录，于是 Undo 从过时的 last_lsn 起步 —— **漏掉这条改动**，
    // 未提交数据留在页上。共享/独占闸门让这对操作与快照互斥，窗口彻底消失。
    //
    // 用 shared_lock（而不是 unique_lock）是为了不牺牲并发 append：
    // 多个事务仍可同时 append，只有快照需要独占。
    std::shared_mutex& append_gate() noexcept { return gate_; }

    // 登记一个开始运行的事务。重复登记同一 txn_id 会覆盖旧状态
    // （txn_id 唯一，重复出现本身就是 bug，这里取最后一次为准）。
    void add(uint64_t txn_id, Lsn first_lsn);

    // 更新该事务的 last_lsn。单调推进；更小的值会被忽略
    // （日志只追加，last_lsn 不该回退）。
    void touch(uint64_t txn_id, Lsn last_lsn);

    // 把事务标记为终态（kCommitted / kAborted），并记录终态记录的 LSN。
    //
    // 与 `remove()` 不同：它保留条目。用途是「终态记录已 append、但还没
    // 确认持久化」的窗口——此时从 ATT 里直接摘掉是危险的（COMMIT 可能
    // 最终没落盘，恢复就再也不会 Undo 它）。标记成终态则让后续检查点把它
    // 排除在 Undo 之外，同时保留「它曾经存在」这一事实。
    //
    // 调用方应在 append_gate 内调用，保证快照看不到「日志已写、状态未更新」。
    void finish(uint64_t txn_id, TxnStatus status, Lsn commit_lsn,
                Lsn last_lsn);

    // 注销（commit / abort / 析构 / 引擎关闭）。幂等。
    void remove(uint64_t txn_id);

    bool contains(uint64_t txn_id) const;
    size_t size() const;

    // 清空。引擎关闭时调用：不该有事务活过一次 open/close 周期。
    void clear();

    // 快照为检查点可用的 ATT。
    //
    // 这是**带拷贝的一致性快照**：取快照期间并发的事务提交/回滚不会被
    // 撕裂成半条记录。map 而非 unordered_map：按 txn_id 有序，编码字节流
    // 确定，便于逐字节比对。
    //
    // 持有 append_gate 的**独占**锁，因此不会观察到任何事务「append 已完成
    // 但 last_lsn 尚未更新」的中间态。
    //
    // 注意快照与日志之间仍有一个窗口：某事务在本快照之后才 BEGIN，
    // 它的 BEGIN 落在 CHECKPOINT_BEGIN 之后——那种情况由检查点之后的增量
    // Analysis 覆盖。真正的保证是：**任何在快照时已在运行的事务，其 BEGIN
    // 一定早于 CHECKPOINT_BEGIN**，因此必须出现在快照里，否则恢复会漏掉它。
    std::map<uint64_t, TxnState> snapshot() const;

    // 与 snapshot() 相同，但**不获取 append_gate**：调用方必须已经持有
    // append_gate 的独占锁（例如 create_checkpoint 在同一个临界区里同时
    // 采集 ATT 与 DPT）。若在已持有独占锁时再调用 snapshot()，同一线程会
    // 对 std::shared_mutex 重复加锁（未定义/死锁）。内部仍取 mutex_，
    // 所以与并发的 add/touch/finish 是安全的。
    std::map<uint64_t, TxnState> snapshot_locked() const;

private:
    // 采集点与「append + 更新本表」互斥。顺序恒为 gate_ → mutex_。
    mutable std::shared_mutex gate_;
    mutable std::mutex mutex_;
    std::map<uint64_t, TxnState> active_;
};

}  // namespace wal