#pragma once
// bench_fixture.h —— 基准的可复用构件：清目录、页存储计数器、单个事务
//
// 抽出来的原因：在线场景（吞吐/延迟/并发）与恢复场景都要「跑一个真实的
// 事务」和「维护页内容影子副本」。两份实现迟早会漂移，届时两种场景的
// 工作负载就不再可比——而基准的全部意义就在于可比。
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "bench/bench_common.h"
#include "wal/buffer_pool.h"
#include "wal/lock_manager.h"
#include "wal/transaction.h"
#include "wal/wal_engine.h"

namespace walbench {

// 清空基准目录。**要求真的删掉了**：一次静默失败会让本轮测量跑在上一轮
// 残留的数据上，数字看着正常，含义却是错的。
inline bool wipe_dir(const std::string& dir, std::string* err) {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    if (ec) {
        *err = "cannot clean " + dir + ": " + ec.message();
        return false;
    }
    return true;
}

// 收尾清目录。带 --keep 时保留，便于事后用分析工具复查。
inline void cleanup_dir(const std::string& dir, bool keep) {
    if (keep) return;
    std::string err;
    if (!wipe_dir(dir, &err)) {
        std::fprintf(stderr, "bench: warning: %s\n", err.c_str());
    }
}

// 在 FilePageStore 外面加一层计数器：页缓存命中率由它算出来。
//
// 为什么需要垫一层：BufferPool 不暴露 hit/miss 计数，而命中率是 §11.3
// 要求的指标之一。这里借「缺页时必然向 PageStore 读一次」这一事实统计
// 缺页次数——命中率 = 1 - 缺页次数 / 更新次数。分母取更新次数是成立的：
// 每次 update 恰好访问一个页帧，且只有该访问会触发载入。
class CountingStore : public wal::PageStore {
public:
    explicit CountingStore(std::string path) : inner_(std::move(path)) {}

    Status read(wal::PageId id, std::vector<std::byte>& out) override {
        reads_.fetch_add(1, std::memory_order_relaxed);
        return inner_.read(id, out);
    }
    Status write(wal::PageId id,
                      const std::vector<std::byte>& data) override {
        writes_.fetch_add(1, std::memory_order_relaxed);
        return inner_.write(id, data);
    }
    Status sync() override {
        syncs_.fetch_add(1, std::memory_order_relaxed);
        return inner_.sync();
    }

    uint64_t reads() const { return reads_.load(std::memory_order_relaxed); }
    uint64_t writes() const { return writes_.load(std::memory_order_relaxed); }
    uint64_t syncs() const { return syncs_.load(std::memory_order_relaxed); }

private:
    wal::FilePageStore inner_;
    std::atomic<uint64_t> reads_{0};
    std::atomic<uint64_t> writes_{0};
    std::atomic<uint64_t> syncs_{0};
};

// 跑一个事务，返回**提交段**耗时（微秒）。
//
// shadow 是页内容的影子副本，按页号索引（下标 0 留空）。它让 before-image
// 与页上真实内容一致——引擎并不校验这一点，随便传旧值也能跑，但那样测的
// 是「不受约束的写」，与真实调用方的行为不符。
//
// 页号从 first_page 起、shadow 用**局部下标**（1..pages）：并发场景下每个
// 写者只碰自己的页区间，局部下标让他们不必共享一个大数组。
inline Status run_one_txn_offset(wal::WalEngine& wal,
                                      wal::BufferPool& pool,
                                      wal::LockManager* locks,
                                      std::vector<std::vector<std::byte>>* shadow,
                                      wal::PageId first_page, size_t pages,
                                      size_t updates, Rng* rng, uint64_t* value,
                                      double* commit_us) {
    const Result<uint64_t> tid = wal::allocate_txn_id();
    if (!tid.ok()) return Status::Err(tid.error());

    // 单线程场景传 nullptr（无锁事务），并发场景传 LockManager。
    // 两条路径共用本函数，避免两种场景的工作负载悄悄分叉。
    std::unique_ptr<wal::Transaction> txn;
    if (locks != nullptr) {
        txn.reset(new wal::Transaction(wal, pool, tid.value(), *locks));
    } else {
        txn.reset(new wal::Transaction(wal, pool, tid.value()));
    }

    Status st = txn->begin();
    for (size_t i = 0; st.ok() && i < updates; ++i) {
        const size_t local = 1 + rng->below(pages);
        const wal::PageId page = first_page + (local - 1);
        const uint32_t off =
            static_cast<uint32_t>(rng->below(wal::kPageSize / 8) * 8);
        std::byte before[8];
        std::memcpy(before, (*shadow)[local].data() + off, sizeof(before));
        const uint64_t next = ++(*value);
        std::byte after[8];
        std::memcpy(after, &next, sizeof(after));
        st = txn->update(page, off, before, sizeof(before), after);
        if (st.ok()) {
            std::memcpy((*shadow)[local].data() + off, after, sizeof(after));
        }
    }
    if (!st.ok()) return Status::Err("update: " + st.error());

    const Clock::time_point t0 = Clock::now();
    st = txn->commit();
    const Clock::time_point t1 = Clock::now();
    if (!st.ok()) return Status::Err("commit: " + st.error());
    if (commit_us != nullptr) *commit_us = us_between(t0, t1);
    return Status::Ok();
}

// 页号从 1 起的单线程版本（最常见的情形）。
inline Status run_one_txn(wal::WalEngine& wal, wal::BufferPool& pool,
                               wal::LockManager* locks,
                               std::vector<std::vector<std::byte>>& shadow,
                               size_t universe, size_t updates, Rng* rng,
                               uint64_t* value, double* commit_us) {
    return run_one_txn_offset(wal, pool, locks, &shadow, 1, universe, updates,
                              rng, value, commit_us);
}

}  // namespace walbench
