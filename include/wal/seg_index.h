#pragma once
// seg_index.h —— 每段的稀疏索引边车文件（sidecar）
//
// ## 要解决的问题
//
// Undo 沿 `prev_lsn` 链做**随机点查**（`scan(cur, cur+1)` 一次一条）。而
// `read_range` 对**历史段**只能从段首线性扫——一个 64MB 段里找一条记录
// 要读几万个 header。Analysis 的 `verify_txn_chains`、检查点查找、
// `find_last_checkpoint` 全是点查，于是恢复时间随段大小线性增长。
//
// 当前段的索引在内存里（`SegmentManager::index_`），历史段没有。所以问题
// 只在「重启后」暴露：内存索引没了，历史段就退化成全扫。
//
// ## 方案
//
// 段滚动时把该段的稀疏索引写成 `<seg>.idx` 边车文件。索引是 **LSN → 记录
// 起始偏移** 的有序数组，每 `kIndexStride` 条记录一个检查点，seek 到
// 「≤ 目标 LSN 的最后一个检查点」再向前线性扫最多 stride 条。
//
// ## 关键性质：索引是缓存，不是真相
//
// 段文件才是真相。因此：
//   · 索引缺失 / 损坏 / 版本不符 → **回退从段首扫**，不报错
//   · 索引里的偏移越界 → 夹到段首，不报错
// 索引错误最多让恢复变慢，绝不能让它让恢复失败或读到错误位置的数据。
//
// 这与 manifest 的定位一致（见 manifest.h）：能重建的东西都可以是缓存。
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "wal/lsn.h"

namespace wal {

// 索引采样间隔：每这么多条记录一个检查点。
constexpr uint64_t kSegIndexStride = 256;

constexpr uint32_t kSegIndexMagic   = 0x58444957u;   // "WIDX"
constexpr uint16_t kSegIndexVersion = 1;

#pragma pack(push, 1)
struct SegIndexHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;            // 保留
    uint64_t segment_no;       // 必须与对应段一致，否则索引属于别的段
    uint32_t entry_count;
    uint32_t entry_stride;     // 采样间隔（便于将来调整 stride 而不重建）
    uint32_t crc32c;           // 覆盖本字段之前的全部字节 + 全部条目
    uint32_t reserved;
};
static_assert(sizeof(SegIndexHeader) == 32, "seg index header must be 32 bytes");

struct SegIndexEntry {
    uint64_t lsn;
    uint64_t offset;   // 记录起始偏移（含段头）
};
static_assert(sizeof(SegIndexEntry) == 16, "seg index entry must be 16 bytes");
#pragma pack(pop)

// 边车文件名，例如 "0000000000000003.idx"
std::string seg_index_filename(uint64_t seg_no);

// 条目列表（按 lsn 升序）
using SegIndexEntries = std::vector<std::pair<Lsn, uint64_t>>;

// 写索引边车。失败返回 false 且不留下半成品（先写 .tmp 再 rename）。
bool seg_index_write(const std::string& path, uint64_t seg_no,
                     const SegIndexEntries& entries, uint32_t stride,
                     std::string* err);

// 读索引边车。返回 false 表示「不可用」，调用方须回退全扫。
// **绝不因索引问题报错**——它只是缓存。
bool seg_index_read(const std::string& path, uint64_t expect_seg_no,
                    SegIndexEntries* out, uint32_t* stride_out,
                    std::string* err);

// 在索引中定位：返回 ≤ lsn 的最后一个条目的偏移。
// 索引为空返回 false（调用方从段首扫）。
bool seg_index_seek(const SegIndexEntries& entries, Lsn lsn,
                    uint64_t* offset_out);

// 删除某段的索引边车（截断 / 重建时）。不存在也算成功。
void seg_index_remove(const std::string& path);

}  // namespace wal