#pragma once
// retention.h —— WAL 保留策略（段回收 / 四维截断）
//
// ## 要解决的问题
//
// `truncate()` 只能被动调用，WAL 目录会无限增长。真正的「可以删到哪」
// 由四个维度共同决定：
//
//   1. 检查点 redo 起点 —— 删多了，重启后无从重放
//   2. 活跃事务 first_lsn —— 删多了，Undo 的 prev_lsn 链断了
//   3. **复制水位** —— 删多了，从库缺日志
//   4. **备份水位** —— 删多了，备份基线不完整
//
// 维度 1、2 已实现（见 checkpoint.cpp 的 compute_truncate_lsn）。维度 3、4
// 的消费者：`WalShipper`（见 wal_shipper.h）。维度 4（备份/归档）仍只有
// 水位登记接口、没有真实工具，因此备份侧仍需部署方自己维护水位。
//
// ## 最关键的一条：未知 ≠ 无需求
//
// 消费者未注册时，它的真实水位是**未知**，不是 0。若把「未知」当成 0，
// 截断水位就只由维度 1、2 决定 —— 于是日志在「复制刚接上但还没确认任何
// LSN」的窗口里被删掉，从库永久缺日志，且**没有任何报错**。
//
// 所以本文件的默认行为是：**没有注册任何外部消费者时，什么都不回收**
// （返回 kNullLsn）。想回收必须显式声明：
//
//   · `set_allow_unregistered_reclaim(true)` —— 确认本部署无复制/备份
//   · 或 `register_consumer()` —— 有消费者，由它报水位
//
// ## 第二个关键点：不能把检查点自己删掉
//
// 检查点记录在 WAL 里。删掉它所在的段，`recover()` 就找不到任何检查点，
// 会直接失败（见 recover() 的 "no checkpoint found"）。所以回收必须**保护
// 最后一条检查点所在的段**——即使 redo 起点比它更早。这条很容易漏，因为
// 直觉上「redo 起点之前的都能删」。
//
// ## 删除是滞后操作
//
// 回收只删「完全落在截断水位之下」的整段，且保留至少 `min_segments` 段。
// 保留窗口防止「刚删完又要重放」的抖动，也保证磁盘占用不会归零后又暴涨。
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "wal/checkpoint.h"
#include "wal/result.h"
#include "wal/wal_engine.h"

namespace wal {

// 需要持续保有 WAL 的外部消费者
enum class WalConsumer {
    kReplication,   // 复制 / shipper
    kBackup,        // 备份 / 归档基线
};

const char* consumer_name(WalConsumer c);

// 外部消费者的水位登记处。
//
// 消费者注册后调用 advance(required_lsn) 报进度；required_lsn 含义是
// 「我需要的最低 LSN」，只应单调不减（水位只会往前推）。倒退会被拒绝——
// 那通常意味着消费者自己出了问题，静默接受会让水位回退，从而提前删日志。
class RetentionRegistry {
public:
    struct Entry {
        std::string name;
        Lsn required{kNullLsn};
        bool advanced{false};   // 是否报过具体水位
    };

    // 注册消费者。重复注册同名者会替换（消费者重启的常见情形）。
    Status register_consumer(WalConsumer c, std::string name);
    Status unregister_consumer(WalConsumer c);

    // 报水位。必须单调不减；倒退返回错误。
    Status advance(WalConsumer c, Lsn required);

    bool has(WalConsumer c) const;
    Entry get(WalConsumer c) const;

    // 未注册任何外部消费者时，是否允许回收。
    // 默认 false —— 见文件头「未知 ≠ 无需求」。
    void set_allow_unregistered_reclaim(bool allow);
    bool allow_unregistered_reclaim() const;

private:
    mutable std::mutex mutex_;
    std::map<WalConsumer, Entry> entries_;
    bool allow_unregistered_{false};
};

// 计算「可以截断到」的 LSN。
//
// 返回 kNullLsn 表示**现在不能截断任何日志**（例如：没有检查点、没有注册
// 外部消费者、或检查点的 redo 起点就是文件开头）。调用方必须把它当成
// 「什么都别删」，而不是 0。
Result<Lsn> compute_reclaim_lsn(WalEngine& wal,
                                 const RetentionRegistry& registry);

// 该 LSN 是否安全地被完整保有（含检查点所需的 redo 起点）。
// last_ckpt 为 nullptr 表示当前没有检查点。
Result<Lsn> reclaim_protect_lsn(WalEngine& wal,
                                const RetentionRegistry& registry,
                                const CheckpointData* last_ckpt);

struct ReclaimOptions {
    // 至少保留这么多段。防止「刚删完又要重放」的抖动。
    size_t min_segments{2};
    // 至少保留这么多字节（所有段的 valid_bytes 之和）。
    uint64_t min_bytes{64ULL * 1024 * 1024};
    // 是否真的删文件。false 时只报告计划（dry-run），用于诊断。
    bool dry_run{false};
};

struct ReclaimReport {
    Lsn truncate_to{kNullLsn};       // 实际/计划的截断水位
    size_t segments_deleted{0};      // 已删除的段文件数
    size_t bytes_freed{0};
    bool blocked{false};             // 因水位不足而未做任何事
    std::string blocked_reason;
    std::vector<uint64_t> deleted_seg_nos;
};

// 执行回收：截断 + 删除不再需要的整段。
//
// 与 compute_reclaim_lsn 的区别在于它会**同时保护检查点本身**
// （reclaim_protect_lsn）：即使 redo 起点很早，也不能删掉最后一条检查点
// 所在的段。
Result<ReclaimReport> reclaim_segments(WalEngine& wal,
                                       const RetentionRegistry& registry,
                                       const ReclaimOptions& opts);

}  // namespace wal