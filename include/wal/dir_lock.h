#pragma once
// dir_lock.h —— WAL 目录独占锁
//
// 存在的原因：同一个目录上开两个 SegmentManager 会互相踩踏——两者各自
// 持有 fd 并对同一文件做 lseek/write/truncate。这是**静默的数据损坏**，
// 没有任何报错。
//
// 需要两层保护：
//   1. 进程内：静态注册表。POSIX 记录锁（fcntl）是 per-process 的，
//      同一进程内两个 fd 各自都能「加锁成功」，对同进程场景无效。
//   2. 跨进程：OS advisory lock（fcntl / LockFileEx）。进程崩溃时由内核
//      自动释放，不会留下需要人工清理的死锁。
//
// 不用「owner 文件 + PID」方案：进程被 kill -9 后 PID 文件会变成需要
// 人工判断的脏状态。
#include <memory>
#include <string>

namespace wal {

class DirLock {
public:
    // 尝试独占 canonical_dir。失败返回 nullptr，reason 说明原因。
    static std::unique_ptr<DirLock> acquire(const std::string& canonical_dir,
                                            std::string* reason);
    ~DirLock();

    DirLock(const DirLock&) = delete;
    DirLock& operator=(const DirLock&) = delete;

    bool valid() const noexcept { return valid_; }
    const std::string& path() const noexcept { return path_; }

private:
    DirLock() = default;

    int fd_{-1};          // 跨进程锁持有的 fd（-1 = 无）
    bool valid_{false};
    std::string path_;
    std::string canonical_dir_;
};

}  // namespace wal