// data_record.cpp —— 数据变更记录的编解码
#include "wal/data_record.h"

#include <cstring>

namespace wal {

std::vector<std::byte> encode_data_change(const DataChange& c) {
    std::vector<std::byte> out(kDataRecordHeaderSize + c.old_value.size() +
                               c.new_value.size());

    DataRecordHeader h{};
    h.page_id = c.page_id;
    h.offset_in_page = c.offset_in_page;
    h.old_len = static_cast<uint32_t>(c.old_value.size());
    h.new_len = static_cast<uint32_t>(c.new_value.size());
    h.reserved = 0;
    std::memcpy(out.data(), &h, sizeof(h));

    size_t off = kDataRecordHeaderSize;
    if (!c.old_value.empty()) {
        std::memcpy(out.data() + off, c.old_value.data(), c.old_value.size());
        off += c.old_value.size();
    }
    if (!c.new_value.empty()) {
        std::memcpy(out.data() + off, c.new_value.data(), c.new_value.size());
    }
    return out;
}

Result<DataChange> decode_data_change(const std::vector<std::byte>& body) {
    if (body.size() < kDataRecordHeaderSize) {
        return Result<DataChange>::Err(
            "data record body too short: " + std::to_string(body.size()) +
            " < " + std::to_string(kDataRecordHeaderSize));
    }
    DataRecordHeader h{};
    std::memcpy(&h, body.data(), sizeof(h));

    const size_t need = kDataRecordHeaderSize +
                        static_cast<size_t>(h.old_len) + h.new_len;
    if (body.size() != need) {
        return Result<DataChange>::Err(
            "data record body length mismatch: have " +
            std::to_string(body.size()) + ", need " + std::to_string(need));
    }

    DataChange c;
    c.page_id = h.page_id;
    c.offset_in_page = h.offset_in_page;
    size_t off = kDataRecordHeaderSize;
    c.old_value.assign(body.begin() + static_cast<ptrdiff_t>(off),
                       body.begin() + static_cast<ptrdiff_t>(off + h.old_len));
    off += h.old_len;
    c.new_value.assign(body.begin() + static_cast<ptrdiff_t>(off),
                       body.begin() + static_cast<ptrdiff_t>(off + h.new_len));
    return Result<DataChange>::Ok(std::move(c));
}

bool is_data_change(const std::vector<std::byte>& body) {
    return body.size() >= kDataRecordHeaderSize;
}

Status validate_update_lengths(const DataChange& c) {
    if (c.old_value.size() != c.new_value.size()) {
        return Status::Err(
            "update record must keep old/new the same length (undo is a "
            "byte-range copy and cannot shrink a range): old_len=" +
            std::to_string(c.old_value.size()) +
            ", new_len=" + std::to_string(c.new_value.size()));
    }
    return Status::Ok();
}

}  // namespace wal