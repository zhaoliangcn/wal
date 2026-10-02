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

#include <cstddef>
#include <cstdint>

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
    const ssize_t r = _read(fd, buf, static_cast<unsigned>(n));
    _lseeki64(fd, saved, SEEK_SET);
    return r;
}

inline ssize_t pwrite(int fd, const void* buf, size_t n, uint64_t off) {
    const __int64 saved = _telli64(fd);
    if (_lseeki64(fd, static_cast<__int64>(off), SEEK_SET) < 0) return -1;
    const ssize_t w = _write(fd, buf, static_cast<unsigned>(n));
    _lseeki64(fd, saved, SEEK_SET);
    return w;
}

inline int fsync(int fd) { return _commit(fd); }
inline int open_rw(const char* path) {
    return _open(path, _O_RDWR | _O_CREAT | _O_BINARY, _S_IREAD | _S_IWRITE);
}
inline int open_rd(const char* path) { return _open(path, _O_RDONLY | _O_BINARY); }
inline int truncate(int fd, uint64_t off) {
    return _chsize(fd, static_cast<long>(off));
}
inline void close(int fd) { ::_close(fd); }
inline uint64_t file_size(int fd) {
    const __int64 cur = _lseeki64(fd, 0, SEEK_END);
    _lseeki64(fd, cur, SEEK_SET);
    return static_cast<uint64_t>(cur < 0 ? 0 : cur);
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
    const off_t cur = ::lseek(fd, 0, SEEK_END);
    return static_cast<uint64_t>(cur < 0 ? 0 : static_cast<uint64_t>(cur));
}

}  // namespace io
}  // namespace wal

#endif  // _WIN32

#if defined(_MSC_VER)
#pragma warning(pop)
#endif
