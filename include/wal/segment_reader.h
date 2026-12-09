#pragma once
// segment_reader.h —— 只读段访问（扫描判据 / 前缀拷贝 / 目录项 fsync）
//
// ## 为什么要有这个文件
//
// **段扫描的判据只能有一份实现。** 引擎内部有 `scan_segment`
//（`segment_manager.cpp`，static），但它属于写路径：`open()` 扫完会截断 torn
// 尾，且会在目录里建锁文件。备份（`backup.cpp`）与归档（`archive.cpp`）都必须
// 在**只读**前提下按同样的判据解释同一批字节。
//
// 两份实现的漂移代价是不对称的：
//   · 校验比引擎严 → 好数据被拒。可用性问题，会被用户发现。
//   · 校验比引擎松 → 坏数据被放行，恢复时变成静默损坏。这正是本项目的红线。
//
// 所以判据集中在这里，每条都标注 `segment_manager.cpp` 的出处；引擎侧那份
// 仍是独立实现（它不能依赖这里，因为要处理写路径的创建与截断），改动任一侧
// 时必须对照另一侧。
//
// ## 只读的含义
//
// 这里所有函数都不创建、不截断、不加锁任何文件。文件短于段头、尾部半条记录
// 都被当成**合法状态**（滚动中途崩溃的残留），由调用方决定如何对待；只有
// 「声明长度能读完、但校验失败」且不是文件最后一条，才算真实损坏。
#include <cstdint>
#include <string>

#include "wal/format.h"
#include "wal/lsn.h"
#include "wal/result.h"

namespace wal {

constexpr uint64_t kSegmentHeaderSize = sizeof(SegmentHeader);

// pread / pwrite 的「读满 / 写满」封装。返回 false 表示短读短写或系统错误。
bool pread_exact(int fd, uint64_t off, void* buf, size_t n);
bool pwrite_exact(int fd, uint64_t off, const void* buf, size_t n);

// 一段的只读扫描结果。
struct SegmentScan {
    uint64_t seg_no{0};
    uint64_t valid_bytes{0};       // 含段头的有效字节数（= 引擎 open() 会截断到的位置）
    uint64_t records{0};
    Lsn first_lsn{kNullLsn};
    Lsn last_lsn{kNullLsn};
    Lsn checkpoint_lsn{kNullLsn};  // 最后一条**可解码**的 CHECKPOINT_END
    bool truncated_header{false};  // 文件短于段头：滚动中途崩溃的残留
    std::string error;             // 非空 = 真实损坏（不是 torn 尾）
};

// 扫描 `path`，期望它的段号是 `expect_seg`（段头里的段号必须与文件名一致）。
SegmentScan scan_segment_ro(const std::string& path, uint64_t expect_seg);

// 拷贝 `src` 的 [0, limit) 字节到 `dst`（dst 已存在会被删除重建），拷贝过程中
// 计算这批字节的 CRC32C（与一次性 `crc32c()` 同值），完成后 fsync 目标文件。
//
// 先删再建是必须的：`io::open_rw` 不截断已存在的文件，直接写会在旧文件更长时
// 留下尾随垃圾字节。
Status copy_prefix(const std::string& src, const std::string& dst, uint64_t limit,
                   uint32_t* crc_out, uint64_t* bytes_out);

// 目录项持久化。`kUnsupported` 是平台降级（Windows 无目录 fsync），不是错误；
// 只有 `kFailed` 报错。
Status sync_dir(const std::string& dir);

}  // namespace wal
