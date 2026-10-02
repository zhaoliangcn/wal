#pragma once
// wal_engine.h —— WAL 引擎门面 API：append / flush / scan / truncate
#include <atomic>
#include <memory>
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

    // 截断：移除所有 lsn >= 给定值的记录。
    // 完全落在范围内的整段会被删除；跨越段边界时截断边界段的尾部。
    // 若截断点落在历史段（当前段被清空），返回错误并要求调用方重新 open()。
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
};

}  // namespace wal
