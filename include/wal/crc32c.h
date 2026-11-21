#pragma once
// crc32c.h —— CRC32C：SSE4.2 硬件加速 + 表驱动软件回退
//
// 无条件使用 _mm_crc32_u* 会在不支持 SSE4.2 的 CPU（老旧服务器、部分虚拟机
// 会屏蔽该特性）上触发 SIGILL。这里做一次运行时特性检测，不支持则走软件表。
//
// ---------------------------------------------------------------------------
// 算法
// ---------------------------------------------------------------------------
// 全仓库统一使用**标准 CRC-32C（Castagnoli）**：
//   反射多项式 0x82F63B78，init 0xFFFFFFFF，处理完数据后取反一次，不做二次
//   折叠；与 _mm_crc32_u8/u32/u64 的标准用法逐位一致（软件表与硬件指令只
//   在速度上不同）。
//   标准测试向量（来源：RFC 3720 Appendix B.4，iSCSI 的 CRC-32C 规定）：
//     "123456789"              -> 0xE3069283
//     32 字节全 0x00           -> 0x8A9136AA
//     32 字节全 0xFF           -> 0x62A8AB43
//     32 字节 0x00..0x1F 递增   -> 0x46DD794E
//     32 字节 0x1F..0x00 递减   -> 0x113FDB5C
//   组合多个缓冲区时用 crc32c_extend() 从**未取反的原始状态**续算，最后统一
//   取反一次（见 format.cpp 的 record_crc / segment_header_crc）。
// ---------------------------------------------------------------------------
#include <cstdint>
#include <cstddef>
#include <cstring>

#if defined(_MSC_VER)
// clang-cl 也定义 _MSC_VER，并且 <intrin.h> 里同样有 __cpuid。
#include <intrin.h>
#endif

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
#if defined(_MSC_VER)
    // 不能无条件返回 true：在屏蔽 SSE4.2 的虚拟机 / 老 CPU 上，
    // 执行 _mm_crc32_u64 会触发非法指令。做一次 CPUID 运行时检测。
    // 注意这**不改变**任何已写入磁盘的 CRC 值：SSE4.2 指令与软件表的
    // 输出逐位一致，只是速度不同。
    //
    // 这条必须排在 __clang__ 之前：clang-cl 同时定义 _MSC_VER 与 __clang__，
    // 但它的 `__builtin_cpu_supports` 会引用 `__cpu_model`——那个符号来自
    // compiler-rt/GCC 的 builtins，clang-cl 链接时没有，表现为
    // `lld-link: undefined symbol: __cpu_model`。用 CPUID 对两者都成立。
    static const bool ok = [] {
        int info[4] = {0, 0, 0, 0};
        __cpuid(info, 1);
        return (info[2] & (1 << 20)) != 0;   // ECX bit 20 = SSE4.2
    }();
    return ok;
#elif defined(__GNUC__) || defined(__clang__)
    static const bool ok = __builtin_cpu_supports("sse4.2");
    return ok;
#else
    return true;
#endif
#else
    return false;
#endif
}

}  // namespace detail

// 一次性计算标准 CRC-32C（init 0xFFFFFFFF，末尾取反一次），语义与硬件路径一致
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

// 增量计算：入参为**未取反**的原始状态（首次传 0xFFFFFFFF）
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
