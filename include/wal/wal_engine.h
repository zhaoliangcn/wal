#pragma once
// wal_engine.h —— WAL 引擎门面 API：append / flush / scan / truncate
#include <atomic>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

#include "wal/flush_coordinator.h"
#include "wal/format.h"
#include "wal/lsn_allocator.h"
#include "wal/segment_manager.h"

namespace wal {

struct WalOptions {
    std::string dir{"data/wal"};
    // 单段文件的字节容量上限；0 表示用 kDefaultSegmentCapacity（64MB）。
    // 当前段剩余空间不足时自动滚动到新段。
    uint64_t segment_capacity{0};
};

// 每引擎一份的活跃事务表。定义见 txn_registry.h。
class TxnRegistry;

class WalEngine {
public:
    explicit WalEngine(WalOptions opts);
    ~WalEngine();

    Status open();

    // 追加一条记录：分配 LSN → 序列化 → 推入 stripe（不等待持久化）
    Result<Lsn> append(RecordType type, uint64_t txn_id, Lsn prev_lsn,
                       std::vector<std::byte> body);

    // 等待 durable_lsn >= lsn（组提交等待者）
    Status flush(Lsn lsn);

    // 读出 [start, end) 范围内的记录
    Result<std::vector<WalRecord>> scan(Lsn start, Lsn end) const;

    // scan 的流式版本：逐条交给 sink，不物化整个区间。恢复路径
    // （analysis / redo / find_last_checkpoint）必须用它——面对整份日志时
    // 全量物化是 OOM 风险。sink 返回非 Ok 即中止并向上传播错误。
    // 返回成功交付的记录数。
    Result<size_t> scan_stream(Lsn start, Lsn end,
                               const SegmentManager::RecordSink& sink) const;

    // 截断：移除所有 lsn >= 给定值的记录。
    // 完全落在范围内的整段会被删除；跨越段边界时截断边界段的尾部。
    // 若截断点落在历史段（当前段被清空），返回错误并要求调用方重新 open()。
    //
    // ⚠️ 截断会把 LSN 空间回绕。页缓存里遗留的 page_lsn/rec_lsn 属于旧纪元，
    // 必须同步清理——持有 BufferPool 的调用方请用 `truncate_wal(wal, pool, lsn)`
    // （checkpoint.h），它会先刷脏页、截断后清理页元数据。本函数单独使用时
    // 只保证 WAL 自身一致，不保证外部页缓存状态可用。
    Status truncate(Lsn lsn);

    // 保留策略专用：丢弃**头部**所有 last_lsn < lsn 的整段（段粒度）。
    // 与 truncate() 方向相反——truncate 删尾部，这个删最老的段。
    // 返回实际删除的段数。
    Result<size_t> discard_before(Lsn lsn);

    // 段目录快照（按 seg_no 升序），供测试与诊断
    std::vector<wal::SegmentInfo> segment_list() const;

    // 读取统计：历史段索引的命中 / 未命中次数，反映恢复的读放大。
    SegmentManager::ReadStats read_stats() const;

    // 打开时恢复：返回文件末尾 LSN，用于重置 LSN 分配器
    Result<Lsn> recover();

    // durable_lsn / next_lsn 在未 open() 时也可安全调用：
    // coordinator_ 为空时 durable_lsn 返回 0（无任何已持久化记录）。
    Lsn durable_lsn() const noexcept {
        return coordinator_ ? coordinator_->durable_lsn() : Lsn{0};
    }
    Lsn next_lsn() const noexcept { return allocator_.peek(); }
    bool is_open() const noexcept { return static_cast<bool>(coordinator_); }

    // 本引擎的段目录（= 构造时 WalOptions::dir）。
    // 归档 / 备份这类只读工具需要定位源段文件。让调用方另传一份路径是
    // 更差的设计：两份路径不一致时工具会静默读错目录，而唯一能发现它的
    // 时机是「归档出来的 LSN 与引擎对不上」——已经晚了。
    const std::string& dir() const noexcept { return segments_.dir(); }

    // 本引擎的活跃事务表。
    //
    // **刻意是每引擎一份，而不是进程全局单例**：
    //   · 同一进程里可能开着多个 WAL（多库/多租户）。检查点 A 绝不能把
    //     引擎 B 的事务写进自己的 ATT —— 否则恢复 A 时会去回滚 B 的日志，
    //     而那些 LSN 在 A 里根本不存在。
    //   · 全局表还会跨实例泄漏：一个引擎 close() 后残留的僵尸事务会让
    //     下一次检查点记下一个「永远活跃」的事务。
    TxnRegistry& txn_registry() noexcept { return *registry_; }
    const TxnRegistry& txn_registry() const noexcept { return *registry_; }

    // ---- 恢复模式 ------------------------------------------------------
    //
    // 恢复必须与写入**互斥**，否则会出现一类静默的数据损坏：
    //
    //   恢复在 T0 取 end = next_lsn()，据此判定「事务 T 在崩溃瞬间仍活跃」
    //   （它出现在检查点 ATT 或 [start, end) 的增量里）
    //   与此同时 T 提交，COMMIT 拿到 LSN > end
    //   恢复随后沿 T 的链做 Undo、写 CLR —— **把一个已经提交成功的���务改回去**
    //
    // 而客户端拿到的 commit() 返回值是 OK。没有报错、没有告警，数据没了。
    //
    // 与其让调用方「自觉不要在恢复时写入」，不如把这条约束变成**结构性**的：
    // 恢复期间 append / truncate / discard_before 直接返回错误。
    //
    // `recover(wal, pool)` 内部会自动进入/退出恢复模式；这里暴露出来是为了
    // 让调用方（以及测试）能显式地、可预测地控制这个窗口。
    Status begin_recovery();
    void end_recovery() noexcept;
    bool in_recovery() const noexcept {
        return recovering_.load(std::memory_order_acquire);
    }

    // 恢复**自身**也要写日志（Undo 的 CLR 与 ABORT）。持此作用域期间，
    // 当前线程的 append 被放行。
    //
    // 必须是**线程局部**而不是一个全局/计数器标志：若用计数器，另一线程在
    // 作用域生效期间也会被放行，守卫就形同虚设 —— 那正是它要防的事。
    class RecoveryWriterScope {
    public:
        // 参数只用于表明调用点与哪个引擎相关；enter/exit 都是 static，
        // 状态在 TLS 里，不需要持有引擎引用（留着会触发
        // -Wunused-private-field）。
        explicit RecoveryWriterScope(WalEngine&) { enter(); }
        ~RecoveryWriterScope() { exit(); }
        RecoveryWriterScope(const RecoveryWriterScope&) = delete;
        RecoveryWriterScope& operator=(const RecoveryWriterScope&) = delete;

    private:
        static void enter();
        static void exit();
    };

private:
    // 线程 → stripe 映射
    static size_t stripe_for_this_thread();

    WalOptions opts_;
    SegmentManager segments_;
    std::unique_ptr<FlushCoordinator> coordinator_;
    LsnAllocator allocator_;
    // 前置声明 + unique_ptr：避免 wal_engine.h → txn_registry.h →
    // analysis.h → wal_engine.h 的循环包含。
    std::unique_ptr<TxnRegistry> registry_;
    std::atomic<bool> recovering_{false};

    // ---- 维护窗口闸门 --------------------------------------------------
    //
    // `append()` 持**共享**锁跨越「分配 LSN + push 进 ring」；
    // `truncate()` / `recover()` 持**独占**锁跨越
    // stop → 改状态 → 重开段 → 重置分配器 → start 的整段窗口。
    //
    // 没有它时存在假持久化：某线程在 `stop_and_join()` 之前成功 push，
    // `append()` 返回 Ok(lsn)，随后维护流程把这条 ring 残留丢弃并
    // `allocator_.reset(file_end+1)` 复用同一个 LSN。原调用方之后
    // `flush(lsn)` 可能因为新记录占用同一 LSN 而返回 OK——它的数据从未落盘。
    //
    // 锁序：append_gate（事务/检查点用）→ maintenance_gate_。
    // truncate/recover 先取 append_gate 独占、再取本闸门，顺序一致；
    // 事务在 update/commit 里先取 append_gate 共享，再经 append() 取本闸门
    // 共享。不会出现「持 maintenance 等 append_gate」的逆序。
    std::shared_mutex maintenance_gate_;
    // 写线程是否接受新记录。在维护窗口内置 false，**在分配 LSN 之前**检查。
    // 仅靠 coordinator_->running() 不够：running 只在 stop 之后才变 false，
    // 而 stop 之前的 append 会被之后的 reset 丢弃。
    std::atomic<bool> accepting_{false};
    // 诊断开关（**仅供测量，roadmap 2.2 的评估**）：WAL_DIAG_NO_MAINT_GATE=1
    // 时 append 跳过 maintenance_gate_ 的共享锁，用来量化「这把锁在热路径上
    // 占多少」。不要在任何其它场合打开：
    //   · 跳过之后，「检查 accepting_」与「分配 LSN + push」不再是一个原子段，
    //     维护窗口（truncate / recover）期间调 append 可能拿到随后被丢弃的
    //     LSN —— 正是这把锁要防的假持久化。
    //   · 只有「单线程、测量期间不发生 truncate/recover」的基准是安全的。
    // 构造时读一次（与 WAL_READ_UNBUFFERED 同口径）：运行期翻转没有意义，
    // 一个进程只能对应一种测量口径。启用时在 stderr 报警。
    bool diag_skip_maint_gate_{false};
};

}  // namespace wal
