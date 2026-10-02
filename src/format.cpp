// format.cpp —— WalRecord 工厂与序列化辅助
#include "wal/format.h"

#include "wal/crc32c.h"

namespace wal {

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
    uint32_t crc = crc32c(&rec.header, offsetof(WalRecordHeader, crc32c));
    if (!rec.body.empty()) {
        crc = crc32c_extend(crc, rec.body.data(), rec.body.size());
    }
    rec.header.crc32c = crc ^ 0xFFFFFFFF;
    return rec;
}

bool verify_record(const WalRecordHeader& header, const std::byte* body) {
    if (header.magic != kRecordMagic) return false;
    // 未来版本（> current）无法安全解析，必须拒绝；旧版本（< current）
    // 只要布局兼容即可按当前规则校验，不应误判为损坏。
    if (header.version > kFormatVersion) return false;
    uint32_t crc = crc32c(&header, offsetof(WalRecordHeader, crc32c));
    if (header.length > 0 && body != nullptr) {
        crc = crc32c_extend(crc, body, header.length);
    }
    return (crc ^ 0xFFFFFFFF) == header.crc32c;
}

}  // namespace wal
