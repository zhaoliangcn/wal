// format.cpp —— WalRecord 工厂与序列化辅助
#include "wal/format.h"

#include "wal/crc32c.h"

namespace wal {

uint32_t record_crc(const WalRecordHeader& header, const std::byte* body) {
    // 标准 CRC-32C：从 0xFFFFFFFF 的原始状态开始处理 header 的 crc32c 之前
    // 的 40 字节，续算 body，最后统一取反一次。
    uint32_t state =
        crc32c_extend(0xFFFFFFFFu, &header, offsetof(WalRecordHeader, crc32c));
    if (body != nullptr && header.length > 0) {
        state = crc32c_extend(state, body, header.length);
    }
    return state ^ 0xFFFFFFFFu;
}

uint32_t segment_header_crc(const SegmentHeader& header) {
    // 覆盖 crc32c 字段之前的 24 字节，同样只取反一次。
    return crc32c_extend(0xFFFFFFFFu, &header,
                         offsetof(SegmentHeader, crc32c)) ^
           0xFFFFFFFFu;
}

WalRecord WalRecord::Make(RecordType type, uint64_t txn_id, Lsn lsn,
                          Lsn prev_lsn, std::vector<std::byte> body_bytes) {
    WalRecord rec;
    rec.header.magic = kRecordMagic;
    rec.header.version = kFormatVersion;
    rec.header.flags = 0;
    rec.header.lsn = lsn;
    rec.header.prev_lsn = prev_lsn;
    rec.header.txn_id = txn_id;
    rec.header.type = static_cast<uint32_t>(type);
    rec.header.length = static_cast<uint32_t>(body_bytes.size());
    rec.body = std::move(body_bytes);

    // CRC 覆盖 header 中 crc32c 字段之前的字节（magic/version/flags/lsn/
    // prev_lsn/txn_id/type/length，共 offsetof(WalRecordHeader, crc32c) 字节）
    // + body。排除 crc32c 自身与 padding，避免自指。
    rec.header.crc32c = record_crc(
        rec.header, rec.body.empty() ? nullptr : rec.body.data());
    return rec;
}

bool verify_record(const WalRecordHeader& header, const std::byte* body) {
    if (header.magic != kRecordMagic) return false;
    // 拒绝未知的更高版本：旧二进制不能按当前布局解释未来格式。
    if (header.version > kFormatVersion) return false;
    return record_crc(header, body) == header.crc32c;
}

}  // namespace wal
