#pragma once
// redo.h —— ARIES 的 Redo 与 Undo 阶段
//
// 建立在 Analysis（ATT）与页缓存之上。
//
// 幂等性由 page_lsn 单调推进保证：任何一次「应用到页」都把 page_lsn 设为
// 该动作日志记录的 LSN；重放时 `page_lsn >= rec.lsn` 即跳过。
//
// **scan() 只能看到已持久化的记录**：它读的是段文件，而 append 只是把记录
// 推进 ring buffer。所以遍历 prev_lsn 链之前必须先 flush 到链尾——否则会
// 得到「record missing at lsn N」：一条刚写下的记录对自己的遍历不可见。
#include <map>
#include <vector>

#include "wal/analysis.h"
#include "wal/buffer_pool.h"
#include "wal/data_record.h"
#include "wal/result.h"
#include "wal/wal_engine.h"

namespace wal {

// 脏页表：page_id → recLSN（该页自上次检查点以来首次变脏的 LSN）。
// 来源是 BufferPool::flush_dirty 的 FlushResult::rec_lsns。
using DirtyPageTable = std::map<PageId, Lsn>;

// redo 起点 = DPT 中所有 recLSN 的**最小值**。
// DPT 为空时无页需要 redo，返回 kNullLsn（调用方应跳过 Redo）。
Lsn compute_redo_start(const DirtyPageTable& dpt);

// 应用一条数据变更到页上，并推进 page_lsn。
// 页内容的实际写入收敛到 `BufferPool::apply_bytes`（池锁内完成），
// 调用方不得再自行 fetch → 锁外 memcpy → mark_dirty。
// lsn 必须是**将要写入日志的动作**的 LSN：
//   · 正向更新用原记录的 LSN
//   · 回滚用新写 CLR 的 LSN（不是原记录 LSN！）
// 用原记录 LSN 会让后续 Redo 重放到刚写的 CLR 时因
// `page_lsn < clr.lsn` 而把已回滚的改动又应用一遍。
Status apply_change(BufferPool& pool, const DataChange& c, Lsn lsn,
                    bool undo_action);

// ---------------------------------------------------------------------------
// Undo 前置校验：把「无锁事务误用」从文档约束变成可检测的失败（roadmap 1.4a）
//
// ## 要检测的是什么
//
// 恢复期 Undo 按全局 LSN 降序回滚 loser。这能一致地减掉**loser 之间**的
// 重叠写，但救不了一件事：loser 与**已提交**事务写过同一字节。此时页上是
// winner 的值，loser 的 before-image 写回去就把已提交数据静默销毁——
// 严格 2PL 下不存在这种交错（锁会当场拒绝冲突，见 lock_test L4），只有
// 「Transaction 不传 LockManager」才会出现。
//
// ## 判据为什么是「当前值 == 原记录的 after-image」
//
// 待回滚的记录把 [off, off+len) 从 old 改成 new。既然它之后**没有任何
// 未回滚的写**碰过这段字节（降序 Undo 保证），页上此刻就必须还是 new。
// 不等 → 有别人在这一段上写过 → 继续写 old 就是覆盖别人的值：显式报错。
//
// ⚠️ 判据**不是**「当前值 == before-image」。同一事务两次改同一段
// （X→Y→Z）时，降序回滚 Z 之前页上是 Z，而 before-image 是 Y——拿
// before-image 做判据会把完全正确的回滚判成损坏（假阳性）。
//
// ## 边界（无法校验的情形，都是显式记录的，不是遗漏）
//   · after-image 为空（DELETE 形态）：没有「应该还在」的值可比，跳过校验；
//   · before-image 为空（INSERT 形态）：undo 本就是 no-op，见 apply_change；
//   · 页载入失败：直接报错（撕裂页读不出来，不该当成「值不符」）。
// ---------------------------------------------------------------------------
enum class UndoVerify {
    // 默认。不符即报错，拒绝把 before-image 覆盖上去。
    kStrict,
    // 打到 stderr 后继续。仅供取证/迁移期观察，**不是受支持的配置**：
    // 它把「已知的数据损坏」放行。
    kWarn,
    // 完全关闭。性能基线 A/B 与旧行为复现用。
    kOff,
};

// 进程级策略，来自环境变量 WAL_UNDO_VERIFY=strict|warn|off（默认 strict）。
// 与 WAL_NO_DOUBLEWRITE 同性质：一个开关只为一件事的取证服务。
UndoVerify undo_verify_policy() noexcept;

// 本进程内累计的「前置校验不符」次数。kStrict 下每次不符都会中止调用，
// 因此计数对 kStrict 的意义是「已拒绝几次」；kWarn 下是「放行了几次」。
size_t undo_verify_mismatches() noexcept;

// 回滚一条数据记录：**校验 → 写 CLR → 应用 before-image**。
//
// 运行时 abort 与恢复期 Undo 都必须走这里。这不只是「共用防线」的形式
// 要求——三个步骤的**顺序**本身是不变量：
//
//   · 校验必须在写 CLR **之前**。若先写 CLR 再发现不符，这条 CLR 就永久
//     留在日志里；下一次恢复的 redo 会无条件重放它（redo 不校验，它假设
//     日志是历史事实），于是被这次拒绝的覆盖会在另一个时间点补上——
//     「报了错却照样损坏」。
//   · 应用必须在写 CLR **之后**。page_lsn = CLR 的 LSN，flush_dirty 因此
//     会先把 CLR 刷持久再写页（WAL-before-page），CLR 的持久化无需额外 fsync。
//
// rec_body 是原记录的 body（CLR 沿用同一份，重放时解出 before-image）；
// 传原文而不是重新 encode(c)，保证 CLR 与原记录逐字节一致。
Result<Lsn> undo_change(BufferPool& pool, WalEngine& wal, uint64_t txn_id,
                        Lsn prev_lsn, const DataChange& c,
                        const std::vector<std::byte>& rec_body);

// Redo：重放 [start_lsn, end)。
//
// **CLR 必须重放它的 before-image**（回滚动作本身），不是 after-image。
// 否则已撤销的修改会被重新应用回去。这是 ARIES 最易错的一处。
struct RedoResult {
    size_t scanned{0};
    size_t applied{0};
    size_t skipped{0};
    size_t clr_seen{0};
    size_t clr_applied{0};
};
Result<RedoResult> redo(WalEngine& wal, BufferPool& pool, Lsn start_lsn,
                        Lsn end_lsn);

// Undo：回滚 Analysis 中所有活跃事务。
//
// **所有 loser 的回滚动作按全局 LSN 降序交错执行**（ARIES 标准 Undo 顺序），
// 不是「逐个事务完整回滚」：两个未提交事务写过同一字节时，只有全局降序
// 才能把它们从历史里一致地减掉（逐个回滚会把时序压扁，留下中间状态的值）。
// 每回滚一条写一条 CLR（CLR 的 prev_lsn 复用为 undo_next_lsn），
// 事务回滚完毕后写 ABORT（prev_lsn 指向该事务自己的最后一条 CLR）。
//
// 残余约束：无锁事务（Transaction 不传 LockManager）与**已提交**事务写过
// 同一字节时，loser 的 before-image 仍会覆盖 winner 的值——严格 2PL 下
// 不存在这种交错，实现无法弥补「读到的就是脏值」。无锁模式仅供单线程 /
// 区间不相交场景（见 transaction.h）。
//
// 这条约束现在**可检测**：回滚动作走 undo_change，应用 before-image 之前
// 校验「页当前值 == 原记录的 after-image」，不符即显式失败（UndoVerify）。
// 检测不等于修复——发生的交错无法自动还原（正确值在 winner 的日志里，
// 但 loser 的回滚无权替 winner 决定最终值），所以无锁模式的适用范围不变。
struct UndoResult {
    size_t records_undone{0};
    size_t clrs_written{0};
    size_t txns_aborted{0};
    std::vector<Lsn> abort_lsns;
};
Result<UndoResult> undo(WalEngine& wal, BufferPool& pool,
                        const AnalysisResult& analysis);

// 回滚**单个**事务的 prev_lsn 链，不写 ABORT。
// 运行时 abort 与恢复期 Undo 走的是同一条逻辑，必须共用——
// 两份实现迟早会各自漂移，届时 abort 的语义就会与恢复不一致。
//
// last_lsn 是该事务最后一条记录的 LSN。
//
// last_written 回填该事务回滚后最后一条日志的 LSN（通常是最后一条 CLR）。
// 调用方写 ABORT 时应以它作 prev_lsn——用回滚前的 last_lsn 会破坏链校验。
//
// skip_past_clr 区分两种调用场景，**这个区别不是可选优化**：
//   · true  —— 恢复期 Undo。链上遇到 CLR 时跳到它的 undo_next_lsn 并继续，
//              因为可能有一次崩溃留下的半截回滚要把剩余部分做完。
//   · false —— 运行时 abort。此时链上的 CLR 都是本次运行内写的回滚，
//              跳转会把本事务更早、已正确回滚过的记录再回滚一遍，
//              把正确旧值覆盖成更旧的旧值。
Result<size_t> undo_transaction(WalEngine& wal, BufferPool& pool,
                                uint64_t txn_id, Lsn last_lsn,
                                size_t* clrs_written, Lsn* last_written,
                                bool skip_past_clr);

}  // namespace wal