#pragma once
// lsn.h —— 64 位 LSN，直接映射到段文件与偏移
#include <cstdint>
#include <limits>

namespace wal {

using Lsn = uint64_t;
using PageId = uint64_t;

constexpr Lsn kNullLsn = 0;
constexpr Lsn kMaxLsn  = std::numeric_limits<Lsn>::max();

constexpr PageId kInvalidPageId = 0;

// 单段文件的**字节**容量上限。段边界由累计字节数决定，与 LSN 无关——
// LSN 是记录序号，不能反推文件偏移（见 SegmentManager 的段目录）。
constexpr uint64_t kDefaultSegmentCapacity = 64ULL * 1024 * 1024;  // 64MB

inline uint64_t segment_no(Lsn lsn) noexcept { return lsn / kDefaultSegmentCapacity; }
inline Lsn make_lsn(uint64_t seg, uint64_t off) noexcept {
    return seg * kDefaultSegmentCapacity + off;
}

}  // namespace wal
