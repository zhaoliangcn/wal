// manifest.cpp —— 段目录清单的读写（append-only）
#include "wal/manifest.h"

#include <cstring>
#include <filesystem>
#include <vector>

#include "wal/crc32c.h"
#include "wal/wal_io.h"

namespace wal {

const char* manifest_filename() { return "wal_manifest.bin"; }

namespace {

constexpr size_t kEntryCrcCover = offsetof(ManifestEntry, crc32c);

uint32_t entry_crc(const ManifestEntry& e) {
    ManifestEntry tmp = e;
    tmp.crc32c = 0;
    return crc32c(&tmp, kEntryCrcCover);
}

std::string parent_dir(const std::string& path) {
    const std::filesystem::path p(path);
    const std::filesystem::path par = p.parent_path();
    return par.empty() ? std::string(".") : par.string();
}

// 目录项持久化。`fsync(fd)` 只保证文件内容，不保证「这个文件/这次 rename
// 存在于目录里」。崩溃后目录项丢失等价于文件从未出现，因此清单的 rename
// 与首次创建都必须再刷一次父目录。
//
// 返回值约定：只有 kFailed 才是错误。Windows 返回 kUnsupported —— 那意味着
// 「本次没有持久化，且平台无法做到」，既不伪造成功，也不让调用方误以为
// 写清单失败而中止（那会让一次合法的段滚动被当成致命错误）。
bool sync_parent_dir(const std::string& path, const char* what, std::string* err) {
    std::string derr;
    const io::DirSyncResult ds = io::fsync_dir(parent_dir(path), &derr);
    if (ds == io::DirSyncResult::kFailed) {
        if (err != nullptr) {
            *err = std::string(what) + " directory fsync failed: " + derr;
        }
        return false;
    }
    return true;
}

}  // namespace

bool manifest_load(const std::string& path, std::vector<ManifestEntry>* out,
                   std::string* err) {
    out->clear();
    const int fd = io::open_rd(path.c_str());
    if (fd < 0) {
        if (err) *err = "manifest not found: " + path;
        return false;
    }

    ManifestHeader hdr{};
    if (io::pread(fd, &hdr, sizeof(hdr), 0) !=
        static_cast<ssize_t>(sizeof(hdr))) {
        io::close(fd);
        if (err) *err = "manifest header unreadable: " + path;
        return false;
    }
    if (hdr.magic != kManifestMagic || hdr.version != kManifestVersion) {
        io::close(fd);
        if (err) *err = "manifest magic/version mismatch: " + path;
        return false;
    }

    const uint64_t fsize = io::file_size(fd);
    const uint64_t n = (fsize - sizeof(hdr)) / sizeof(ManifestEntry);

    // 尾部可能因崩溃而不完整：只读取完整条目
    const uint64_t whole = (fsize - sizeof(hdr)) / sizeof(ManifestEntry);
    const uint64_t partial = (fsize - sizeof(hdr)) % sizeof(ManifestEntry);
    if (partial != 0 && err) {
        *err = "manifest has a torn tail entry; ignoring it";
    }
    (void)n;

    std::vector<ManifestEntry> entries;
    entries.reserve(static_cast<size_t>(whole));
    for (uint64_t i = 0; i < whole; ++i) {
        ManifestEntry e{};
        if (io::pread(fd, &e, sizeof(e),
                      sizeof(hdr) + i * sizeof(ManifestEntry)) !=
            static_cast<ssize_t>(sizeof(e))) {
            break;
        }
        if (entry_crc(e) != e.crc32c) {
            if (err) {
                *err = "manifest entry " + std::to_string(i) +
                       " CRC mismatch; truncating manifest here";
            }
            break;  // 后续条目同样不可信
        }
        entries.push_back(e);
    }
    io::close(fd);

    if (entries.empty()) {
        if (err && err->empty()) *err = "manifest has no usable entries";
        return false;
    }
    out->swap(entries);
    return true;
}

bool manifest_append(const std::string& path, const ManifestEntry& e,
                     std::string* err) {
    ManifestEntry rec = e;
    rec.crc32c = entry_crc(rec);

    const int fd = io::open_rw(path.c_str());
    if (fd < 0) {
        if (err) *err = "manifest open failed: " + path;
        return false;
    }
    // 新建时先写头；已存在则保留既有条目直接追加
    const uint64_t fsize = io::file_size(fd);
    uint64_t off;
    bool created_new = false;
    if (fsize == 0) {
        created_new = true;
        ManifestHeader hdr{};
        hdr.magic = kManifestMagic;
        hdr.version = kManifestVersion;
        hdr.entry_count = 0;
        if (io::pwrite(fd, &hdr, sizeof(hdr), 0) !=
            static_cast<ssize_t>(sizeof(hdr))) {
            io::close(fd);
            if (err) *err = "manifest header write failed: " + path;
            return false;
        }
        off = sizeof(hdr);
    } else if (fsize < sizeof(ManifestHeader)) {
        // 头写了一半（崩溃），无法安全追加
        io::close(fd);
        if (err) *err = "manifest header torn; rewrite required";
        return false;
    } else {
        // 上一次 append 可能在条目中间崩溃，留下一个**撕裂的尾部**：
        // fsize - header 不是条目大小的整数倍。直接按 fsize 追加会让这个
        // 半截条目永远留在清单中间，下次 load 的「逐条校验」从这里停止，
        // 于是**所有后续条目都读不到**——清单永久失效，每次 open 都退化成
        // 全目录扫描。先把这个不完整尾巴截掉，再在完整边界上追加。
        const uint64_t pay = fsize - sizeof(ManifestHeader);
        const uint64_t partial = pay % sizeof(ManifestEntry);
        if (partial != 0) {
            const uint64_t aligned = fsize - partial;
            if (io::truncate(fd, aligned) != 0) {
                io::close(fd);
                if (err) *err = "manifest torn tail truncate failed: " + path;
                return false;
            }
            off = aligned;
        } else {
            off = fsize;
        }
    }

    if (io::pwrite(fd, &rec, sizeof(rec), off) !=
        static_cast<ssize_t>(sizeof(rec))) {
        io::close(fd);
        if (err) *err = "manifest entry write failed: " + path;
        return false;
    }
    // 清单必须先于任何依赖它的状态生效 → 立即 fsync
    if (io::fsync(fd) != 0) {
        io::close(fd);
        if (err) *err = "manifest fsync failed: " + path;
        return false;
    }
    io::close(fd);
    // 首次创建：文件内容的 fsync 不含「目录里出现了这个文件」这一事实，
    // 崩溃后清单可能整个消失——open 会退化为全量扫描（正确但慢），
    // 更糟的是若此时还有段文件已被回收，就会丢历史。刷一次父目录。
    if (created_new && !sync_parent_dir(path, "manifest create", err)) {
        return false;
    }
    return true;
}

bool manifest_rewrite(const std::string& path,
                      const std::vector<ManifestEntry>& entries,
                      std::string* err) {
    std::vector<ManifestEntry> recs;
    recs.reserve(entries.size());
    for (const ManifestEntry& e : entries) {
        ManifestEntry rec = e;
        rec.crc32c = entry_crc(rec);
        recs.push_back(rec);
    }

    // 先写临时文件再 rename，避免写到一半留下不可用清单
    const std::string tmp = path + ".tmp";
    const int fd = io::open_rw(tmp.c_str());
    if (fd < 0) {
        if (err) *err = "manifest temp open failed: " + tmp;
        return false;
    }
    ManifestHeader hdr{};
    hdr.magic = kManifestMagic;
    hdr.version = kManifestVersion;
    hdr.entry_count = static_cast<uint32_t>(recs.size());
    if (io::pwrite(fd, &hdr, sizeof(hdr), 0) !=
        static_cast<ssize_t>(sizeof(hdr))) {
        io::close(fd);
        if (err) *err = "manifest temp header write failed";
        return false;
    }
    if (!recs.empty() &&
        io::pwrite(fd, recs.data(), recs.size() * sizeof(ManifestEntry),
                   sizeof(hdr)) !=
            static_cast<ssize_t>(recs.size() * sizeof(ManifestEntry))) {
        io::close(fd);
        if (err) *err = "manifest temp entries write failed";
        return false;
    }
    if (io::fsync(fd) != 0) {
        io::close(fd);
        if (err) *err = "manifest temp fsync failed";
        return false;
    }
    io::close(fd);

    // 走 io::rename_file 而不是 std::filesystem::rename：目录项操作必须
    // 记进断电模拟层（roadmap 1.2），否则「rename 已生效但没持久」这条
    // 路径（清单被回退成旧版本、.tmp 残留）永远测不到。
    std::string rerr;
    if (io::rename_file(tmp.c_str(), path.c_str(), &rerr) != 0) {
        if (err) *err = "manifest rename failed: " + rerr;
        return false;
    }
    // rename 只改了目录项，rename 本身不持久：崩溃后可能看到旧清单（旧清单
    // 也完整，只是落后，安全）也可能看到新清单。真正危险的是「tmp 还在、
    // 目标被替换了一半」——那是文件系统保证之外的事。刷父目录把「rename
    // 已发生」落盘，使下次 open 只会二选一地看到旧或新清单。
    if (!sync_parent_dir(path, "manifest rename", err)) {
        return false;
    }
    return true;
}

}  // namespace wal
