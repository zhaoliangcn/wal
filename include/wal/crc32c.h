// crc32c.h —— CRC32C：SSE4.2 硬件加速 + 表驱动软件回退
//
// 无条件使用 _mm_crc32_u* 会在不支持 SSE4.2 的 CPU（老旧服务器、部分虚拟机
// 会屏蔽该特性）上触发 SIGILL。这里做一次运行时特性检测，不支持则走软件表。
#include <cstdint>
#include <cstddef>
#include <cstring>

#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || \
    defined(_M_IX86)
#define WAL_CRC32C_X86 1
#include <nmmintrin.h>
#endif

namespace wal {
namespace detail {

constexpr uint32_t kPoly = 0x82F63B78u;  // Castagnoli 多项式（反射形式）

struct Crc32cTable {
    uint32_t t[8][256];
    Crc32cTable() {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1) ? (c >> 1) ^ kPoly : (c >> 1);
            }
            t[0][i] = c;
        }
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = t[0][i];
            for (int s = 1; s < 8; ++s) {
                c = t[0][c & 0xFF] ^ (c >> 8);
                t[s][i] = c;
            }
        }
    }
};

inline const Crc32cTable& crc_table() {
    static const Crc32cTable tbl;
    return tbl;
}

// slicing-by-8：每次消费 8 字节 = 两个 32 位字
inline uint32_t crc32c_sw(uint32_t crc, const uint8_t* p, size_t len) {
    const Crc32cTable& tbl = crc_table();
    while (len >= 8) {
        uint32_t lo, hi;
        std::memcpy(&lo, p, 4);
        std::memcpy(&hi, p + 4, 4);
        crc ^= lo;
        crc = tbl.t[7][crc & 0xFF] ^ tbl.t[6][(crc >> 8) & 0xFF] ^
              tbl.t[5][(crc >> 16) & 0xFF] ^ tbl.t[4][(crc >> 24) & 0xFF] ^
              tbl.t[3][hi & 0xFF] ^ tbl.t[2][(hi >> 8) & 0xFF] ^
              tbl.t[1][(hi >> 16) & 0xFF] ^ tbl.t[0][(hi >> 24) & 0xFF];
        p += 8;
        len -= 8;
    }
    while (len--) {
        crc = tbl.t[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    }
    return crc;
}

inline bool has_sse42() {
#ifdef WAL_CRC32C_X86
#if defined(__GNUC__) || defined(__clang__)
    static const bool ok = __builtin_cpu_supports("sse4.2");
    return ok;
#elif defined(_MSC_VER)
    // MSVC x64/x86 从 VS2012 起始终提供 CRC32 指令，无需额外检测
    return true;
#else
    return true;
#endif
#else
    return false;
#endif
}

}  // namespace detail

// 一次性计算（含前后折叠），语义与硬件路径一致
inline uint32_t crc32c(const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint32_t crc = 0xFFFFFFFFu;
#ifdef WAL_CRC32C_X86
    if (detail::has_sse42()) {
        while (len >= 8) {
            uint64_t v;
            std::memcpy(&v, p, 8);
            crc = static_cast<uint32_t>(_mm_crc32_u64(crc, v));
            p += 8;
            len -= 8;
        }
        while (len--) {
            crc = _mm_crc32_u8(crc, *p++);
        }
        return crc ^ 0xFFFFFFFFu;
    }
#endif
    crc = detail::crc32c_sw(crc, p, len);
    return crc ^ 0xFFFFFFFFu;
}

// 增量计算：入参为未折叠的内部状态（crc32c() 的 0xFFFFFFFF 初值）
inline uint32_t crc32c_extend(uint32_t crc, const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
#ifdef WAL_CRC32C_X86
    if (detail::has_sse42()) {
        while (len >= 8) {
            uint64_t v;
            std::memcpy(&v, p, 8);
            crc = static_cast<uint32_t>(_mm_crc32_u64(crc, v));
            p += 8;
            len -= 8;
        }
        while (len--) {
            crc = _mm_crc32_u8(crc, *p++);
        }
        return crc;
    }
#endif
    return detail::crc32c_sw(crc, p, len);
}

}  // namespace wal
