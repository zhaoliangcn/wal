#pragma once
// checkpoint.h —— 检查点与 DPT 落盘
//
// 这解决的是当前**恢复正确性上唯一的硬缺口**：DPT 只存在于内存，跨重启
// 无法重建 redo 起点。现有的 redo/undo 实现只在进程内成立——
// 进程一重启，就不知道该从哪里开始重放。
//
// 检查点记录两张表：
//   ATT —— 未结束事务的 (txn_id, first_lsn, last_lsn)
//   DPT —— 脏页的 (page_id, recLSN)
//
// 两者都序列化进 CHECKPOINT_END 的 body。重启后从最后一条完整的
// CHECKPOINT_END 起做 Analysis，而不是从 LSN 0 扫全量日志——
// 全量扫描虽正确但 O(整份日志)，且随日志增长越来越慢。
#include <atomic>
#include <chrono>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <functional>
#include <map>

#include "wal/analysis.h"
#include "wal/buffer_pool.h"
#include "wal/redo.h"
#include "wal/result.h"
#include "wal/txn_registry.h"
#include "wal/wal_engine.h"

namespace wal {

// 序列化格式（CHECKPOINT_END 的 body）：
//
//   magic       uint32  'CKP1'
//   version     uint32
//   begin_lsn   uint64  对应的 CHECKPOINT_BEGIN 的 LSN
//   n_txn       uint32
//   n_pages     uint32
//   ATT 条目 × n_txn     : txn_id u64, first_lsn u64, last_lsn u64, status u8
//   DPT 条目 × n_pages   : page_id u64, rec_lsn u64
//
// ATT 按 txn_id 排序、DPT 按 page_id 排序：同样的状态必须序列化成同样的
// 字节，否则同一个检查点的 body 会因遍历顺序不同而变化，CRC 与幂等性
// 都无从谈起。
constexpr uint32_t kCheckpointMagic = 0x3150'4B43u;   // 'CKP1' 小端
constexpr uint32_t kCheckpointVersion = 1;

struct CheckpointData {
    Lsn begin_lsn{kNullLsn};                          // CHECKPOINT_BEGIN 的 LSN
    std::map<uint64_t, TxnState> att;        // 活跃事务（map 而非 unordered_map：快照有序，编码确定性）
    DirtyPageTable dpt;                                // 脏页表

    bool empty() const { return att.empty() && dpt.empty(); }
};

// 编解码。失败返回错误——检查点损坏必须显式暴露，不能静默退回「从头扫」。
Result<std::vector<std::byte>> encode_checkpoint(const CheckpointData& d);
Result<CheckpointData> decode_checkpoint(const std::vector<std::byte>& body);

// 从 BufferPool 采集 DPT。
//
// 关键：必须在**刷脏页之前**采集。刷盘会清掉 rec_lsn（它已被上报给调用方），
// 之后再采就只剩已刷的页，恢复时会把它们漏掉。
//
// 另外，采集到的 rec_lsn 就是这些页的 redo 起点候选，所以它必须早于任何
// 可能损坏该页的更新——这正是 BufferPool 在首次变脏时捕获它的原因。
DirtyPageTable collect_dpt(const BufferPool& pool);

// ATT 的来源。由 `create_checkpoint` 在 **CHECKPOINT_BEGIN 已落日志之后** 调用。
//
// 为什么必须是回调而不是一个已经算好的 map：ATT 的采集点必须晚于
// CHECKPOINT_BEGIN 的 LSN。理由见 `create_checkpoint` 的说明。
using AttProvider =
    std::function<std::map<uint64_t, TxnState>(WalEngine&)>;

// 写一个检查点。
//
// 顺序要求（ARIES 的 checkpoint write-ahead 规则）：
//   1. append CHECKPOINT_BEGIN
//   2. **采集 ATT + DPT**   ← 必须晚于第 1 步
//   3. append CHECKPOINT_END（携带采集到的两张表）
//   4. flush(CHECKPOINT_END)   ← 必须持久化，否则重启后找不到它
//   5. 刷脏页（此时 CHECKPOINT_END 已落盘，恢复时可从它开始）
//
// **第 2 步晚于第 1 步是正确性要求，不是风格问题。**
//
// 设 CHECKPOINT_BEGIN 的 LSN 为 K。若在 append 它**之前**采集 ATT：
//
//     t0  采集 ATT —— 事务 T 还不在表里
//     t1  T 的 BEGIN 落日志，LSN = L < K
//     t2  append CHECKPOINT_BEGIN，LSN = K
//
// 恢复时 Analysis 从 `K + 1` 开始扫（检查点已快照过 ATT/DPT，不必重扫自己），
// 于是 T 的 BEGIN（L < K）**永远不会被扫到**；而检查点的 ATT 里又没有 T。
// 恢复认为「没有活跃事务」→ 不 Undo → **T 的未提交改动留在页上变成可见数据**。
// 这个窗口从采集时刻一直延伸到 BEGIN 落盘，覆盖 `collect_dpt()` 与编码的耗时，
// 不是几条指令的窄缝。
//
// 若在 BEGIN **之后**采集，三种情况都安全：
//   · T 的记录 LSN < K  → 采集点更晚，必然已看到 T
//   · T 的记录在 [K, 采集点] → 采集点更晚，必然已看到 T
//   · T 的记录在采集点之后 → LSN > K，落在 Analysis 的扫描范围内
//
// 若在 3 与 4 之间崩溃，重启会忽略这条不完整的检查点（没有 END 或 END 未
// 持久化），Analysis 从更早的检查点开始——正确，只是慢一点。
//
// 不能把顺序倒过来：若先刷页后写 END，崩溃后 END 里的 DPT 描述的是刷盘
// **之后**的状态，而页已经写完了，redo 起点会算错。
Result<Lsn> create_checkpoint(WalEngine& wal, BufferPool& pool,
                              const AttProvider& att_provider);

// 便捷重载：ATT 取自 `wal.txn_registry()`。
// 采集时机由 `create_checkpoint` 保证正确（见上）。
Result<Lsn> create_checkpoint(WalEngine& wal, BufferPool& pool);

// 显式 ATT 重载：供测试与手工构造检查点使用。
//
// **调用方自己保证采集时机**：传入的 ATT 必须是在对应的 CHECKPOINT_BEGIN
// 落盘之后采集的，否则就会重现上面描述的未提交数据泄漏。生产路径请用两参数
// 重载。
Result<Lsn> create_checkpoint(WalEngine& wal, BufferPool& pool,
                              const std::map<uint64_t, TxnState>& att);

// 周期检查点：后台线程执行，调用方只负责「请求」与「等待」。
//
// ## 为什么刷页可以移出检查点关键路径
//
// 教科书式检查点要求「在 BEGIN 与 END 之间刷完脏页」，理由是让 DPT 变小、
// redo 起点变高。但**正确性**其实不依赖它——依赖的是 redo 起点的下界：
//
//     redo 起点 = (DPT 为空) ? CHECKPOINT_BEGIN
//                          : min(DPT 中所有 recLSN, CHECKPOINT_BEGIN)
//
// 有了这个下界，「检查点时脏的页」要么在 DPT 里（会被 redo 覆盖），要么已经
// 刷盘（无需 redo）；「检查点之后才变脏的页」其 recLSN 必然 > 检查点起点，
// 必然被 redo 覆盖。所以在检查点里刷页纯粹是**减少 redo 范围的优化**，
// 不是正确性要求。既然如此，就该把它移出关键路径，让检查点不阻塞写入。
//
// ## worker 循环的实现约束（实测踩坑，勿改）
//
// worker 回到 `cv_.wait_for(lk, ...)` 时，`lk` 必须**仍然持有** mutex。
// 若在迭代末尾 `lk.unlock()`，下一轮 `wait_for` 就得重新加锁——这个
// 「解锁后由 wait_for 重新加锁」的组合在本机 MSVC STL 上稳定 0xC0000409
// （cl 14.38 / cl 14.44 / clang++ 22 表现一致，故与编译器无关，是标准库
// 实现的问题）。复现与二分见 `tests/cvworker_probe.cpp`。
class CheckpointManager {
public:
    CheckpointManager(WalEngine& wal, BufferPool& pool);
    ~CheckpointManager();

    CheckpointManager(const CheckpointManager&) = delete;
    CheckpointManager& operator=(const CheckpointManager&) = delete;

    // 请求一次检查点。已经在进行中或已有待办请求时返回错误（不排队）——
    // 排队会让调用方无法知道自己的请求是否被吞掉。
    Status request_checkpoint();

    // 等待当前/待办的检查点结束。超时返回错误。
    Status wait_for_idle(int timeout_ms);

    // 启动周期性检查点。周期过短会与写入争 IO，故下限不做限制，由调用方负责。
    Status start_periodic(int interval_ms);
    Status stop();

    size_t checkpoints_completed() const;
    size_t checkpoints_failed() const;
    // 最近一次失败的描述（成功时不更新）。后台线程的异常绝不能逃逸——
    // 逃逸出去会 std::terminate 直接杀掉进程，调用方只看到「进程崩了」。
    std::string last_error() const;

private:
    void worker();
    // 按需启动后台线程（调用方须持有 mutex_）
    void ensure_worker_locked();

    WalEngine& wal_;
    BufferPool& pool_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::thread thread_;
    bool stop_{false};
    bool busy_{false};
    bool pending_{false};
    bool started_{false};
    int interval_ms_{0};
    size_t completed_{0};
    size_t failed_{0};
    std::string last_error_;
};

// 找到最后一条完整的 CHECKPOINT_END 并解码。
//
// 「从未有过检查点」用 *found == false 表示，**不是**错误。不要用
// `Err("")` 表示——Result::ok() 的实现是 `error_.empty()`，故
// `Err("")` 与 `Ok(...)` 无法区分。这是 Result 类型的一个固有陷阱。
//
// 损坏的检查点则返回 ok()==false 且 error 非空：不能把它当「没有检查点」，
// 那会让调用方以为恢复是干净的。
Result<CheckpointData> find_last_checkpoint(WalEngine& wal, Lsn end_lsn,
                                            bool* found);

// 完整的恢复流程：Analysis → Redo → Undo。
//
// 从最后一条检查点开始（没有则从 1），重建 ATT 与 DPT，重放到崩溃点，
// 然后回滚所有未提交事务。**这才是跨重启可用的恢复**——
// 直接调 analyze(1, end) 得到的 DPT 是空的，redo 起点无从谈起。
struct RecoveryReport {
    Lsn analysis_start{kNullLsn};
    bool used_checkpoint{false};
    size_t active_at_start{0};
    size_t dpt_pages_at_start{0};
    RedoResult redo;
    UndoResult undo;
    size_t checkpoints_scanned{0};
};
Result<RecoveryReport> recover(WalEngine& wal, BufferPool& pool);

// 四维截断的最小实现：只考虑「检查点 redo 起点」与「活跃事务 first_lsn」。
//
// **这是有意的部分实现**。复制侧（shipper）与备份侧的截断水位未知，
// 返回值只能保证「不截断掉本进程仍需要的日志」——对于同一目录单进程使用
// 是安全的，但不能宣称「WAL 可以被回收」。复制与备份未实现前，
// 任何隐式回收都是数据丢失。
Result<Lsn> compute_truncate_lsn(WalEngine& wal,
                                 const CheckpointData* last_ckpt);

}  // namespace wal