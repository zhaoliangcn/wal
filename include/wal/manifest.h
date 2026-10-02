#pragma once
// manifest.h —— 段目录清单（append-only）
//
// 存在的原因：段目录若每次 open() 都靠扫描全部段文件重建，启动成本是
// O(整个 WAL)。清单把「已关闭段」的 (seg_no, first_lsn, last_lsn,
// valid_bytes) 落盘，使 open() 只需读清单 + 扫最后一个段。
//
// 关键性质：清单是**缓存，不是真相**。段文件才是真相。因此：
//   · 清单损坏 / 缺失 / 与目录不符 → 回退全量扫描，不报错
//   · 清单列出但文件不存在 → 数据缺失，必须报错（不是回退）
//   · 清单只覆盖「已关闭」的段；当前段永远重新扫描（可能有 torn 尾部）
//
// 崩溃安全性：段滚动时的写入顺序是
//   fsync(旧段) → 追加清单条目 → fsync(清单) → 创建新段
// 崩溃在任一步之间，清单要么落后于目录（→ 回退扫描，安全），
// 要么完全一致（→ 直接使用）。不会出现「清单声称有、文件却没有」的
// 情况，因为条目只在段数据已 fsync 之后才追加。
#include <cstdint>
#include <string>
#include <vector>

#include "wal/lsn.h"

namespace wal {

constexpr uint32_t kManifestMagic   = 0x57414C46u;  // "WALF"
constexpr uint16_t kManifestVersion = 1;

#pragma pack(push, 1)
struct ManifestHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;        // 保留
    uint32_t entry_count;  // 追加写入的条目数（仅提示，读取以文件长度为准）
    uint32_t reserved;
    uint64_t reserved2;
};
static_assert(sizeof(ManifestHeader) == 24, "manifest header must be 24 bytes");

struct ManifestEntry {
    uint64_t seg_no;
    uint64_t first_lsn;
    uint64_t last_lsn;
    uint64_t valid_bytes;
    // 覆盖本条目 crc32c 字段之前的 32 字节。逐条 CRC 使追加为 O(1)，
    // 且损坏只影响单条，不牵连整份清单。
    uint32_t crc32c;
    uint32_t reserved;
};
static_assert(sizeof(ManifestEntry) == 40, "manifest entry must be 40 bytes");
#pragma pack(pop)

// 清单文件名（位于 WAL 目录下）
const char* manifest_filename();

// 载入清单。成功返回 true 并填充 out。
// 返回 false 表示「不可用」（不存在 / magic 不符 / 版本不符 / 尾部损坏），
// 调用方应回退到全量扫描。
bool manifest_load(const std::string& path, std::vector<ManifestEntry>* out,
                   std::string* err);

// 追加一条（段已关闭且其数据已 fsync）。失败返回 false。
bool manifest_append(const std::string& path, const ManifestEntry& e,
                     std::string* err);

// 从头重写整份清单（截断后 / 自愈时）。
bool manifest_rewrite(const std::string& path,
                      const std::vector<ManifestEntry>& entries,
                      std::string* err);

}  // namespace wal
