// wal_io.cpp —— 目录级刷盘
//
// 只有这一个 TU 引入平台头文件，避免把 <windows.h> 的 BEGIN/UPDATE 等宏
// 带进 segment_manager.cpp / manifest.cpp（它们用的是 RecordType::BEGIN）。
#include "wal/wal_io.h"

#include <cerrno>
#include <cstring>
#include <filesystem>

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

int rename_raw(const char* from, const char* to, std::string* err) {
    // 必须用 std::filesystem 而不是 CRT 的 ::rename：Windows 的 CRT rename
    // 在目标已存在时**直接失败**，而清单重写（tmp → 正式文件）恰好每次都要
    // 覆盖已存在的目标。std::filesystem::rename 在 Windows 上走
    // MoveFileExW(MOVEFILE_REPLACE_EXISTING)，语义与 POSIX rename 一致。
    std::error_code ec;
    std::filesystem::rename(from, to, ec);
    if (ec) {
        if (err != nullptr) *err = ec.message();
        return -1;
    }
    return 0;
}

int remove_raw(const char* path, std::string* err) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
    if (ec) {
        if (err != nullptr) *err = ec.message();
        return -1;
    }
    return 0;
}

bool exists_raw(const char* path) {
    std::error_code ec;
    return std::filesystem::exists(path, ec);
}

namespace {

// 真正的平台实现。公共入口 fsync_dir 只在它外面套一层模拟层的记账/断电
// （见下）——与 pwrite / rename 的处理方式保持一致。
DirSyncResult fsync_dir_impl(const std::string& path, std::string* err) {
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

}  // namespace

DirSyncResult fsync_dir(const std::string& path, std::string* err) {
    const DirSyncResult r = fsync_dir_impl(path, err);
#ifdef FAULT_INJECTOR
    // 模型接管（roadmap 1.2）：这是一次真实的目录项「持久化尝试」，因此
    // 既是一个断电事件，也是「该目录下未持久元数据操作」的清算点。
    //
    // 口径（重要）：只要**调用成功返回**就算持久，kUnsupported 也算。
    // 理由是这条口径要验证的正是「引擎有没有在该刷目录的地方刷」——
    // 那是引擎唯一能控制的事；平台是否兑现（Windows 上永远 kUnsupported）
    // 由 `power_sim_enable_meta(..., ignore_dir_sync=true)` 单独量化，
    // 不混进日常门禁，否则在 Windows 上跑出来的永远是「全丢」，
    // 「漏刷一次」这种真正的纪律问题反而被淹没。
    const powersim::MetaMode mode = powersim::meta_mode();
    const bool persisted =
        (r != DirSyncResult::kFailed) && !mode.ignore_dir_sync;
    powersim::hook_dir_sync(path, persisted);
#endif
    return r;
}

}  // namespace io
}  // namespace wal
