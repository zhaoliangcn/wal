// wal_io.cpp —— 目录级刷盘
//
// 只有这一个 TU 引入平台头文件，避免把 <windows.h> 的 BEGIN/UPDATE 等宏
// 带进 segment_manager.cpp / manifest.cpp（它们用的是 RecordType::BEGIN）。
#include "wal/wal_io.h"

#include <cerrno>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace wal {
namespace io {

bool dir_sync_supported() noexcept {
#if defined(_WIN32)
    // Windows 没有「刷目录项」的原语：FlushFileBuffers 对目录句柄返回
    // ERROR_INVALID_HANDLE，MoveFileEx 的 MOVEFILE_WRITE_THROUGH 也只对
    // 跨卷 move 有效。如实报告「不支持」，而不是假装刷过了。
    return false;
#else
    return true;
#endif
}

DirSyncResult fsync_dir(const std::string& path, std::string* err) {
#if defined(_WIN32)
    // 仍然真的尝试一次 FlushFileBuffers：这样若将来某版 Windows 支持了，
    // 本函数会自然返回 kOk，而不是永久硬编码一个结论。当前 NTFS 上目录
    // 句柄走 FlushFileBuffers 会得到 ERROR_INVALID_HANDLE(6) /
    // ERROR_ACCESS_DENIED(5)，此时返回 kUnsupported —— **不是 kOk**。
    HANDLE h = CreateFileA(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE |
                               FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (err != nullptr) {
            *err = "open dir failed: " + path + " (error " +
                   std::to_string(static_cast<unsigned long>(GetLastError())) +
                   ")";
        }
        return DirSyncResult::kFailed;
    }
    const BOOL flushed = FlushFileBuffers(h);
    const DWORD e = flushed ? 0u : GetLastError();
    CloseHandle(h);
    if (flushed) return DirSyncResult::kOk;
    if (e == ERROR_INVALID_HANDLE || e == ERROR_ACCESS_DENIED) {
        if (err != nullptr) {
            *err = "directory flush unsupported on Windows (FlushFileBuffers "
                   "error " +
                   std::to_string(static_cast<unsigned long>(e)) + "): " + path;
        }
        return DirSyncResult::kUnsupported;
    }
    if (err != nullptr) {
        *err = "FlushFileBuffers failed (error " +
               std::to_string(static_cast<unsigned long>(e)) + "): " + path;
    }
    return DirSyncResult::kFailed;
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY);
    if (fd < 0) {
        if (err != nullptr) {
            *err = "open dir failed: " + path + " (" + std::strerror(errno) + ")";
        }
        return DirSyncResult::kFailed;
    }
    if (::fsync(fd) != 0) {
        if (err != nullptr) {
            *err = "fsync dir failed: " + path + " (" + std::strerror(errno) +
                   ")";
        }
        ::close(fd);
        return DirSyncResult::kFailed;
    }
    ::close(fd);
    return DirSyncResult::kOk;
#endif
}

}  // namespace io
}  // namespace wal
