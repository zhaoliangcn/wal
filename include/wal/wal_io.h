#pragma once
// wal_io.h —— 平台相关的文件 I/O 垫片（POSIX / Win32 CRT）
//
// 只提供 WAL 需要的最小集合：pread / pwrite / fsync / open / truncate。
// MSVC CRT 无 pread/pwrite，用 _lseeki64 + 保存/恢复偏移模拟——
// 调用方必须自行保证没有并发使用同一 fd 的文件偏移。
//
// 抽出为独立头文件的原因：manifest 与 segment_manager 都需要它，
// 且 MSVC 的 _open/_read 等在 /W4 下会触发 C4996 弃用告警，
// 统一在此处抑制，避免每个 .cpp 重复 pragma。
#ifdef __CYGWIN__
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif

#if defined(_MSC_VER)
#pragma warning(push)
// _open/_read/_write/_close 等 POSIX 名在 MSVC 下标记为弃用，
// 但它们是唯一可移植的最小实现，改用 _sopen_s 会引入不同的语义。
#pragma warning(disable : 4996)
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifndef WAL_HAVE_SSIZE_T
#define WAL_HAVE_SSIZE_T
using ssize_t = __int64;  // MSVC 无 ssize_t
#endif

namespace wal {
namespace io {

inline ssize_t pread(int fd, void* buf, size_t n, uint64_t off) {
    const __int64 saved = _telli64(fd);
    if (_lseeki64(fd, static_cast<__int64>(off), SEEK_SET) < 0) return -1;
    // _read 的长度参数是 unsigned（32 位），超过 4GB 会被静默截断成更小的
    // 请求——调用方按「返回值 == n」判断成功，会误以为写/读完了。分段处理。
    char* p = static_cast<char*>(buf);
    size_t done = 0;
    while (done < n) {
        const size_t chunk = (std::min)(n - done, static_cast<size_t>(1) << 30);
        const ssize_t r = _read(fd, p + done, static_cast<unsigned>(chunk));
        if (r < 0) { done = static_cast<size_t>(-1); break; }
        if (r == 0) break;                       // EOF
        done += static_cast<size_t>(r);
        if (static_cast<size_t>(r) < chunk) break;  // 短读：文件尾
    }
    _lseeki64(fd, saved, SEEK_SET);
    return static_cast<ssize_t>(done);
}

inline ssize_t pwrite(int fd, const void* buf, size_t n, uint64_t off) {
    const __int64 saved = _telli64(fd);
    if (_lseeki64(fd, static_cast<__int64>(off), SEEK_SET) < 0) return -1;
    const char* p = static_cast<const char*>(buf);
    size_t done = 0;
    while (done < n) {
        const size_t chunk = (std::min)(n - done, static_cast<size_t>(1) << 30);
        const ssize_t w = _write(fd, p + done, static_cast<unsigned>(chunk));
        if (w < 0) { done = static_cast<size_t>(-1); break; }
        done += static_cast<size_t>(w);
        if (static_cast<size_t>(w) == 0) break;
    }
    _lseeki64(fd, saved, SEEK_SET);
    return static_cast<ssize_t>(done);
}

inline int fsync(int fd) { return _commit(fd); }
inline int open_rw(const char* path) {
    return _open(path, _O_RDWR | _O_CREAT | _O_BINARY, _S_IREAD | _S_IWRITE);
}
inline int open_rd(const char* path) { return _open(path, _O_RDONLY | _O_BINARY); }
inline int truncate(int fd, uint64_t off) {
    // _chsize 的第二个参数是 long（MSVC 上 32 位）：超过 2GB 的偏移会被
    // 截断成负数或一个更小的值，表现为「截断成功但文件长度不对」。
    // _chsize_s 接受 __int64，成功返回 0，失败返回 errno。
    return _chsize_s(fd, static_cast<__int64>(off)) == 0 ? 0 : -1;
}
inline void close(int fd) { ::_close(fd); }
inline uint64_t file_size(int fd) {
    // **必须恢复原偏移。** 旧实现把「lseek 到 END 之后的当前位置」当成
    // 原偏移保存，再 seek 到它——结果 fd 永远停在 EOF。紧接其后的
    // `::write(fd, &hdr, ...)` 于是把段头写到文件末尾，而不是 offset 0，
    // 留下半截段头、前半段仍是零字节（已运行证实 T1）。
    const __int64 saved = _telli64(fd);
    const __int64 end = _lseeki64(fd, 0, SEEK_END);
    if (saved >= 0) _lseeki64(fd, saved, SEEK_SET);
    return static_cast<uint64_t>(end < 0 ? 0 : end);
}

}  // namespace io
}  // namespace wal

#else  // POSIX

#include <fcntl.h>
#include <unistd.h>

namespace wal {
namespace io {

inline ssize_t pread(int fd, void* buf, size_t n, uint64_t off) {
    return ::pread(fd, buf, n, static_cast<off_t>(off));
}
inline ssize_t pwrite(int fd, const void* buf, size_t n, uint64_t off) {
    return ::pwrite(fd, buf, n, static_cast<off_t>(off));
}
inline int fsync(int fd) { return ::fsync(fd); }
inline int open_rw(const char* path) {
    return ::open(path, O_RDWR | O_CREAT, 0644);
}
inline int open_rd(const char* path) { return ::open(path, O_RDONLY); }
inline int truncate(int fd, uint64_t off) {
    return ::ftruncate(fd, static_cast<off_t>(off));
}
inline void close(int fd) { ::close(fd); }
inline uint64_t file_size(int fd) {
    const off_t saved = ::lseek(fd, 0, SEEK_CUR);
    const off_t end = ::lseek(fd, 0, SEEK_END);
    if (saved >= 0) ::lseek(fd, saved, SEEK_SET);
    return static_cast<uint64_t>(end < 0 ? 0 : static_cast<uint64_t>(end));
}

}  // namespace io
}  // namespace wal

#endif  // _WIN32

// ---------------------------------------------------------------------------
// 目录级刷盘（实现在 src/wal_io.cpp，跨平台的声明在此统一）
//
// 为什么需要：`fsync(fd)` 只保证**文件内容**落盘，不保证**目录项**（文件被
// 创建 / rename / 删除这一事实）落盘。manifest 的 tmp→rename、新段文件的
// 创建、truncate/discard_before 的删除，都属于目录项变更：崩溃后文件内容
// 完好但目录项丢失，等价于「文件从来没出现过」，恢复会拒绝启动或丢历史。
//
// ## 平台语义（必须诚实，不能伪造成功）
//
//   POSIX  ：open(dir, O_RDONLY|O_DIRECTORY) + fsync(fd) + close(fd)。
//            fsync 目录会把该目录下已完成的 rename/创建/删除持久化。
//   Windows：**没有等价原语**。`FlushFileBuffers` 对目录句柄通常返回
//            `ERROR_INVALID_HANDLE`；`std::filesystem::rename` 也不使用
//            `MOVEFILE_WRITE_THROUGH`。因此 Windows 上返回 kUnsupported，
//            **绝不返回 kOk**——调用方与运维必须知道「Windows 上目录项的
//            持久性没有保证」这一事实（这不是本库能弥补的缺陷）。
//
// 调用点的处理约定：只有 kFailed 当失败；kUnsupported 是平台降级，不报错，
// 但也不能被描述成「已持久化」。
namespace wal {
namespace io {

enum class DirSyncResult : std::uint8_t {
    kOk,          // 目录项变更已持久化
    kUnsupported, // 平台不支持（Windows）：未持久化，但不是错误
    kFailed,      // 真的失败了（打开目录失败 / fsync 失败）
};

// 平台是否真的能把目录项刷到稳定存储。Windows 恒为 false。
bool dir_sync_supported() noexcept;

// 刷目录本身。见上面的平台语义。`err` 非空时写入失败/不支持的原因。
DirSyncResult fsync_dir(const std::string& path, std::string* err = nullptr);

}  // namespace io
}  // namespace wal

#if defined(_MSC_VER)
#pragma warning(pop)
#endif
