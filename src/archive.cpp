// archive.cpp —— 按段归档（WAL 冷存）与 kBackup 水位接入
//
// 写入序是正确性的核心，见 archive.h 的说明：
//   copy → fsync(file) → rename → fsync(dir) → index append → fsync(index) → advance
// 每一步之间崩溃都只能留下「文件多、索引少」，即良性孤儿；绝不会留下
// 「索引有、文件没有」，因为索引条目永远在文件已经落地并被目录项 fsync
// 之后才追加。
#include "wal/archive.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include "wal/crc32c.h"
#include "wal/dir_lock.h"
#include "wal/fault_injector.h"
#include "wal/format.h"
#include "wal/segment_reader.h"
#include "wal/wal_io.h"

namespace wal {
namespace {

namespace fs = std::filesystem;

constexpr size_t kReadChunk = 1u << 20;  // 1 MiB

uint32_t header_crc(const ArchiveHeader& h) {
    return crc32c(&h, offsetof(ArchiveHeader, crc32c));
}

uint32_t entry_crc(const ArchiveEntry& e) {
    return crc32c(&e, offsetof(ArchiveEntry, entry_crc32c));
}

std::string index_path(const std::string& dir) {
    return dir + "/" + archive_index_filename();
}

std::string wal_dir(const std::string& dir) {
    return dir + "/" + archive_wal_dirname();
}

std::string seg_filename(uint64_t seg_no) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%016llu.wal",
                  static_cast<unsigned long long>(seg_no));
    return buf;
}

bool exists(const std::string& path) {
    std::error_code ec;
    return fs::exists(path, ec) && !ec;
}

uint64_t file_size_of(const std::string& path) {
    const int fd = io::open_rd(path.c_str());
    if (fd < 0) return 0;
    const uint64_t n = io::file_size(fd);
    io::close(fd);
    return n;
}

// 读前 limit 字节的 CRC32C（流式，不物化整个文件）。
Status crc_prefix(const std::string& path, uint64_t limit, uint32_t* out) {
    const int fd = io::open_rd(path.c_str());
    if (fd < 0) return Status::Err("open failed: " + path);
    const uint64_t fsize = io::file_size(fd);
    if (fsize < limit) {
        io::close(fd);
        return Status::Err("file shorter than expected (" + std::to_string(fsize) +
                           " < " + std::to_string(limit) + "): " + path);
    }
    std::vector<std::byte> buf(kReadChunk);
    uint32_t crc = 0xFFFFFFFFu;
    uint64_t off = 0;
    while (off < limit) {
        const size_t want =
            static_cast<size_t>(std::min<uint64_t>(kReadChunk, limit - off));
        if (!pread_exact(fd, off, buf.data(), want)) {
            io::close(fd);
            return Status::Err("short read at " + std::to_string(off) + ": " + path);
        }
        crc = crc32c_extend(crc, buf.data(), want);
        off += want;
    }
    io::close(fd);
    *out = crc ^ 0xFFFFFFFFu;
    return Status::Ok();
}

// 创建索引文件：写临时文件 → fsync → rename → fsync(dir)。
// 直接写 index.bin 的话，崩在「建文件」与「写满头部」之间会留下一个短于
// 头部的文件，读取端只能靠「猜」来区分「新建」与「损坏」。
Status create_index(const std::string& dir) {
    ArchiveHeader h{};
    h.magic = kArchiveMagic;
    h.version = kArchiveVersion;
    h.flags = 0;
    h.entry_count = 0;
    h.reserved = 0;
    h.reserved2 = 0;
    h.crc32c = header_crc(h);

    const std::string final_path = index_path(dir);
    const std::string tmp = final_path + ".tmp";
    std::error_code ec;
    fs::remove(tmp, ec);
    const int fd = io::open_rw(tmp.c_str());
    if (fd < 0) return Status::Err("cannot create " + tmp);
    const bool wrote = pwrite_exact(fd, 0, &h, sizeof(h));
    const int frc = io::fsync(fd);
    io::close(fd);
    if (!wrote) {
        fs::remove(tmp, ec);
        return Status::Err("cannot write index header: " + tmp);
    }
    if (frc != 0) {
        fs::remove(tmp, ec);
        return Status::Err("fsync failed: " + tmp);
    }
    fs::rename(tmp, final_path, ec);
    if (ec) return Status::Err("rename failed: " + tmp + ": " + ec.message());
    return sync_dir(dir);
}

// 追加一条索引。单次 pwrite + fsync 即可：条目自带 CRC，尾部残缺由读取端
// 识别（`tail_repaired`），不需要「改头部 entry_count」这种非原子操作。
Status append_entry(const std::string& dir, const ArchiveEntry& in) {
    ArchiveEntry e = in;
    e.reserved = 0;
    e.entry_crc32c = entry_crc(e);

    const std::string path = index_path(dir);
    const int fd = io::open_rd(path.c_str());
    if (fd < 0) return Status::Err("open failed: " + path);
    const uint64_t size = io::file_size(fd);
    io::close(fd);

    const int wfd = io::open_rw(path.c_str());
    if (wfd < 0) return Status::Err("open failed for append: " + path);
    const bool ok = pwrite_exact(wfd, size, &e, sizeof(e));
    const int frc = io::fsync(wfd);
    io::close(wfd);
    if (!ok) return Status::Err("cannot append index entry: " + path);
    if (frc != 0) return Status::Err("fsync failed: " + path);
    return Status::Ok();
}

// 把索引截到「最后一条完整条目」的边界（头部 + n×条目）。
//
// 必须在追加之前做：半条残缺条目之后直接 append，新条目会与那半个条目
// 拼成一条「长度刚好、CRC 不对」的记录，而它已不是最后一条 —— 读取端会
// 把它当成中途损坏，整个归档集从此打不开。截断只删尾部，是幂等且可重入的。
Status truncate_index_to_entries(const std::string& dir, size_t entries) {
    const std::string path = index_path(dir);
    const int fd = io::open_rw(path.c_str());
    if (fd < 0) return Status::Err("open failed: " + path);
    const uint64_t want =
        sizeof(ArchiveHeader) + static_cast<uint64_t>(entries) * sizeof(ArchiveEntry);
    const int rc = io::truncate(fd, want);
    const int frc = io::fsync(fd);
    io::close(fd);
    if (rc != 0) return Status::Err("truncate failed: " + path);
    if (frc != 0) return Status::Err("fsync failed: " + path);
    return Status::Ok();
}

// 从文件名解析段号（16 位十进制 + ".wal"）。不是这个形状返回 false。
bool parse_seg_filename(const std::string& name, uint64_t* out) {
    if (name.size() != 20 || name.compare(16, 4, ".wal") != 0) return false;
    for (size_t i = 0; i < 16; ++i) {
        if (name[i] < '0' || name[i] > '9') return false;
    }
    *out = std::strtoull(name.substr(0, 16).c_str(), nullptr, 10);
    return true;
}

}  // namespace

const char* archive_index_filename() { return "index.bin"; }
const char* archive_wal_dirname() { return "wal"; }

Result<ArchiveIndex> archive_read_index(const std::string& archive_dir) {
    ArchiveIndex idx;
    const std::string path = index_path(archive_dir);

    std::error_code ec;
    if (!fs::exists(path, ec)) {
        // 目录还没有索引 = 新归档目录。注意这与「索引被删」不可区分，
        // 后者由 archive_run 的水位检查暴露（见 archive.h 性质 1）。
        idx.header_created = false;
        return Result<ArchiveIndex>::Ok(std::move(idx));
    }

    const int fd = io::open_rd(path.c_str());
    if (fd < 0) return Result<ArchiveIndex>::Err("open failed: " + path);
    const uint64_t size = io::file_size(fd);
    if (size < sizeof(ArchiveHeader)) {
        io::close(fd);
        return Result<ArchiveIndex>::Err(
            "archive index is shorter than its header (" + std::to_string(size) +
            " bytes): " + path);
    }
    ArchiveHeader h{};
    if (!pread_exact(fd, 0, &h, sizeof(h))) {
        io::close(fd);
        return Result<ArchiveIndex>::Err("cannot read index header: " + path);
    }
    if (h.magic != kArchiveMagic) {
        io::close(fd);
        return Result<ArchiveIndex>::Err("archive index magic mismatch: " + path);
    }
    if (h.version > kArchiveVersion) {
        io::close(fd);
        return Result<ArchiveIndex>::Err(
            "unsupported archive index version " + std::to_string(h.version) +
            ": " + path);
    }
    if (header_crc(h) != h.crc32c) {
        io::close(fd);
        return Result<ArchiveIndex>::Err("archive index header CRC mismatch: " +
                                         path);
    }

    const uint64_t body = size - sizeof(ArchiveHeader);
    const size_t full = static_cast<size_t>(body / sizeof(ArchiveEntry));
    if (body % sizeof(ArchiveEntry) != 0) idx.tail_repaired = true;

    std::vector<ArchiveEntry> buf(full);
    if (full > 0 &&
        !pread_exact(fd, sizeof(ArchiveHeader), buf.data(),
                     full * sizeof(ArchiveEntry))) {
        io::close(fd);
        return Result<ArchiveIndex>::Err("cannot read index entries: " + path);
    }
    io::close(fd);

    idx.entries.reserve(full);
    for (size_t i = 0; i < full; ++i) {
        const ArchiveEntry& e = buf[i];
        if (entry_crc(e) != e.entry_crc32c) {
            // 最后一条校验失败 = 追加写到一半崩溃（撕裂写），忽略即可；
            // 中间的失败是真实损坏，必须报错。
            if (i + 1 == full) {
                idx.tail_repaired = true;
                break;
            }
            return Result<ArchiveIndex>::Err(
                "archive index entry " + std::to_string(i) +
                " CRC mismatch (seg " + std::to_string(e.seg_no) + "): " + path);
        }
        idx.entries.push_back(e);
    }
    idx.header_created = true;
    return Result<ArchiveIndex>::Ok(std::move(idx));
}

Result<ArchiveVerifyReport> archive_verify(const std::string& archive_dir) {
    const Result<ArchiveIndex> loaded = archive_read_index(archive_dir);
    if (!loaded.ok()) return Result<ArchiveVerifyReport>::Err(loaded.error());
    const ArchiveIndex& idx = loaded.value();

    ArchiveVerifyReport rep;
    if (!idx.header_created) {
        return Result<ArchiveVerifyReport>::Err(
            "no archive index in " + archive_dir +
            " — 这个目录不是归档集（或索引已丢失）");
    }
    if (idx.tail_repaired) {
        rep.warnings.push_back(
            "索引尾部有残缺条目（追加写中途崩溃），已忽略；"
            "对应的段会在下次 archive_run 时按孤儿文件 adopt");
    }

    const std::string wdir = wal_dir(archive_dir);
    std::set<uint64_t> indexed;
    Lsn prev_last = kNullLsn;
    uint64_t prev_seg = 0;

    for (size_t i = 0; i < idx.entries.size(); ++i) {
        const ArchiveEntry& e = idx.entries[i];
        const std::string where = "segment " + std::to_string(e.seg_no);
        if (e.codec != kArchiveCodecStore) {
            return Result<ArchiveVerifyReport>::Err(
                "unknown archive codec " + std::to_string(e.codec) + " for " +
                where + " — 该归档由更新版本写入，本工具不能解释其内容");
        }
        if (i > 0) {
            if (e.seg_no != prev_seg + 1) {
                return Result<ArchiveVerifyReport>::Err(
                    "archive segment sequence gap: " + std::to_string(prev_seg) +
                    " then " + std::to_string(e.seg_no) +
                    " — 归档缺段（缺的是原始日志，不可重建）");
            }
            if (e.last_lsn <= prev_last) {
                return Result<ArchiveVerifyReport>::Err(
                    "archive LSN not increasing at " + where + " (" +
                    std::to_string(e.last_lsn) + " <= " +
                    std::to_string(prev_last) + ")");
            }
        }

        const std::string path = wdir + "/" + seg_filename(e.seg_no);
        std::error_code ec;
        if (!fs::exists(path, ec)) {
            return Result<ArchiveVerifyReport>::Err(
                "archive segment missing: " + path +
                " (索引条目存在但文件不存在 —— 归档永久缺段)");
        }
        const uint64_t size = file_size_of(path);
        if (size != e.bytes) {
            return Result<ArchiveVerifyReport>::Err(
                "archive segment size mismatch for " + where + ": file has " +
                std::to_string(size) + " bytes, index says " +
                std::to_string(e.bytes));
        }
        uint32_t crc = 0;
        const Status c = crc_prefix(path, e.bytes, &crc);
        if (!c.ok()) return Result<ArchiveVerifyReport>::Err(c.error());
        if (crc != e.crc32c) {
            return Result<ArchiveVerifyReport>::Err(
                "archive segment CRC mismatch for " + where + ": " + path);
        }

        const SegmentScan scan = scan_segment_ro(path, e.seg_no);
        if (!scan.error.empty()) {
            return Result<ArchiveVerifyReport>::Err("corrupt archive segment (" +
                                                    where + "): " + scan.error);
        }
        if (scan.truncated_header) {
            return Result<ArchiveVerifyReport>::Err(
                "archive segment " + std::to_string(e.seg_no) +
                " is shorter than a segment header: " + path);
        }
        if (scan.valid_bytes != e.raw_bytes) {
            return Result<ArchiveVerifyReport>::Err(
                "archive segment " + where + " valid_bytes mismatch: scanned " +
                std::to_string(scan.valid_bytes) + ", index says " +
                std::to_string(e.raw_bytes));
        }
        if (scan.first_lsn != e.first_lsn || scan.last_lsn != e.last_lsn) {
            return Result<ArchiveVerifyReport>::Err(
                "archive segment " + where + " LSN range mismatch: scanned [" +
                std::to_string(scan.first_lsn) + ", " +
                std::to_string(scan.last_lsn) + "], index says [" +
                std::to_string(e.first_lsn) + ", " +
                std::to_string(e.last_lsn) + "]");
        }

        rep.segments++;
        rep.records += scan.records;
        rep.bytes += e.bytes;
        if (rep.first_lsn == kNullLsn) rep.first_lsn = scan.first_lsn;
        rep.last_lsn = scan.last_lsn;
        prev_last = e.last_lsn;
        prev_seg = e.seg_no;
        indexed.insert(e.seg_no);
    }

    // 孤儿文件：有文件、无索引条目。这是「rename 之后、追加索引之前崩溃」的
    // 预期残留，良性；下次 archive_run 会 adopt。但它必须被说出来。
    std::error_code ec;
    if (fs::exists(wdir, ec)) {
        for (const auto& de : fs::directory_iterator(wdir, ec)) {
            if (!de.is_regular_file()) continue;
            const std::string name = de.path().filename().string();
            uint64_t seg_no = 0;
            if (parse_seg_filename(name, &seg_no) && indexed.count(seg_no) != 0) {
                continue;
            }
            rep.orphan_files++;
            rep.warnings.push_back("orphan file in archive (not indexed): " +
                                   de.path().string());
        }
    }

    return Result<ArchiveVerifyReport>::Ok(std::move(rep));
}

Result<ArchiveReport> archive_run(WalEngine& wal, RetentionRegistry& registry,
                                 const ArchiveOptions& opts) {
    if (opts.archive_dir.empty()) {
        return Result<ArchiveReport>::Err("archive_dir must not be empty");
    }
    std::error_code ec;
    fs::create_directories(wal_dir(opts.archive_dir), ec);
    if (ec) {
        return Result<ArchiveReport>::Err("cannot create archive dir " +
                                          wal_dir(opts.archive_dir) + ": " +
                                          ec.message());
    }

    // 归档目录的独占锁：两个归档进程同时追加索引会写出交错条目。
    // 注意这把锁只保护归档集，**不**触及引擎目录（引擎自己持有那把锁，
    // 归档必须能在写者活着时运行，这是它存在的意义）。
    const std::string canonical =
        fs::weakly_canonical(opts.archive_dir, ec).string();
    if (ec) {
        return Result<ArchiveReport>::Err("cannot resolve archive dir " +
                                          opts.archive_dir + ": " + ec.message());
    }
    std::string reason;
    std::unique_ptr<DirLock> lock = DirLock::acquire(canonical, &reason);
    if (!lock) {
        return Result<ArchiveReport>::Err("archive dir is in use: " + reason);
    }

    const Result<ArchiveIndex> loaded = archive_read_index(opts.archive_dir);
    if (!loaded.ok()) return Result<ArchiveReport>::Err(loaded.error());
    if (!loaded.value().header_created) {
        const Status s = create_index(opts.archive_dir);
        if (!s.ok()) return Result<ArchiveReport>::Err(s.error());
    } else if (loaded.value().tail_repaired) {
        // 尾部残缺条目必须先截掉，否则新追加的条目会与它拼成一条坏记录。
        const Status t =
            truncate_index_to_entries(opts.archive_dir, loaded.value().entries.size());
        if (!t.ok()) return Result<ArchiveReport>::Err(t.error());
    }

    std::map<uint64_t, ArchiveEntry> known;
    for (const ArchiveEntry& e : loaded.value().entries) known[e.seg_no] = e;

    const std::vector<SegmentInfo> segs = wal.segment_list();
    ArchiveReport rep;
    if (loaded.value().tail_repaired) {
        rep.warnings.push_back(
            "archive index tail was incomplete (torn append); ignored");
    }
    if (segs.empty()) {
        rep.warnings.push_back("WAL has no segments; nothing to archive");
        return Result<ArchiveReport>::Ok(std::move(rep));
    }

    // 未注册就注册：注册后 advanced == false，回收立刻变成 blocked（未知 ≠
    // 无需求），这正是想要的默认；本次运行结束时会 advance 出一个真实水位。
    if (!registry.has(WalConsumer::kBackup)) {
        const Status s = registry.register_consumer(WalConsumer::kBackup, "archive");
        if (!s.ok()) return Result<ArchiveReport>::Err(s.error());
    }

    const std::string wdir = wal_dir(opts.archive_dir);
    size_t did = 0;

    // 最后一段是当前写段：它随时可能被追加，读它没有意义。
    for (size_t i = 0; i + 1 < segs.size(); ++i) {
        if (opts.max_segments != 0 && did >= opts.max_segments) break;
        const SegmentInfo& si = segs[i];

        const auto it = known.find(si.seg_no);
        if (it != known.end()) {
            // 已归档：只查存在性与大小。内容 CRC 交给 archive_verify ——
            // 每次归档都全量重读所有历史段会让 O(归档总量) 变成每次的代价。
            const std::string dst = wdir + "/" + seg_filename(si.seg_no);
            if (!exists(dst)) {
                return Result<ArchiveReport>::Err(
                    "index lists segment " + std::to_string(si.seg_no) +
                    " but the file is missing: " + dst +
                    " — 归档已缺段，拒绝继续（续写只会掩盖缺口）");
            }
            const uint64_t size = file_size_of(dst);
            if (size != it->second.bytes) {
                return Result<ArchiveReport>::Err(
                    "archived segment " + std::to_string(si.seg_no) +
                    " size mismatch: file has " + std::to_string(size) +
                    ", index says " + std::to_string(it->second.bytes));
            }
            continue;
        }

        const std::string src = wal.dir() + "/" + seg_filename(si.seg_no);
        const SegmentScan scan = scan_segment_ro(src, si.seg_no);
        if (!scan.error.empty()) {
            return Result<ArchiveReport>::Err("cannot archive segment " +
                                              std::to_string(si.seg_no) + ": " +
                                              scan.error);
        }
        if (scan.truncated_header || scan.valid_bytes <= kSegmentHeaderSize) {
            // 只有段头、没有任何记录：段滚动「建文件 / 写段头」之间崩溃的残留。
            // 归档它没有价值，也没有风险；说出来即可。
            rep.warnings.push_back("skipping empty segment " +
                                   std::to_string(si.seg_no));
            continue;
        }

        ArchiveEntry e;
        e.seg_no = si.seg_no;
        e.first_lsn = scan.first_lsn;
        e.last_lsn = scan.last_lsn;
        e.raw_bytes = scan.valid_bytes;
        e.codec = kArchiveCodecStore;

        const std::string dst = wdir + "/" + seg_filename(si.seg_no);
        if (exists(dst)) {
            // 崩溃残留：文件已 rename、索引没追加上。**不重写**——重写会
            // 把它当成正常路径，从而再也发现不了「索引落后于文件」这个信号。
            // 只有内容与源段一致才补条目，否则拒绝（可能是别的 WAL 的段）。
            if (file_size_of(dst) != scan.valid_bytes) {
                return Result<ArchiveReport>::Err(
                    "orphan archive file has unexpected size: " + dst +
                    " (segment " + std::to_string(si.seg_no) + ")");
            }
            uint32_t dst_crc = 0;
            uint32_t src_crc = 0;
            Status s = crc_prefix(dst, scan.valid_bytes, &dst_crc);
            if (!s.ok()) return Result<ArchiveReport>::Err(s.error());
            s = crc_prefix(src, scan.valid_bytes, &src_crc);
            if (!s.ok()) return Result<ArchiveReport>::Err(s.error());
            if (dst_crc != src_crc) {
                return Result<ArchiveReport>::Err(
                    "orphan archive file differs from source segment " +
                    std::to_string(si.seg_no) + ": " + dst +
                    " — 拒绝覆盖（可能是别的 WAL 的归档）");
            }
            e.bytes = scan.valid_bytes;
            e.crc32c = dst_crc;
            const Status a = append_entry(opts.archive_dir, e);
            if (!a.ok()) return Result<ArchiveReport>::Err(a.error());
            known[si.seg_no] = e;
            rep.segments_adopted++;
            // 不计入 bytes：adopt 没有写任何数据，报成「落盘字节」会误导容量规划。
            ++did;
        } else {
            const std::string tmp = dst + ".tmp";
            uint32_t crc = 0;
            uint64_t bytes = 0;
            Status s = copy_prefix(src, tmp, scan.valid_bytes, &crc, &bytes);
            if (!s.ok()) return Result<ArchiveReport>::Err(s.error());

            if (opts.verify_after_copy) {
                // 重读目标文件：拷贝路径上的静默损坏（坏盘、写缓存丢失）
                // 只有重读才能发现。代价 2× 读，换来「索引里的 CRC 就是
                // 磁盘上真实内容的 CRC」。
                uint32_t back = 0;
                s = crc_prefix(tmp, bytes, &back);
                if (!s.ok()) return Result<ArchiveReport>::Err(s.error());
                if (back != crc) {
                    return Result<ArchiveReport>::Err(
                        "copied segment " + std::to_string(si.seg_no) +
                        " failed read-back CRC — 目标介质可能有问题: " + tmp);
                }
            }

            fs::rename(tmp, dst, ec);
            if (ec) {
                return Result<ArchiveReport>::Err(
                    "rename failed: " + tmp + " -> " + dst + ": " + ec.message());
            }
            // 目录项必须落盘，否则崩溃后「文件存在」这件事本身不成立，
            // 而索引条目会在下一步写下去 —— 正好制造「索引有、文件没有」。
            const Status sd = sync_dir(wdir);
            if (!sd.ok()) return Result<ArchiveReport>::Err(sd.error());

            FAULT_POINT("archive_after_rename");

            e.bytes = bytes;
            e.crc32c = crc;
            const Status a = append_entry(opts.archive_dir, e);
            if (!a.ok()) return Result<ArchiveReport>::Err(a.error());
            known[si.seg_no] = e;
            rep.segments_archived++;
            rep.bytes += e.bytes;
            ++did;
        }

        if (rep.first_archived_lsn == kNullLsn) rep.first_archived_lsn = e.first_lsn;
        rep.last_archived_lsn = e.last_lsn;

        // 逐段推进水位：崩在循环中间时，已经归档的段不会被重复处理，
        // 也不会因为「没走到结尾」而让回收误以为它们还需要保留。
        {
            const Lsn next_first = segs[i + 1].first_lsn;
            if (next_first != kNullLsn) {
                const Status adv = registry.advance(WalConsumer::kBackup, next_first);
                if (!adv.ok()) {
                    return Result<ArchiveReport>::Err("archive watermark: " +
                                                      adv.error());
                }
                rep.watermark = next_first;
            }
        }
    }

    // 收尾：水位 = 第一个未归档段的第一条 LSN。即使本次没归档任何段也要推
    // 一次 —— 否则「归档进程活着但没动静」会让回收永久 blocked。
    Lsn w = kNullLsn;
    size_t pending = 0;
    for (const SegmentInfo& si : segs) {
        if (known.find(si.seg_no) == known.end()) {
            ++pending;
            if (w == kNullLsn) w = si.first_lsn;
        }
    }
    rep.segments_pending = pending;

    if (w != kNullLsn) {
        const Status adv = registry.advance(WalConsumer::kBackup, w);
        if (!adv.ok()) {
            return Result<ArchiveReport>::Err("archive watermark: " + adv.error());
        }
        rep.watermark = w;
    } else {
        // 所有段都在索引里（例如引擎只剩当前段且已归档 —— 现实中不会发生，
        // 因为当前段永不归档）。保守地不推进。
        rep.watermark = registry.get(WalConsumer::kBackup).required;
    }

    if (pending == 0) {
        rep.warnings.push_back(
            "all segments are archived; the current segment is not archived "
            "by design (it is still being appended)");
    }
    return Result<ArchiveReport>::Ok(std::move(rep));
}

}  // namespace wal
