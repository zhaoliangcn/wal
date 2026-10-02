#pragma once
// wal_ring_buffer.h —— MPSC 无锁环形缓冲区（每个 stripe 一个）
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "wal/lsn.h"

namespace wal {

struct PendingEntry {
    Lsn lsn{0};
    std::vector<std::byte> data;
};

template <size_t Capacity>
class WalRingBuffer {
    static_assert((Capacity & (Capacity - 1)) == 0, "must be power of 2");

    struct Slot {
        std::atomic<uint64_t> seq{0};
        Lsn lsn{0};
        std::vector<std::byte> data;
    };

public:
    WalRingBuffer() {
        // Vyukov 算法：槽位 seq 初始化为自身逻辑索引
        for (size_t i = 0; i < Capacity; ++i) {
            slots_[i].seq.store(i, std::memory_order_relaxed);
        }
    }

    // 生产者：无锁写入；缓冲区满返回 false
    bool try_push(Lsn lsn, const std::vector<std::byte>& data) {
        uint64_t pos = write_pos_.load(std::memory_order_relaxed);
        for (;;) {
            Slot& slot = slots_[pos & mask_];
            uint64_t seq = slot.seq.load(std::memory_order_acquire);
            intptr_t diff = static_cast<intptr_t>(seq) -
                            static_cast<intptr_t>(pos);

            if (diff == 0) {
                if (write_pos_.compare_exchange_weak(
                        pos, pos + 1, std::memory_order_relaxed)) {
                    slot.data = data;  // 拷贝
                    slot.lsn = lsn;
                    slot.seq.store(pos + 1, std::memory_order_release);
                    return true;
                }
            } else if (diff < 0) {
                return false;  // 缓冲区满
            } else {
                pos = write_pos_.load(std::memory_order_relaxed);
            }
        }
    }

    // 消费者（单线程 FlushCoordinator）：批量取出已发布条目
    size_t drain(std::vector<PendingEntry>& out) {
        size_t count = 0;
        uint64_t rpos = read_pos_.load(std::memory_order_relaxed);
        uint64_t wpos = write_pos_.load(std::memory_order_acquire);

        while (rpos < wpos) {
            Slot& slot = slots_[rpos & mask_];
            if (slot.seq.load(std::memory_order_acquire) != rpos + 1) {
                break;  // 生产者尚未发布
            }
            PendingEntry entry;
            entry.lsn = slot.lsn;
            entry.data = std::move(slot.data);
            out.push_back(std::move(entry));
            slot.seq.store(rpos + Capacity, std::memory_order_release);
            ++rpos;
            ++count;
        }
        read_pos_.store(rpos, std::memory_order_release);
        return count;
    }

private:
    alignas(64) std::atomic<uint64_t> write_pos_{0};
    alignas(64) std::atomic<uint64_t> read_pos_{0};
    std::array<Slot, Capacity> slots_{};
    static constexpr uint64_t mask_ = Capacity - 1;
};

}  // namespace wal
