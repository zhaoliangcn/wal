// dir_lock.cpp —— WAL 目录独占锁（进程内注册表 + OS advisory lock）
#include "wal/dir_lock.h"

#include <mutex>
#include <set>

#include "wal/wal_io.h"

#ifdef _WIN32
#include <io.h>
#include <windows.h>  // OVERLAPPED / LockFileEx
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace wal {

namespace {

// 进程内已持有的目录（canonical 路径）。POSIX 记录锁按进程而非 fd 生效，
// 同一进程内两个 fd 都能加锁成功，所以这一层不可省。
std::mutex& registry_mutex() {
    static std::mutex m;
    return m;
}

std::set<std::string>& registry() {
    static std::set<std::string> s;
    return s;
}

bool try_lock_fd(int fd) {
#ifdef _WIN32
    // _open() 返回的是 CRT 文件描述符，**不是** Win32 HANDLE。
    // 必须用 _get_osfhandle 转换；直接 reinterpret_cast 会拿一个无意义的
    // 句柄去调 LockFileEx，表现为「永远加锁失败」。
    const intptr_t raw = _get_osfhandle(fd);
    if (raw == -1) return false;
    OVERLAPPED ov{};
    // LOCKFILE_EXCLUSIVE_LOCK: 独占
    // LOCKFILE_FAIL_IMMEDIATELY: 拿不到就立刻失败，不阻塞
    return LockFileEx(reinterpret_cast<HANDLE>(raw),
                      LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                      0, MAXDWORD, MAXDWORD, &ov) != 0;
#else
    struct flock fl{};
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start = 0;
    fl.l_len = 0;   // 锁定整个文件
    return ::fcntl(fd, F_SETLK, &fl) == 0;
#endif
}

void unlock_fd(int fd) {
#ifdef _WIN32
    const intptr_t raw = _get_osfhandle(fd);
    if (raw == -1) return;
    OVERLAPPED ov{};
    UnlockFileEx(reinterpret_cast<HANDLE>(raw), 0, MAXDWORD, MAXDWORD, &ov);
#else
    struct flock fl{};
    fl.l_type = F_UNLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start = 0;
    fl.l_len = 0;
    ::fcntl(fd, F_SETLK, &fl);
#endif
}

}  // namespace

std::unique_ptr<DirLock> DirLock::acquire(const std::string& canonical_dir,
                                          std::string* reason) {
    if (reason) reason->clear();
    if (canonical_dir.empty()) {
        if (reason) *reason = "empty directory path";
        return nullptr;
    }

    // 1. 进程内：同一进程不得对同一目录开第二个锁
    {
        std::lock_guard<std::mutex> lock(registry_mutex());
        if (registry().count(canonical_dir) != 0) {
            if (reason) {
                *reason =
                    "WAL directory is already open by another SegmentManager "
                    "in this process: " +
                    canonical_dir;
            }
            return nullptr;
        }
    }

    // 2. 跨进程：OS advisory lock
    const std::string lock_path = canonical_dir + "/.wal.lock";
    const int fd = io::open_rw(lock_path.c_str());
    if (fd < 0) {
        if (reason) *reason = "cannot open lock file: " + lock_path;
        return nullptr;
    }
    if (!try_lock_fd(fd)) {
        io::close(fd);
        if (reason) {
            *reason =
                "WAL directory is locked by another process: " +
                canonical_dir;
        }
        return nullptr;
    }

    {
        std::lock_guard<std::mutex> lock(registry_mutex());
        // 上面的存在性检查与这里的插入之间有窗口，插入时必须复查
        if (registry().count(canonical_dir) != 0) {
            unlock_fd(fd);
            io::close(fd);
            if (reason) {
                *reason =
                    "WAL directory is already open in this process: " +
                    canonical_dir;
            }
            return nullptr;
        }
        registry().insert(canonical_dir);
    }

    std::unique_ptr<DirLock> lock(new DirLock());
    lock->fd_ = fd;
    lock->valid_ = true;
    lock->path_ = lock_path;
    lock->canonical_dir_ = canonical_dir;
    return lock;
}

DirLock::~DirLock() {
    if (!valid_) return;
    {
        std::lock_guard<std::mutex> lock(registry_mutex());
        registry().erase(canonical_dir_);
    }
    if (fd_ >= 0) {
        unlock_fd(fd_);
        io::close(fd_);
        fd_ = -1;
    }
    valid_ = false;
}

}  // namespace wal