#pragma once
// lsn_allocator.h —— 原子 LSN 分配器（relaxed 足够：顺序由计数器本身保证）
#include <atomic>

#include "wal/lsn.h"

namespace wal {

class LsnAllocator {
public:
    Lsn allocate() noexcept {
        return next_lsn_.fetch_add(1, std::memory_order_relaxed);
    }

    Lsn peek() const noexcept {
        return next_lsn_.load(std::memory_order_relaxed);
    }

    // 恢复场景：重置起始 LSN
    void reset(Lsn start) noexcept {
        next_lsn_.store(start, std::memory_order_relaxed);
    }

private:
    std::atomic<Lsn> next_lsn_{1};
};

}  // namespace wal
