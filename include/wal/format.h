#pragma once
// format.h —— WAL 记录 / 段 / 块的二进制格式
#include <cstddef>
#include <cstdint>
#include <vector>
#include "wal/lsn.h"

namespace wal {

#pragma pack(push, 1)
struct WalRecordHeader {
    uint32_t magic;       // 0x57414C21 ("WAL!")
    uint16_t version;     // 格式版本
    uint16_t flags;       // 位标志
    uint64_t lsn;         // 当前记录 LSN
    uint64_t prev_lsn;    // 同一事务上一条日志 LSN
    uint64_t txn_id;      // 事务 ID
    uint32_t type;        // 记录类型
    uint32_t length;      // body 长度
    uint32_t crc32c;      // 覆盖 header + body
    uint32_t padding;     // 对齐
};
#pragma pack(pop)

// 布局：magic4 + version2 + flags2 + lsn8 + prev_lsn8 + txn_id8
//       + type4 + length4 + crc32c4 + padding4 = 48
static_assert(sizeof(WalRecordHeader) == 48, "header size must be 48");
// CRC 覆盖范围 = crc32c 字段之前的字节，必须与 format.cpp 的实现一致
static_assert(offsetof(WalRecordHeader, crc32c) == 40,
              "crc32c must be preceded by exactly 40 bytes");

constexpr uint32_t kRecordMagic   = 0x57414C21u;  // "WAL!"
constexpr uint16_t kFormatVersion = 1;

enum class RecordType : uint32_t {
    BEGIN            = 1,
    UPDATE           = 2,
    INSERT           = 3,
    DELETE           = 4,
    COMMIT           = 10,
    ABORT            = 11,
    CLR              = 12,   // 补偿日志
    CHECKPOINT_BEGIN = 20,
    CHECKPOINT_END   = 21,
    SEGMENT_SWITCH   = 30,
    NOP              = 31,
};

struct WalRecord {
    WalRecordHeader header{};
    std::vector<std::byte> body;

    // C++17：不能用 designated initializers，用工厂函数
    static WalRecord Make(RecordType type, uint64_t txn_id, Lsn lsn,
                          Lsn prev_lsn, std::vector<std::byte> body_bytes);
};

#pragma pack(push, 1)
struct SegmentHeader {
    uint32_t magic;        // 0x5345474D ("SEGM")
    uint16_t version;
    uint16_t reserved;
    uint64_t segment_no;
    uint64_t start_lsn;
    uint32_t crc32c;       // 覆盖前 24 字节
    uint32_t padding;
};

struct BlockHeader {
    uint32_t magic;        // 0x424C4B48 ("BLKH")
    uint32_t block_no;
    uint32_t crc32c;       // 覆盖块内数据
    uint16_t flags;
    uint16_t data_len;
};
#pragma pack(pop)

static_assert(sizeof(SegmentHeader) == 32, "segment header size must be 32");
static_assert(sizeof(BlockHeader) == 16, "block header size must be 16");

constexpr uint32_t kSegmentMagic = 0x5345474Du;  // "SEGM"
constexpr uint32_t kBlockMagic   = 0x424C4B48u;  // "BLKH"

// CRC 校验一条记录。
// 覆盖范围：header 中 crc32c 字段之前的全部字节（offsetof = 40）+ body，
// 排除 crc32c 自身与 padding，避免自指。
bool verify_record(const WalRecordHeader& header, const std::byte* body);

}  // namespace wal
