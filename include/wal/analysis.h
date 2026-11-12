#pragma once
// analysis.h —— ARIES 恢复的 Analysis 阶段
//
// Analysis 从日志重建两张表：
//   ATT (Active Transaction Table) —— 未结束的事务
//   DPT (Dirty Page Table)       —— 崩溃时可能未刷盘的页
//
// **当前只实现 ATT**。DPT 的 rec_lsn 必须来自 buffer pool 刷页时写回的
// needs-redo 标记（begin_checkpoint 与 end_checkpoint 之间），
// 在 buffer pool 存在之前无法正确推导。绝不能用「页的首次被修改的 LSN」
// 之类的近似替代——那会让 redo_start_lsn 偏小或偏大，前者浪费 I/O，
// 后者漏 redo 直接丢数据。宁可显式标记未实现。
//
// ATT 是纯日志推导的，可以独立落地：它只需要知道每条记录的事务号与类型。
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "wal/format.h"
#include "wal/lsn.h"
#include "wal/result.h"
#include "wal/wal_engine.h"

namespace wal {

enum class TxnStatus : uint8_t {
    kActive,      // 已 BEGIN，未见 COMMIT/ABORT —— 崩溃后必须 UNDO
    kCommitted,   // 已 COMMIT —— 崩溃后只需 REDO
    kAborted,     // 已 ABORT，且已回滚完毕
};

// 事务在 ATT 中的状态。字段顺序与落盘的 ATT 条目一致（见 checkpoint）。
struct TxnState {
    Lsn first_lsn{kNullLsn};   // BEGIN 记录的 LSN
    Lsn last_lsn{kNullLsn};    // 最后一条日志的 LSN（Undo 的起点）
    Lsn commit_lsn{kNullLsn};  // COMMIT/ABORT 的 LSN；kNullLsn = 未结束
    TxnStatus status{TxnStatus::kActive};

    bool finished() const noexcept {
        return status != TxnStatus::kActive;
    }
};

struct AnalysisResult {
    // ATT：崩溃瞬间仍在进行中的事务。已结束的事务不保留——
    // 但调用方若需要 redo 全部已提交事务，可从 scan 结果自行推导。
    std::unordered_map<uint64_t, TxnState> active_txns;
    // 已提交事务的 COMMIT LSN，供 redo 阶段界定范围
    std::vector<Lsn> commit_lsns;
    // Undo 的起点 = 所有活跃事务 last_lsn 的最大值（max-recLSN）
    Lsn max_lsn{kNullLsn};
    // 扫描过的记录数
    uint64_t records_scanned{0};
    // 已识别的记录类型计数，供诊断
    uint64_t n_begin{0}, n_update{0}, n_commit{0}, n_abort{0}, n_clr{0};
    uint64_t n_other{0};
    // 出现 prev_lsn 链断裂的事务数（非零说明日志不完整，必须报错）
    uint64_t broken_chains{0};
    // scan 失败时的错误信息（空 = 扫描成功）。**必须显式检查**：
    // scan 失败时返回的 ATT 只有种子、缺增量，若调用方不检查这个字段，
    // 恢复会拿着残缺的 ATT 继续 Undo——把检查点之后才提交的事务也回滚掉。
    std::string scan_error;
};

// 从 [start_lsn, end) 重建 ATT。
//
// 语义约定：
//   · 事务的第一条可见记录不是 BEGIN（例如 BEGIN 已被 truncate 清除）
//     时，**不得**用 operator[] 凭空造出一个 first_lsn = kNullLsn 的条目——
//     那样 Undo 会从 kNullLsn 起步，等于什么都不回滚。必须显式计入
//     broken_chains 并跳过，让调用方知道日志不完整。
//   · COMMIT/ABORT 之后的事务不再留在 ATT，但 commit_lsns 会记录其 LSN。
//   · CLR 视为该事务的最后一条日志（Undo 的 no-op 语义由 Undo 阶段处理）。
AnalysisResult analyze(WalEngine& wal, Lsn start_lsn, Lsn end_lsn);

// 从检查点的 ATT **种子**出发重建 ATT。
//
// 这不是可选的便利功能，而是恢复路径的必需：检查点常常在有事务正在运行时
// 产生，那些事务的 BEGIN 早于扫描起点。没有种子时，Analysis 会把它们判成
// 「BEGIN 不在扫描区间内」→ broken_chains++ → 恢复被拒绝——而这是**正常
// 情况**，不是日志损坏。
//
// ARIES 的规定正是如此：Analysis 从检查点的事务表开始，而不是从零开始。
//
// 种子里的事务：
//   · first_lsn / last_lsn 来自检查点，随后由增量推进 last_lsn
//   · 其「上一条记录」期望值初始化为种子的 last_lsn，故增量链校验依然有效
//   · 不在种子、也不在增量里的事务，才算「BEGIN 不在区间内」
//   · **已结束（kCommitted/kAborted）的种子条目直接丢弃**；以 kActive 身份
//     出现却带非空 commit_lsn 的条目是自相矛盾的（检查点只应记录快照那一刻
//     仍未结束的事务），此时把原因写入 scan_error 并立即返回，由调用方拒绝
//     恢复——绝不在「该 Undo 还是该保留」上猜。
AnalysisResult analyze_seeded(WalEngine& wal,
                             const std::map<uint64_t, TxnState>& seed_att,
                             Lsn start_lsn, Lsn end_lsn);

// 校验 prev_lsn 链：每条记录的 prev_lsn 必须等于同事务上一条的 LSN。
// Analysis 阶段顺带做，成本几乎为零，能在 Redo 之前发现日志不完整。
Status verify_txn_chains(WalEngine& wal, Lsn start_lsn, Lsn end_lsn);

}  // namespace wal