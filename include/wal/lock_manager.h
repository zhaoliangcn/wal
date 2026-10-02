#pragma once
// lock_manager.h —— 行级（字节区间）锁与死锁避免
//
// ## 为什么必须有锁，而不是「恰好够用」
//
// 两个事务并发更新同一页会**静默丢更新**，而且不只是丢数据：
//
//   T1 读到 P[0..4)="AAAA"，写入 before="AAAA" after="BBBB"
//   T2 读到 P[0..4)="AAAA"（T1 还没提交），写入 before="AAAA" after="CCCC"
//   T1 commit → 页 = "BBBB"
//   T2 commit → 页 = "CCCC"，T1 的改动凭空消失
//
// 更糟的是 T1 abort：Undo 把 T1 的 before-image "AAAA" 写回，会**覆盖掉
// T2 已提交的 "CCCC"**。这叫「回滚销毁别人的提交」，比丢更新严重得多——
// 它是静默的数据损坏，且事后无从察觉。
//
// 所以锁不是性能优化，是正确性前提。
//
// ## 死锁避免：严格全局定序（strict ordering）
//
// 采用「按 (page_id, offset) 升序获取」：每个事务记住所持有的最大锁位置，
// 请求更低位置的锁直接拒绝。这从根上排除死锁，代价是调用方必须按序申请。
//
// 为什么不做等待图 + 死锁检测（wait-for graph）？那需要每个等待边一次
// 图搜索，还要处理「检测到环 → 选牺牲者 → 撤销其已做的修改」，代价与
// 复杂度都远高于定序，且定序在实践中的冲突率并不更高——页面访问顺序
// 本来就常是有序的。若未来实测定序成为瓶颈，再引入 wound-wait 等
// 无需撤销的方案，而不是检测 + 撤销。
//
// **明确的限制**：拒绝 = 报错，不是阻塞等待。调用方应重启整个事务。
// 事务执行期只允许追加 WAL，不允许回滚已写的日志，因此无法像数据库那样
// 「撤销到 savepoint 再重试」。
#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "wal/lsn.h"
#include "wal/result.h"

namespace wal {

enum class LockMode {
    kShared,    // 多个事务可同时持有
    kExclusive, // 独占
};

// 字节区间锁：[offset, offset + len)。len > 0。
struct LockKey {
    PageId page{kInvalidPageId};
    uint32_t offset{0};
    uint32_t len{0};

    bool operator==(const LockKey& o) const noexcept {
        return page == o.page && offset == o.offset && len == o.len;
    }
    // 排序键：严格按此升序定序。重叠判定另算，不能用此键。
    std::tuple<PageId, uint32_t> order() const noexcept {
        return std::make_tuple(page, offset);
    }

    bool overlaps(const LockKey& o) const noexcept {
        if (page != o.page) return false;
        const uint64_t a1 = offset, a2 = offset + static_cast<uint64_t>(len);
        const uint64_t b1 = o.offset, b2 = o.offset + static_cast<uint64_t>(o.len);
        return a1 < b2 && b1 < a2;
    }
};

struct HeldLock {
    LockKey key;
    LockMode mode{LockMode::kExclusive};
    Lsn acquired_at{kNullLsn};   // 取得该锁时的 WAL 位置，供诊断
};

class LockManager {
public:
    LockManager() = default;

    // 按严格升序获取一把锁。
    //
    // 失败原因有两种，错误信息里区分：
    //   · order  —— 请求位置低于本事务已持有的最大位置（死锁预防）
    //   · conflict —— 与其他事务持有的锁冲突（真正的锁等待）
    // 两者都是**立即报错，不阻塞**。
    Status lock(uint64_t txn_id, const LockKey& key, LockMode mode, Lsn at_lsn);

    // 释放某事务的全部锁。commit / abort 时调用。
    // 幂等：释放未持有的锁不报错。
    void unlock_all(uint64_t txn_id);

    // 诊断：某事务当前持有哪些锁
    std::vector<HeldLock> held_by(uint64_t txn_id) const;

    // 诊断：与给定区间冲突的所有持有者
    std::vector<std::pair<uint64_t, HeldLock>> conflicting_with(
        const LockKey& key, uint64_t exclude_txn) const;

    size_t total_locks() const;
    size_t txn_count() const;
    // 持锁的事务数（txn_count 的同义方法，保留单一命名供测试使用）
    size_t locked_txns() const { return txn_count(); }

private:
    mutable std::mutex mutex_;
    // txn_id → 该事务持有的锁（内部按 order() 升序）
    std::map<uint64_t, std::vector<HeldLock>> locks_;
};

}  // namespace wal