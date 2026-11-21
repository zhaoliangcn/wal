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
//
// 本文件分三层：
//   1. 平台原语（*_raw，见下方两个平台分支）
//   2. 断电模拟层（FAULT_INJECTOR 构建才有，见下方「断电模拟」注释）
//   3. 公共入口（pread/pwrite/fsync/...，FAULT_INJECTOR 构建走模拟层，
//      否则直接转发 *_raw，零开销）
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
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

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

// ---- 平台原语（第 1 层）。公共入口在文件末尾，勿直接调用 *_raw。--------

inline ssize_t pread_raw(int fd, void* buf, size_t n, uint64_t off) {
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

inline ssize_t pwrite_raw(int fd, const void* buf, size_t n, uint64_t off) {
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

inline int fsync_raw(int fd) { return _commit(fd); }
inline int open_rw_raw(const char* path) {
    return _open(path, _O_RDWR | _O_CREAT | _O_BINARY, _S_IREAD | _S_IWRITE);
}
inline int open_rd_raw(const char* path) { return _open(path, _O_RDONLY | _O_BINARY); }
inline int truncate_raw(int fd, uint64_t off) {
    // _chsize 的第二个参数是 long（MSVC 上 32 位）：超过 2GB 的偏移会被
    // 截断成负数或一个更小的值，表现为「截断成功但文件长度不对」。
    // _chsize_s 接受 __int64，成功返回 0，失败返回 errno。
    return _chsize_s(fd, static_cast<__int64>(off)) == 0 ? 0 : -1;
}
inline void close_raw(int fd) { ::_close(fd); }
inline uint64_t file_size_raw(int fd) {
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

inline ssize_t pread_raw(int fd, void* buf, size_t n, uint64_t off) {
    return ::pread(fd, buf, n, static_cast<off_t>(off));
}
inline ssize_t pwrite_raw(int fd, const void* buf, size_t n, uint64_t off) {
    return ::pwrite(fd, buf, n, static_cast<off_t>(off));
}
inline int fsync_raw(int fd) { return ::fsync(fd); }
inline int open_rw_raw(const char* path) {
    return ::open(path, O_RDWR | O_CREAT, 0644);
}
inline int open_rd_raw(const char* path) { return ::open(path, O_RDONLY); }
inline int truncate_raw(int fd, uint64_t off) {
    return ::ftruncate(fd, static_cast<off_t>(off));
}
inline void close_raw(int fd) { ::close(fd); }
inline uint64_t file_size_raw(int fd) {
    const off_t saved = ::lseek(fd, 0, SEEK_CUR);
    const off_t end = ::lseek(fd, 0, SEEK_END);
    if (saved >= 0) ::lseek(fd, saved, SEEK_SET);
    return static_cast<uint64_t>(end < 0 ? 0 : static_cast<uint64_t>(end));
}

}  // namespace io
}  // namespace wal

#endif  // _WIN32

namespace wal {
namespace io {

// ---- 元数据原语（第 1 层补充；实现在 src/wal_io.cpp）---------------------
//
// 目录项操作（rename / unlink）此前由 manifest / seg_index / segment_manager
// 直接调 std::filesystem，模型层完全看不到它们——与「WAL 记录写用
// ::lseek + ::write 绕过模拟层」是同一类漏洞（roadmap 1.1 实际踩过）。
// 统一收敛到这两个入口后，它们才能成为断电模型的观测点（roadmap 1.2）。
//
// 平台差异：`std::filesystem::rename` 在 Windows 上走
// MoveFileExW(MOVEFILE_REPLACE_EXISTING)，会覆盖已存在的目标；CRT 的
// `rename` 则会失败。实现放在 wal_io.cpp（只有那个 TU 引入 <windows.h>）。
//
// 返回 0 = 成功，-1 = 失败（err 非空时写入原因）。`remove_raw` 对
// 「文件本就不存在」不报错，与 std::filesystem::remove 一致。
int rename_raw(const char* from, const char* to, std::string* err = nullptr);
int remove_raw(const char* path, std::string* err = nullptr);
// 文件是否存在（不跟随打开，只查目录项）。meta 模式用它区分
// 「open(O_CREAT) 新建了一个目录项」与「打开已有文件」。
bool exists_raw(const char* path);

}  // namespace io
}  // namespace wal

// ===========================================================================
// 断电模拟层（第 2 层，仅 FAULT_INJECTOR 构建编译；用法见 tests/powercut_test.cpp）
//
// 模型：pwrite 只把数据放进**按路径键控的影子页缓存**（写序队列），fsync 才
// 把影子真正写进文件并刷盘；模拟事件（pwrite / fsync / truncate，全局计数）
// 到达预设编号时进程 **_exit(70)——影子丢弃，未 fsync 的数据全部丢失**，
// 已 fsync 的数据保留。这与断电的关键语义一致：write 成功 ≠ 持久，
// fsync 才是持久点。pread / file_size 读的是「磁盘 + 影子」的合并视图
// （等价于 OS 页缓存的读己之写）。
//
// ## torn write 模式（`power_sim_enable_torn`，对应 roadmap 1.1）
//
// 默认模式**没有撕裂**：一次写要么完整留在影子、要么完全不落盘。真实断电
// 会把一次写在任意字节处截断，磁盘上留下「前半截新数据 + 后半截旧数据」。
// torn 模式在断电瞬间把**在途写的前缀**真正落盘（其余字节保持磁盘原内容）：
//   · 断电事件是 pwrite  → 撕裂该次写本身；
//   · 断电事件是 fsync   → 撕裂该文件影子队列里最后一条（正在刷的那条），
//                          队列中更早的写仍然全丢（主语义不变）。
// 前缀长度取 [1, n-1]：取 0 退化成「全丢」、取 n 退化成「全在」，都不是
// 撕裂。默认由 (seed, 事件号) 决定 —— 同一 seed 完全可复现；也可用
// `fixed_prefix` 钉死某个长度做边界扫描。
//
// ## 元数据丢失模式（`power_sim_enable_meta`，对应 roadmap 1.2）
//
// 前两种模式都把 rename / unlink **立即持久**：断电后目录项变更全在。这是
// 模型的一等偏差（现实中 POSIX 需要 fsync_dir、Windows 根本没有等价原语），
// 于是「目录项持久性」此前零验证覆盖。
//
// meta 模式把 `io::rename_file` / `io::remove_file` / 新建文件的 open 纳入
// 记账：每个操作**立即生效**（后续 open/stat/read 都能看见，与真实页缓存
// 一致），同时记入该文件所属目录的「未持久操作表」；`io::fsync_dir(dir)`
// 才把这张表清空（= 目录项持久点）。断电瞬间，所有未持久操作按**逆序撤销**
// ——磁盘上呈现的世界就是「这些操作从未发生过」：
//   · create 撤销 = 文件不存在（「目录项丢失等价于文件从未出现」）；
//   · rename 撤销 = 目标恢复成旧内容、源文件仍在（.tmp 残留）；
//   · unlink 撤销 = 文件又回来了（「删了但没持久」的真实形态）。
//
// `ignore_dir_sync=true` 把 fsync_dir 视为空操作，用来量化「Windows 上
// kUnsupported / 调用方漏刷目录」的最坏后果（见 tests/meta_test.cpp 的说明）。
//
// **模型偏差（有意为之，解读测试结论时必须知道）**：
//   · 元数据操作默认立即持久：rename / unlink / truncate / 目录项变更不丢失
//     （现实中 POSIX 需 fsync_dir、Windows 无等价原语——引擎已实现
//     fsync_dir 调用链，但本模型证明不了目录项持久性，只验证数据一致性）；
//     meta 模式才注入目录项丢失，三种模式互补而非替代；
//   · 默认无 torn write（页级撕裂由 PageTrailer CRC 单独防御，torn segment
//     tail 由段管理器单独防御）；torn 模式才注入；
//   · **目录本身（mkdir）不在元数据模型内**：只覆盖文件级目录项
//     （create / rename / unlink）。崩溃后「整个 wal 目录消失」这种形态
//     需要父目录的持久性保证，属部署约定，不在本模型范围；
//   · **对文件内容 fsync 不会让它的目录项持久**（严格 POSIX 口径：fsync(fd)
//     只背书内容，目录项要 fsync_dir 才背书）。这是刻意的保守读法——ext4 /
//     XFS 事实上会在 fsync 新文件时顺带提交目录项，把那个实现细节写进模型
//     就等于替平台开脱，像「新建文件后忘了刷目录」这种真实缺口就测不出来了
//     （FilePageStore 正是这么被抓住的，见 design §12.5）；
//   · 绕过 wal::io 的写入（std:: 流、测试自管的 CRT 句柄）不经过模型；
//   · close 不丢影子：真实 OS 的未刷页缓存在 fd 关闭后仍然存在，直到断电。
// ===========================================================================
#ifdef FAULT_INJECTOR

#include <map>
#include <mutex>

namespace wal {
namespace io {

namespace powersim {

struct Run {
    uint64_t off;
    std::vector<unsigned char> data;
};

// 一次元数据操作（meta 模式）。语义见文件头「元数据丢失模式」：
// 立即生效、按目录记账、fsync_dir 才持久、断电时逆序撤销。
//
// `saved` 是**磁盘上**的旧内容（不是「磁盘 + 影子」的合并视图）：撤销
// rename/unlink 恢复的是「崩溃前已经持久的那份字节」，把未 fsync 的影子
// 内容也恢复出来会伪造出「断电后反而多了一段数据」的假象。
struct MetaOp {
    enum class Kind { kCreate, kRename, kUnlink };
    Kind kind{Kind::kCreate};
    std::string path;   // create / unlink：目标；rename：源
    std::string to;     // rename：目标
    std::string dir;    // 记账目录（fsync_dir 的持久化单位）
    bool had_target{false};            // rename 覆盖了原已存在的目标
    std::vector<unsigned char> saved;  // 被覆盖 / 被删除的磁盘内容
};

struct State {
    std::mutex mu;
    bool active{false};
    bool trace{false};
    uint64_t crash_at{0};   // 0 = 只记账不断电
    uint64_t counter{0};
    // torn write 注入（见文件头的「torn write 模式」）。fixed_prefix 为 0
    // 表示前缀长度由 (torn_seed, 事件号) 决定，否则钉死为该值。
    bool torn{false};
    uint64_t torn_seed{1};
    size_t torn_fixed{0};
    // 元数据丢失注入（见文件头的「元数据丢失模式」）
    bool meta{false};
    bool meta_ignore_dir_sync{false};
    uint64_t meta_ops{0};          // 纳入记账的元数据操作数
    uint64_t meta_rolled_back{0};  // 断电时被撤销的元数据操作数
    std::map<int, std::string> fd_path;                    // fd → 打开路径
    std::map<std::string, std::vector<Run>> pend;          // 路径 → 未 fsync 写序
    // 路径 → 未 fsync 的「向扩展方向 truncate」。真实文件系统上 ftruncate
    // 的长度变更同样要先 fsync 才断电安全（否则断电回退到旧长度）；直接
    // truncate_raw 会把扩展出来的零字节立即写进磁盘，让「段头尚未持久」
    // 的崩溃残留段（S4 场景）被误判成「32 字节全零的坏段头」。
    std::map<std::string, uint64_t> pend_size;
    // 目录 → 未 fsync_dir 的元数据操作（按发生顺序；撤销时逆序）
    std::map<std::string, std::vector<MetaOp>> pend_meta;

    // 事件计数。返回 true = 应当在此刻断电。
    bool tick() {
        ++counter;
        return crash_at != 0 && counter == crash_at;
    }
    // 撕裂前缀：范围 [1, n-1]，绝不取 0 或 n —— 那两种分别退化成「全丢」
    // 与「全在」，不构成撕裂。fixed_prefix 越界时夹到 n-1。
    size_t torn_prefix_len(size_t n) const {
        if (n < 2) return 0;
        if (torn_fixed != 0) return torn_fixed >= n ? (n - 1) : torn_fixed;
        // splitmix64：与 counter 混合，使相邻断电点覆盖不同的前缀长度。
        uint64_t x = torn_seed + counter * 0x9E3779B97F4A7C15ull;
        x ^= x >> 30;
        x *= 0xBF58476D1CE4E5B9ull;
        x ^= x >> 27;
        x *= 0x94D049BB133111EBull;
        x ^= x >> 31;
        return 1 + static_cast<size_t>(x % static_cast<uint64_t>(n - 1));
    }
    // 把一次写按前缀**真正落盘**（断电瞬间的硬件行为）。不写后缀：磁盘上
    // 那部分保持原内容，于是出现「半新半旧」。pwrite_raw 不回环进 hook。
    void torn_write(int fd, const unsigned char* data, size_t n, uint64_t off) {
        const size_t k = torn_prefix_len(n);
        if (k == 0) return;
        if (trace) {
            std::fprintf(stderr, "  TORN k=%zu of n=%zu @%llu\n", k, n,
                         static_cast<unsigned long long>(off));
        }
        pwrite_raw(fd, data, k, off);
    }
    // torn 断电时的落盘：该路径未 fsync 队列里**前面**的写完整落盘，最后
    // 一条（正在刷/正在拷的那条）撕裂。
    //
    // 为什么前面的要落盘：真实文件系统按页批量回写，同一 fsync 周期的写
    // 在页缓存里是连续的，断电后表现为「连续前缀 + 半条尾」。若像丢弃整队
    // 那样只落半条尾，磁盘上会留下「段头 + 零区 + 半条记录」的中间洞——
    // 那是另一种故障（文件长度先持久、数据后落盘），由 powercut 的分支
    // 覆盖，不该混进来搅乱对 torn-tail 的判定。
    void torn_flush_queue(int fd, const std::string& path) {
        const auto rit = pend.find(path);
        if (rit == pend.end() || rit->second.empty()) return;
        std::vector<Run>& runs = rit->second;
        for (size_t i = 0; i + 1 < runs.size(); ++i) {
            pwrite_raw(fd, runs[i].data.data(), runs[i].data.size(),
                       runs[i].off);
        }
        const Run& last = runs.back();
        torn_write(fd, last.data.data(), last.data.size(), last.off);
    }
    // ---- 元数据模型：目录 / 内容 / 撤销 -------------------------------
    //
    // 目录名按**字符串**切分并归一化，而不是 std::filesystem::path：后者在
    // Windows 上把分隔符转成反斜杠，会让「rename 记在 "x/wal"、
    // fsync_dir 传 "x\wal"」两边键不相等，整张未持久表永远清不掉。
    static std::string normalize(std::string p) {
        for (char& c : p) {
            if (c == '\\') c = '/';
        }
        size_t n = p.size();
        while (n > 1 && p[n - 1] == '/') --n;
        p.resize(n);
        return p;
    }
    static std::string dir_of(const std::string& path) {
        const size_t pos = path.find_last_of("/\\");
        if (pos == std::string::npos) return std::string(".");
        return normalize(path.substr(0, pos));
    }
    // 读「磁盘上」的内容（raw，不经影子）。文件不存在返回 false。
    static bool read_disk(const std::string& path,
                          std::vector<unsigned char>* out) {
        const int fd = open_rd_raw(path.c_str());
        if (fd < 0) return false;
        const uint64_t n = file_size_raw(fd);
        // 防御：只备份小文件。段文件上限是 segment_capacity（默认 64MB），
        // 超过就不备份——此时撤销会退化为「文件不存在」，宁可少覆盖也不能
        // 因为一次 undo 把内存打爆。
        if (n > (128ull << 20)) {
            close_raw(fd);
            return false;
        }
        out->assign(static_cast<size_t>(n), 0);
        const bool ok = n == 0 || pread_raw(fd, out->data(), out->size(), 0) ==
                                    static_cast<ssize_t>(n);
        close_raw(fd);
        return ok;
    }
    static void restore_file(const std::string& path,
                             const std::vector<unsigned char>& content) {
        const int fd = open_rw_raw(path.c_str());
        if (fd < 0) return;
        if (!content.empty()) {
            pwrite_raw(fd, content.data(), content.size(), 0);
        }
        truncate_raw(fd, content.size());
        fsync_raw(fd);
        close_raw(fd);
    }
    void meta_undo_one(const MetaOp& op) {
        switch (op.kind) {
            case MetaOp::Kind::kCreate:
                // 「文件从未出现」：目录项丢失 = 这个名字不存在。
                remove_raw(op.path.c_str());
                break;
            case MetaOp::Kind::kRename:
                // 先把新内容搬回源名（.tmp 残留），再恢复被覆盖的旧内容。
                rename_raw(op.to.c_str(), op.path.c_str());
                if (op.had_target) restore_file(op.to, op.saved);
                break;
            case MetaOp::Kind::kUnlink:
                // 「删了但没持久」：文件又回来了，内容就是删除前那份。
                restore_file(op.path, op.saved);
                break;
        }
        ++meta_rolled_back;
        if (trace) {
            std::fprintf(stderr, "  META_UNDO %d %s\n",
                         static_cast<int>(op.kind), op.path.c_str());
        }
    }
    void meta_rollback_all() {
        for (auto& kv : pend_meta) {
            std::vector<MetaOp>& ops = kv.second;
            for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
                meta_undo_one(*it);
            }
        }
        pend_meta.clear();
    }
    // 断电：影子丢弃（进程退出即丢），目录项按模型回退。
    //
    // meta 模式下先**关掉所有已知 fd** 再撤销：Windows 上仍被打开的目录项
    // 既不能删除也不能重命名（`_open` 不带 FILE_SHARE_DELETE），而真实断电
    // 里进程一死 fd 就全关了。不先关，create/unlink 的撤销会静默失败，测试
    // 看上去覆盖了目录项丢失、实际只覆盖了「文件还在」那一半。
    [[noreturn]] void crash_now() {
        if (meta) {
            for (const auto& kv : fd_path) close_raw(kv.first);
            fd_path.clear();
            meta_rollback_all();
        }
        _exit(70);
    }
    void trace_ev(const char* kind, const std::string& path, uint64_t off,
                  size_t n, const unsigned char* data = nullptr) {
        if (!trace) return;
        std::fprintf(stderr, "EV %llu %s %s off=%llu n=%zu",
                     static_cast<unsigned long long>(counter), kind,
                     path.c_str(), static_cast<unsigned long long>(off), n);
        if (data != nullptr && n >= 4) {
            std::fprintf(stderr, " head=%02x%02x%02x%02x", data[0], data[1],
                         data[2], data[3]);
        }
        std::fprintf(stderr, "\n");
    }
};

inline State& state() {
    static State s;
    return s;
}

// 断电：影子本来就是内存，进程退出即丢弃。**绝不**运行 atexit / 析构 /
// CRT 缓冲清理——那些会把「未 fsync」的数据偷偷落盘，模拟就失效了。
// 退出码 70 供驱动进程区分「断电」与「正常完成 / 异常」。
// 真正被调用的入口是 State::crash_now()（它还要先回退目录项），见下。

}  // namespace powersim

namespace powersim {

inline void read_trace_env(State& s) {
#ifdef _WIN32
    char buf[8];
    size_t sz = 0;
    if (!getenv_s(&sz, buf, sizeof(buf), "WAL_POWER_TRACE") && sz > 0) {
        s.trace = true;
    }
#else
    if (std::getenv("WAL_POWER_TRACE") != nullptr) s.trace = true;
#endif
}

}  // namespace powersim

// 启用断电模拟。crash_at_event：第 N 个模拟事件触发断电；0 = 只记账不断电
// （用于统计一次工作负载的模拟事件总数）。必须在打开引擎**之前**调用。
inline void power_sim_enable(uint64_t crash_at_event) {
    auto& s = powersim::state();
    std::lock_guard<std::mutex> lk(s.mu);
    s.active = true;
    s.crash_at = crash_at_event;
    s.counter = 0;
    s.torn = false;           // 默认无撕裂，行为与本函数引入时完全一致
    s.torn_seed = 1;
    s.torn_fixed = 0;
    s.meta = false;           // 默认无元数据丢失（目录项立即持久），同上
    s.meta_ignore_dir_sync = false;
    s.pend_meta.clear();
    powersim::read_trace_env(s);
}

// 启用断电模拟 + torn write 注入。seed 决定随机前缀（同 seed 可复现）；
// fixed_prefix > 0 时改用钉死的前缀长度（边界扫描用），0 = 随机。
inline void power_sim_enable_torn(uint64_t crash_at_event, uint64_t seed,
                                  size_t fixed_prefix = 0) {
    auto& s = powersim::state();
    std::lock_guard<std::mutex> lk(s.mu);
    s.active = true;
    s.crash_at = crash_at_event;
    s.counter = 0;
    s.torn = true;
    s.torn_seed = (seed == 0) ? 1 : seed;
    s.torn_fixed = fixed_prefix;
    s.meta = false;
    s.meta_ignore_dir_sync = false;
    s.pend_meta.clear();
    powersim::read_trace_env(s);
}

// 启用断电模拟 + 元数据丢失注入（roadmap 1.2）。文件内容仍按默认模型
// （无撕裂）处理：目录项丢失与数据撕裂是两个独立的故障维度，混在一起
// 跑会让「恢复失败」的归因重新变模糊（1.1 的结论正是靠把两者分开才
// 得到「34 次全部来自页撕裂」）。
//
// ignore_dir_sync=true：把 io::fsync_dir 一律当空操作——用来量化
// 「Windows 上 kUnsupported（或调用方漏刷目录）」的最坏后果。
inline void power_sim_enable_meta(uint64_t crash_at_event,
                                  bool ignore_dir_sync = false) {
    auto& s = powersim::state();
    std::lock_guard<std::mutex> lk(s.mu);
    s.active = true;
    s.crash_at = crash_at_event;
    s.counter = 0;
    s.torn = false;
    s.torn_seed = 1;
    s.torn_fixed = 0;
    s.meta = true;
    s.meta_ignore_dir_sync = ignore_dir_sync;
    s.meta_ops = 0;
    s.meta_rolled_back = 0;
    s.pend_meta.clear();
    powersim::read_trace_env(s);
}

inline bool power_sim_meta_enabled() {
    auto& s = powersim::state();
    std::lock_guard<std::mutex> lk(s.mu);
    return s.meta;
}

// 已被纳入记账的元数据操作数 / 最后一次断电回退的操作数。
inline uint64_t power_sim_meta_ops() {
    auto& s = powersim::state();
    std::lock_guard<std::mutex> lk(s.mu);
    return s.meta_ops;
}

inline uint64_t power_sim_meta_rolled_back() {
    auto& s = powersim::state();
    std::lock_guard<std::mutex> lk(s.mu);
    return s.meta_rolled_back;
}

inline bool power_sim_torn_enabled() {
    auto& s = powersim::state();
    std::lock_guard<std::mutex> lk(s.mu);
    return s.torn;
}

inline bool power_sim_active() {
    auto& s = powersim::state();
    std::lock_guard<std::mutex> lk(s.mu);
    return s.active;
}

// 已发生的模拟事件数（pwrite / fsync / truncate 之和）。
inline uint64_t power_sim_event_count() {
    auto& s = powersim::state();
    std::lock_guard<std::mutex> lk(s.mu);
    return s.counter;
}

namespace powersim {

inline void note_open(int fd, const char* path) {
    auto& s = state();
    if (!s.active) return;
    std::lock_guard<std::mutex> lk(s.mu);
    s.fd_path[fd] = path;
}

inline void note_close(int fd) {
    auto& s = state();
    if (!s.active) return;
    std::lock_guard<std::mutex> lk(s.mu);
    // 只解除 fd → 路径关联；影子保留——真实 OS 的未刷页缓存在 fd 关闭后
    // 仍然存在（同一文件重新打开还能读到），直到断电才消失。
    s.fd_path.erase(fd);
}

// pwrite 的模型接管。返回 -2 = 模型未接管（未启用 / fd 来路不明），
// 调用方回退真实路径。
inline ssize_t hook_pwrite(int fd, const void* buf, size_t n, uint64_t off) {
    auto& s = state();
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.active) return -2;
    const auto pit = s.fd_path.find(fd);
    if (pit == s.fd_path.end()) return -2;
    const unsigned char* b = static_cast<const unsigned char*>(buf);
    s.pend[pit->second].push_back(
        Run{off, std::vector<unsigned char>(b, b + n)});
    if (s.tick()) {
        // 断电瞬间正在拷贝这次写：torn 模式把这一批（含当前写）按序落盘，
        // 当前这条被截断 —— 磁盘上是「连续前缀 + 半条尾」。
        if (s.torn) {
            s.torn_flush_queue(fd, pit->second);
            s.trace_ev("PWRITE_TORN", pit->second, off, n, b);
        } else {
            s.trace_ev("PWRITE", pit->second, off, n, b);
        }
        s.crash_now();
    }
    s.trace_ev("PWRITE", pit->second, off, n, b);
    return static_cast<ssize_t>(n);
}

inline ssize_t hook_pread(int fd, void* buf, size_t n, uint64_t off) {
    auto& s = state();
    std::vector<Run> runs;
    bool hooked = false;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        if (!s.active) return -2;
        const auto pit = s.fd_path.find(fd);
        if (pit == s.fd_path.end()) return -2;
        hooked = true;
        const auto rit = s.pend.find(pit->second);
        if (rit != s.pend.end()) runs = rit->second;
    }
    if (!hooked) return -2;

    // 真实内容打底，影子按写序覆盖（读己之写）
    std::memset(buf, 0, n);
    const ssize_t r = pread_raw(fd, buf, n, off);
    if (r < 0) return r;
    uint64_t extent = (r > 0) ? off + static_cast<uint64_t>(r) : off;
    unsigned char* out = static_cast<unsigned char*>(buf);
    for (const Run& run : runs) {
        const uint64_t run_end = run.off + run.data.size();
        if (run_end > extent) extent = run_end;
        if (run_end <= off) continue;
        if (run.off >= off + static_cast<uint64_t>(n)) continue;
        const size_t src = (run.off < off)
                               ? static_cast<size_t>(off - run.off)
                               : 0;
        const uint64_t dst_u = (run.off < off) ? off : run.off;
        const size_t dst = static_cast<size_t>(dst_u - off);
        size_t cnt = run.data.size() - src;
        if (cnt > n - dst) cnt = n - dst;
        std::memcpy(out + dst, run.data.data() + src, cnt);
    }
    const uint64_t avail =
        (extent > off) ? (extent - off) : 0;
    return static_cast<ssize_t>(
        (avail < static_cast<uint64_t>(n)) ? avail : static_cast<uint64_t>(n));
}

inline int hook_fsync(int fd) {
    auto& s = state();
    {
        std::lock_guard<std::mutex> lk(s.mu);
        if (!s.active) return -2;
        if (s.tick()) {
            // 断电在 fsync 生效前。torn 模式模拟「刷到一半」：队列里前面的
            // 写完整落盘，最后一条（正在刷的那条）撕裂。
            if (s.torn) {
                const auto pit = s.fd_path.find(fd);
                if (pit != s.fd_path.end()) {
                    const auto rit = s.pend.find(pit->second);
                    if (rit != s.pend.end() && !rit->second.empty()) {
                        s.trace_ev("FSYNC_TORN", pit->second,
                                   rit->second.back().off,
                                   rit->second.back().data.size());
                    }
                    s.torn_flush_queue(fd, pit->second);
                }
            }
            s.crash_now();
        }
        s.trace_ev("FSYNC", s.fd_path.count(fd) ? s.fd_path[fd] : "?", 0, 0);
        const auto pit = s.fd_path.find(fd);
        if (pit != s.fd_path.end()) {
            const auto rit = s.pend.find(pit->second);
            if (rit != s.pend.end()) {
                // 影子按写序落盘；真实 pwrite 不回环进 hook（raw 直达）
                for (const Run& run : rit->second) {
                    pwrite_raw(fd, run.data.data(), run.data.size(), run.off);
                }
                rit->second.clear();
            }
            const auto sit = s.pend_size.find(pit->second);
            if (sit != s.pend_size.end() && sit->second > file_size_raw(fd)) {
                truncate_raw(fd, sit->second);
            }
            s.pend_size.erase(pit->second);
        }
    }
    return fsync_raw(fd);
}

inline int hook_truncate(int fd, uint64_t off) {
    auto& s = state();
    const uint64_t real_size = file_size_raw(fd);
    {
        std::lock_guard<std::mutex> lk(s.mu);
        if (!s.active) return -2;
        if (s.tick()) s.crash_now();
        const auto pit = s.fd_path.find(fd);
        if (pit != s.fd_path.end()) {
            const auto rit = s.pend.find(pit->second);
            if (rit != s.pend.end()) {
                // 截断点以下的影子保留（真实页缓存语义：截断丢弃的是
                // off 之后的数据，之前的数据仍未 fsync），之上的丢弃。
                std::vector<Run> kept;
                for (Run& run : rit->second) {
                    if (run.off >= off) continue;
                    if (run.off + run.data.size() <= off) {
                        kept.push_back(std::move(run));
                        continue;
                    }
                    // 跨截断点：拆分，保留 off 以下部分
                    const size_t keep =
                        static_cast<size_t>(off - run.off);
                    kept.push_back(
                        Run{run.off, std::vector<unsigned char>(
                                         run.data.begin(),
                                         run.data.begin() +
                                             static_cast<ptrdiff_t>(keep))});
                }
                rit->second = std::move(kept);
            }
            if (off > real_size) {
                // **扩展方向的 truncate 走影子**：ftruncate 的长度变更在
                // fsync 之前不断电安全。立即 truncate_raw 会把零字节扩展
                // 直接落盘（见 pend_size 注释）。
                s.pend_size[pit->second] = off;
                return 0;
            }
            // 收缩：模型偏差（立即持久）。同时清掉旧 pend_size。
            s.pend_size.erase(pit->second);
        }
    }
    return truncate_raw(fd, off);
}

inline uint64_t hook_file_size(int fd, uint64_t real_size) {
    auto& s = state();
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.active) return real_size;
    const auto pit = s.fd_path.find(fd);
    if (pit == s.fd_path.end()) return real_size;
    uint64_t sz = real_size;
    const auto rit = s.pend.find(pit->second);
    if (rit != s.pend.end()) {
        for (const Run& run : rit->second) {
            const uint64_t end = run.off + run.data.size();
            if (end > sz) sz = end;
        }
    }
    const auto sit = s.pend_size.find(pit->second);
    if (sit != s.pend_size.end() && sit->second > sz) sz = sit->second;
    return sz;
}

// ---- 元数据模型（roadmap 1.2）----------------------------------------

struct MetaMode {
    bool on{false};
    bool ignore_dir_sync{false};
};

inline MetaMode meta_mode() {
    auto& s = state();
    std::lock_guard<std::mutex> lk(s.mu);
    return MetaMode{s.active && s.meta, s.meta_ignore_dir_sync};
}

// 真正动手**之前**把撤销所需的旧内容抓下来（rename 覆盖目标不可逆，
// unlink 之后内容也读不回来，只能提前备份）。
inline void meta_prepare_rename(const std::string& from, const std::string& to,
                                MetaOp* op) {
    op->kind = MetaOp::Kind::kRename;
    op->path = from;
    op->to = to;
    op->dir = State::dir_of(from);
    op->had_target = State::read_disk(to, &op->saved);
}

inline void meta_prepare_remove(const std::string& path, MetaOp* op) {
    op->kind = MetaOp::Kind::kUnlink;
    op->path = path;
    op->dir = State::dir_of(path);
    State::read_disk(path, &op->saved);
}

// 操作已成功执行：记账，并把该目录的「未持久窗口」再推进一步。
// 影子写序必须跟着文件走（rename）或消失（unlink），否则后续 pread 会把
// 新内容合并到已经不存在的路径上，读己之写立刻失真。
inline void meta_publish(MetaOp op) {
    auto& s = state();
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.active || !s.meta) return;
    if (op.kind == MetaOp::Kind::kRename) {
        const auto it = s.pend.find(op.path);
        if (it != s.pend.end()) {
            s.pend[op.to] = std::move(it->second);
            s.pend.erase(it);
        }
        const auto si = s.pend_size.find(op.path);
        if (si != s.pend_size.end()) {
            s.pend_size[op.to] = si->second;
            s.pend_size.erase(si);
        }
        // fd → 路径也要跟着改：rename 之后仍持有 fd 的调用方再 pwrite，
        // 数据必须记在新名字下，否则「读己之写」会落在已经不存在的路径上。
        for (auto& kv : s.fd_path) {
            if (kv.second == op.path) kv.second = op.to;
        }
    } else if (op.kind == MetaOp::Kind::kUnlink) {
        s.pend.erase(op.path);
        s.pend_size.erase(op.path);
    }
    s.trace_ev(op.kind == MetaOp::Kind::kRename
                   ? "RENAME"
                   : (op.kind == MetaOp::Kind::kUnlink ? "UNLINK" : "CREATE"),
               op.path, 0, op.saved.size());
    s.pend_meta[op.dir].push_back(std::move(op));
    ++s.meta_ops;
    if (s.tick()) s.crash_now();
}

// open_rw 新建了一个目录项。
inline void hook_meta_create(const std::string& path) {
    auto& s = state();
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.active || !s.meta) return;
    MetaOp op;
    op.kind = MetaOp::Kind::kCreate;
    op.path = path;
    op.dir = State::dir_of(path);
    s.trace_ev("CREATE", path, 0, 0);
    s.pend_meta[op.dir].push_back(std::move(op));
    ++s.meta_ops;
    if (s.tick()) s.crash_now();
}

// fsync_dir 的模型接管。persisted=false 表示这次刷目录没有产生持久化效果
// （Windows kUnsupported，或 ignore_dir_sync 的最坏情况）——该目录下的
// 未持久操作**继续可丢**。
//
// 顺序：先清算再 tick。断电正好落在 fsync_dir 这个事件上时取「刷成功了」
// 这条分支；「刷到一半」那条分支由**前一个**事件（操作还挂在表里）覆盖，
// 两个分支都在逐点扫描的范围里，不会漏。
inline void hook_dir_sync(const std::string& dir_path, bool persisted) {
    auto& s = state();
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.active || !s.meta) return;
    s.trace_ev(persisted ? "FSYNCDIR" : "FSYNCDIR_NOOP", dir_path, 0, 0);
    if (persisted) s.pend_meta.erase(State::normalize(dir_path));
    if (s.tick()) s.crash_now();
}

}  // namespace powersim

// ---- 公共入口（第 3 层）：FAULT_INJECTOR 构建走模拟层 ------------------

inline ssize_t pread(int fd, void* buf, size_t n, uint64_t off) {
    const ssize_t hooked = powersim::hook_pread(fd, buf, n, off);
    return hooked == -2 ? pread_raw(fd, buf, n, off) : hooked;
}
inline ssize_t pwrite(int fd, const void* buf, size_t n, uint64_t off) {
    const ssize_t hooked = powersim::hook_pwrite(fd, buf, n, off);
    return hooked == -2 ? pwrite_raw(fd, buf, n, off) : hooked;
}
inline int fsync(int fd) {
    const int hooked = powersim::hook_fsync(fd);
    return hooked == -2 ? fsync_raw(fd) : hooked;
}
inline int open_rw(const char* path) {
    // meta 模式：open(O_CREAT) 可能新建一个目录项，这件事必须在 open **之前**
    // 判定——open 之后「新建」与「已存在」就无法区分了。
    const bool meta_on = powersim::meta_mode().on;
    const bool existed = !meta_on || exists_raw(path);
    const int fd = open_rw_raw(path);
    if (fd >= 0 && !existed) powersim::hook_meta_create(path);
    powersim::note_open(fd, path);
    return fd;
}
inline int open_rd(const char* path) {
    const int fd = open_rd_raw(path);
    powersim::note_open(fd, path);
    return fd;
}
inline int rename_file(const char* from, const char* to,
                       std::string* err = nullptr) {
    const powersim::MetaMode mode = powersim::meta_mode();
    powersim::MetaOp op;
    if (mode.on) powersim::meta_prepare_rename(from, to, &op);
    const int rc = rename_raw(from, to, err);
    if (mode.on && rc == 0) powersim::meta_publish(std::move(op));
    return rc;
}
inline int remove_file(const char* path, std::string* err = nullptr) {
    const powersim::MetaMode mode = powersim::meta_mode();
    powersim::MetaOp op;
    if (mode.on) powersim::meta_prepare_remove(path, &op);
    const int rc = remove_raw(path, err);
    if (mode.on && rc == 0) powersim::meta_publish(std::move(op));
    return rc;
}
inline int truncate(int fd, uint64_t off) {
    const int hooked = powersim::hook_truncate(fd, off);
    return hooked == -2 ? truncate_raw(fd, off) : hooked;
}
inline void close(int fd) {
    powersim::note_close(fd);
    close_raw(fd);
}
inline uint64_t file_size(int fd) {
    return powersim::hook_file_size(fd, file_size_raw(fd));
}

}  // namespace io
}  // namespace wal

#else  // 非 FAULT_INJECTOR 构建：直接转发平台原语，零开销

namespace wal {
namespace io {

inline ssize_t pread(int fd, void* buf, size_t n, uint64_t off) {
    return pread_raw(fd, buf, n, off);
}
inline ssize_t pwrite(int fd, const void* buf, size_t n, uint64_t off) {
    return pwrite_raw(fd, buf, n, off);
}
inline int fsync(int fd) { return fsync_raw(fd); }
inline int open_rw(const char* path) { return open_rw_raw(path); }
inline int open_rd(const char* path) { return open_rd_raw(path); }
inline int rename_file(const char* from, const char* to,
                       std::string* err = nullptr) {
    return rename_raw(from, to, err);
}
inline int remove_file(const char* path, std::string* err = nullptr) {
    return remove_raw(path, err);
}
inline int truncate(int fd, uint64_t off) { return truncate_raw(fd, off); }
inline void close(int fd) { close_raw(fd); }
inline uint64_t file_size(int fd) { return file_size_raw(fd); }

}  // namespace io
}  // namespace wal

#endif  // FAULT_INJECTOR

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
