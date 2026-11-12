#pragma once
// data_record.h —— 数据类记录（UPDATE）的 body 格式
//
// body 的布局（本项目自定义，24 字节头 + old + new）：
//
//   offset  size  字段
//   0       8     page_id
//   8       4     offset_in_page   （页内字节偏移）
//   12      4     old_len
//   16      4     new_len
//   20      4     reserved（0）
//   24      old_len  旧值字节
//   24+old  new_len  新值字节
//
// **必须同时记录旧值**：只有新值的日志无法 Undo。这是 WAL 记录
// 必须携带 before-image 的原因。
//
// **old_len 必须等于 new_len。** Undo 是按字节区间拷贝 before-image 回页上，
// 无法把区间缩短。若允许长度变化，回滚后会在尾部留下残留字节
//（实测：old="keep" new="dirty" → 回滚得到 "keepy"）。这类变长更新需要
// 额外的「区间截断」元数据，当前未支持。
//
// ⚠️ **INSERT / DELETE 记录类型是保留项，当前没有实现**：
// format.h 里的 RecordType::INSERT / DELETE 值已定义，但本引擎没有任何
// 产生它们的 API——Transaction::update 只写等长 UPDATE。更关键的是语义链
// 并不支持它们：
//   · DELETE 的 after-image 为空，redo 只能 mark_dirty，页内容无法「删除」；
//   · INSERT 的 before-image 为空，undo 是 no-op，回滚不了「插入」；
//   · 变长语义与上面的等长约束直接冲突。
// 在实现真正的行级变长语义（含页内截断元数据）之前，**不要**写这两种
// 记录——redo/undo 路径会在 validate_update_lengths 处拒绝它们。
//
// 空 body（非数据记录）在 Analysis 中按「不参与 redo/undo」处理，
// 不应被误判为损坏。
#include <cstdint>
#include <vector>

#include "wal/lsn.h"
#include "wal/result.h"

namespace wal {

using PageId = uint64_t;

constexpr uint32_t kDataRecordHeaderSize = 24;

#pragma pack(push, 1)
struct DataRecordHeader {
    uint64_t page_id;
    uint32_t offset_in_page;
    uint32_t old_len;
    uint32_t new_len;
    uint32_t reserved;
};
static_assert(sizeof(DataRecordHeader) == kDataRecordHeaderSize,
              "data record header must be 24 bytes");
#pragma pack(pop)

struct DataChange {
    PageId page_id{0};
    uint32_t offset_in_page{0};
    std::vector<std::byte> old_value;   // before-image
    std::vector<std::byte> new_value;   // after-image
};

// 编码为 body 字节
std::vector<std::byte> encode_data_change(const DataChange& c);

// 解码。body 为空或长度不足返回错误——调用方须自行区分
// 「非数据记录」（可跳过）与「数据记录但格式损坏」（必须报错）。
Result<DataChange> decode_data_change(const std::vector<std::byte>& body);

// UPDATE 类记录的 old_value / new_value 必须等长（见文件头说明）。
// 违反时返回错误，而不是留到 undo 阶段产生残留字节。
Status validate_update_lengths(const DataChange& c);

// body **形似**一条数据变更记录（长度 >= 24 字节头）。这只是启发式：
// 它拿不到记录头的 RecordType，无法真正区分「数据记录」与「恰好够长的
// 其他 body」。仅用于诊断/测试；生产代码请以 RecordType 为准。
bool is_data_change(const std::vector<std::byte>& body);

}  // namespace wal