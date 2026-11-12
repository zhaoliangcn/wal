// seg_index.cpp —— 每段稀疏索引边车文件
#include "wal/seg_index.h"

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>

#include "wal/crc32c.h"
#include "wal/wal_io.h"

namespace fs = std::filesystem;

namespace wal {

namespace {

// 边车文件名的 stem，如 "0000000000000003"
std::string index_stem(uint64_t seg_no) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%016llx",
                  static_cast<unsigned long long>(seg_no));
    return std::string(buf);
}

}  // namespace

std::string seg_index_filename(uint64_t seg_no) {
    return index_stem(seg_no) + ".idx";
}

bool seg_index_write(const std::string& path, uint64_t seg_no,
                     const SegIndexEntries& entries, uint32_t stride,
                     std::string* err) {
    std::vector<std::byte> buf(sizeof(SegIndexHeader) +
                               entries.size() * sizeof(SegIndexEntry));
    SegIndexHeader h{};
    h.magic = kSegIndexMagic;
    h.version = kSegIndexVersion;
    h.flags = 0;
    h.segment_no = seg_no;
    h.entry_count = static_cast<uint32_t>(entries.size());
    h.entry_stride = stride;
    h.reserved = 0;

    size_t off = sizeof(SegIndexHeader);
    for (const auto& e : entries) {
        SegIndexEntry se;
        se.lsn = e.first;
        se.offset = e.second;
        std::memcpy(buf.data() + off, &se, sizeof(se));
        off += sizeof(se);
    }

    // CRC 口径与 manifest 一致：把 crc 字段清零后对整个缓冲区算一次，
    // 直接存结果（crc32c() 已含 init 与末尾取反，不要再取反一次）。
    h.crc32c = 0;
    std::memcpy(buf.data(), &h, sizeof(h));
    h.crc32c = crc32c(buf.data(), buf.size());
    std::memcpy(buf.data(), &h, sizeof(h));

    // 先写 .tmp 再 rename：rename 在同一目录内是原子的，故读者要么看到
    // 完整的旧文件、要么看到完整的新文件，绝不会看到半截。
    const std::string tmp = path + ".tmp";
    const int fd = io::open_rw(tmp.c_str());
    if (fd < 0) {
        if (err) *err = "open failed: " + tmp;
        return false;
    }
    const ssize_t n = io::pwrite(fd, buf.data(), buf.size(), 0);
    io::fsync(fd);
    io::close(fd);
    if (n != static_cast<ssize_t>(buf.size())) {
        if (err) *err = "short write: " + tmp;
        std::error_code ec;
        fs::remove(tmp, ec);
        return false;
    }
    std::error_code ec;
    fs::rename(tmp, path, ec);
    if (ec) {
        if (err) *err = "rename failed: " + tmp + " -> " + path;
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

bool seg_index_read(const std::string& path, uint64_t expect_seg_no,
                    SegIndexEntries* out, uint32_t* stride_out,
                    std::string* err) {
    const int fd = io::open_rd(path.c_str());
    if (fd < 0) {
        if (err) *err = "open failed: " + path;
        return false;
    }

    SegIndexHeader h{};
    const bool got_hdr =
        io::pread(fd, &h, sizeof(h), 0) == static_cast<ssize_t>(sizeof(h));
    if (!got_hdr || h.magic != kSegIndexMagic ||
        h.version != kSegIndexVersion || h.segment_no != expect_seg_no) {
        // 索引属于别的段 / 版本不符 / 截断 → 不可用，回退全扫
        if (err) *err = "seg index header invalid: " + path;
        io::close(fd);
        return false;
    }
    // entry_count 声明的数量若与文件长度不符，说明边车被截断 → 不可用
    const uint64_t fsize = static_cast<uint64_t>(io::file_size(fd));
    const uint64_t need = sizeof(SegIndexHeader) +
                          static_cast<uint64_t>(h.entry_count) *
                              sizeof(SegIndexEntry);
    if (fsize != need) {
        if (err) *err = "seg index length mismatch: " + path;
        io::close(fd);
        return false;
    }

    std::vector<std::byte> body(static_cast<size_t>(
        fsize - sizeof(SegIndexHeader)));
    if (!body.empty() &&
        io::pread(fd, body.data(), body.size(), sizeof(SegIndexHeader)) !=
            static_cast<ssize_t>(body.size())) {
        if (err) *err = "seg index body read failed: " + path;
        io::close(fd);
        return false;
    }

    // CRC 口径与写入端一致：crc 字段清零后整块算，比对直接相等
    // （不要再取反——crc32c() 已做 init 与末尾取反）。
    std::vector<std::byte> all(need);
    std::memcpy(all.data(), &h, sizeof(h));
    if (!body.empty()) {
        std::memcpy(all.data() + sizeof(h), body.data(), body.size());
    }
    const uint32_t saved = h.crc32c;
    h.crc32c = 0;
    std::memcpy(all.data(), &h, sizeof(h));
    const uint32_t c = crc32c(all.data(), all.size());
    if (c != saved) {
        if (err) *err = "seg index CRC mismatch: " + path;
        io::close(fd);
        return false;
    }

    out->clear();
    out->reserve(h.entry_count);
    size_t off = 0;
    for (uint32_t i = 0; i < h.entry_count; ++i) {
        SegIndexEntry se{};
        std::memcpy(&se, body.data() + off, sizeof(se));
        off += sizeof(se);
        out->emplace_back(se.lsn, se.offset);
    }
    if (stride_out != nullptr) *stride_out = h.entry_stride;
    io::close(fd);
    return true;
}

bool seg_index_seek(const SegIndexEntries& entries, Lsn lsn,
                    uint64_t* offset_out) {
    if (entries.empty()) return false;
    // 找最后一个 lsn <= 目标值
    size_t lo = 0, hi = entries.size();
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (entries[mid].first <= lsn) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo == 0) {
        // 目标 LSN 小于第一条索引记录 —— 只能从段首扫
        return false;
    }
    *offset_out = entries[lo - 1].second;
    return true;
}

void seg_index_remove(const std::string& path) {
    std::error_code ec;
    fs::remove(path, ec);
}

}  // namespace wal