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
    if (fsize == 0) {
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
        off = fsize;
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

    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        if (err) *err = "manifest rename failed: " + ec.message();
        return false;
    }
    return true;
}

}  // namespace wal
