// segment_reader.cpp —— 只读段访问的实现
//
// 判据逐条对应 src/segment_manager.cpp 的 scan_segment。这里的每一条都是
// 「引擎能打开 ⇒ 这里也必须放行」与「引擎会拒绝 ⇒ 这里也必须拒绝」的双向
// 约束；注释里的行号会漂移，以函数名为准。
#include "wal/segment_reader.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <vector>

#include "wal/checkpoint.h"
#include "wal/crc32c.h"
#include "wal/wal_io.h"

namespace wal {
namespace {
constexpr size_t kCopyChunk = 1u << 20;  // 1 MiB
}  // namespace

bool pread_exact(int fd, uint64_t off, void* buf, size_t n) {
    auto* p = static_cast<std::byte*>(buf);
    size_t done = 0;
    while (done < n) {
        const ssize_t r = io::pread(fd, p + done, n - done, off + done);
        if (r <= 0) return false;
        done += static_cast<size_t>(r);
    }
    return true;
}

bool pwrite_exact(int fd, uint64_t off, const void* buf, size_t n) {
    const auto* p = static_cast<const std::byte*>(buf);
    size_t done = 0;
    while (done < n) {
        const ssize_t r = io::pwrite(fd, p + done, n - done, off + done);
        if (r <= 0) return false;
        done += static_cast<size_t>(r);
    }
    return true;
}

SegmentScan scan_segment_ro(const std::string& path, uint64_t expect_seg) {
    SegmentScan res;
    res.seg_no = expect_seg;

    const int fd = io::open_rd(path.c_str());
    if (fd < 0) {
        res.error = "open failed: " + path;
        return res;
    }
    const uint64_t fsize = io::file_size(fd);

    // 文件短于段头 ⇒ 段滚动「创建文件 / 写段头」之间崩溃的残留。
    // 不是损坏（segment_manager.cpp 的 scan_segment 同判据），但它不含任何
    // 记录，备份时既不能拷也不能当成损坏。
    if (fsize < kSegmentHeaderSize) {
        io::close(fd);
        res.truncated_header = true;
        return res;
    }

    SegmentHeader hdr{};
    if (!pread_exact(fd, 0, &hdr, sizeof(hdr)) || hdr.magic != kSegmentMagic) {
        io::close(fd);
        res.error = "segment header invalid: " + path;
        return res;
    }
    // 只拒绝**更高**版本（format.h 的兼容策略）；更低版本是坏数据，交给下面的
    // CRC 判定，不在这里发明第二套兼容规则。
    if (hdr.version > kFormatVersion) {
        io::close(fd);
        res.error = "unsupported segment format version " +
                    std::to_string(hdr.version) + ": " + path;
        return res;
    }
    if (segment_header_crc(hdr) != hdr.crc32c) {
        io::close(fd);
        res.error = "segment header CRC mismatch: " + path;
        return res;
    }
    if (hdr.segment_no != expect_seg) {
        io::close(fd);
        res.error = "segment_no in header (" + std::to_string(hdr.segment_no) +
                    ") != filename (" + std::to_string(expect_seg) +
                    "): " + path;
        return res;
    }

    uint64_t off = kSegmentHeaderSize;
    uint64_t last_valid = kSegmentHeaderSize;
    while (off + sizeof(WalRecordHeader) <= fsize) {
        WalRecordHeader rh{};
        if (!pread_exact(fd, off, &rh, sizeof(rh))) break;
        if (rh.magic != kRecordMagic) {
            res.error = "record magic mismatch at offset " + std::to_string(off) +
                        ": " + path;
            break;
        }
        const uint64_t total = sizeof(WalRecordHeader) + rh.length;
        if (off + total > fsize) break;  // 合法 torn 尾

        std::vector<std::byte> body(rh.length);
        if (rh.length > 0 && !pread_exact(fd, off + sizeof(WalRecordHeader),
                                          body.data(), rh.length)) {
            break;  // 合法 torn 尾
        }
        if (!verify_record(rh, body.empty() ? nullptr : body.data())) {
            // 声明长度能读完但校验失败：仅当它是文件最后一条时算 torn，
            // 否则是真实损坏。
            if (off + total >= fsize) break;
            res.error = "record CRC mismatch at offset " + std::to_string(off) +
                        " (lsn=" + std::to_string(rh.lsn) + "): " + path;
            break;
        }

        if (rh.type == static_cast<uint32_t>(RecordType::CHECKPOINT_END)) {
            // 必须**能解码**才算：只看 type 会把「声明自己是检查点、body
            // 却坏了」的记录当成可恢复点，而 recover() 会在那里失败。
            const Result<CheckpointData> ck = decode_checkpoint(body);
            if (ck.ok()) res.checkpoint_lsn = rh.lsn;
        }

        if (res.first_lsn == kNullLsn) res.first_lsn = rh.lsn;
        res.last_lsn = rh.lsn;
        ++res.records;
        last_valid = off + total;
        off += total;
    }
    io::close(fd);
    res.valid_bytes = last_valid;
    return res;
}

Status copy_prefix(const std::string& src, const std::string& dst, uint64_t limit,
                   uint32_t* crc_out, uint64_t* bytes_out) {
    const int rfd = io::open_rd(src.c_str());
    if (rfd < 0) return Status::Err("open failed: " + src);
    const uint64_t fsize = io::file_size(rfd);
    if (fsize < limit) {
        io::close(rfd);
        return Status::Err("source shrank while copying: " + src);
    }

    std::error_code ec;
    std::filesystem::remove(dst, ec);  // open_rw 不截断已存在的文件
    const int wfd = io::open_rw(dst.c_str());
    if (wfd < 0) {
        io::close(rfd);
        return Status::Err("create failed: " + dst);
    }

    std::vector<std::byte> buf(kCopyChunk);
    uint32_t crc = 0xFFFFFFFFu;
    uint64_t off = 0;
    while (off < limit) {
        const size_t want =
            static_cast<size_t>(std::min<uint64_t>(kCopyChunk, limit - off));
        if (!pread_exact(rfd, off, buf.data(), want)) {
            io::close(rfd);
            io::close(wfd);
            return Status::Err("short read at " + std::to_string(off) + ": " + src);
        }
        crc = crc32c_extend(crc, buf.data(), want);
        if (!pwrite_exact(wfd, off, buf.data(), want)) {
            io::close(rfd);
            io::close(wfd);
            return Status::Err("short write at " + std::to_string(off) + ": " + dst);
        }
        off += want;
    }
    const int frc = io::fsync(wfd);
    io::close(rfd);
    io::close(wfd);
    if (frc != 0) return Status::Err("fsync failed: " + dst);

    if (crc_out) *crc_out = crc ^ 0xFFFFFFFFu;
    if (bytes_out) *bytes_out = limit;
    return Status::Ok();
}

Status sync_dir(const std::string& dir) {
    std::string err;
    const io::DirSyncResult rc = io::fsync_dir(dir, &err);
    if (rc == io::DirSyncResult::kFailed) {
        return Status::Err("fsync_dir failed: " + dir + ": " + err);
    }
    return Status::Ok();
}

}  // namespace wal
