// backup.cpp —— 备份集的创建 / 校验 / 恢复（M1：离线）
//
// 段字节流的只读判据在 `segment_reader.h`（与归档共用一份实现）。与之对应
// 的引擎侧 `scan_segment`（segment_manager.cpp，static）仍是独立实现：
// open() 会在扫描后截断 torn 尾，语义不同。改任一侧时必须对照另一侧。
#include "wal/backup.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include "wal/buffer_pool.h"
#include "wal/checkpoint.h"
#include "wal/crc32c.h"
#include "wal/dir_lock.h"
#include "wal/format.h"
#include "wal/segment_manager.h"
#include "wal/segment_reader.h"
#include "wal/txn_registry.h"
#include "wal/wal_engine.h"
#include "wal/wal_io.h"

namespace wal {
namespace {

namespace fs = std::filesystem;

constexpr size_t kCopyChunk = 1u << 20;  // 1 MiB

// meta 落盘布局：
//   MetaHeader（48B，CRC 覆盖前 40B）
//   BackupSegEntry × seg_count（40B，CRC 覆盖前 32B）
#pragma pack(push, 1)
struct MetaHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;          // bit0 = allow_no_checkpoint, bit1 = allow_without_pages
    uint64_t end_lsn;
    uint64_t checkpoint_lsn;
    uint64_t page_bytes;
    uint32_t page_crc32c;
    uint32_t seg_count;
    uint32_t crc32c;         // 覆盖本结构前 40 字节
    uint32_t reserved;
};
#pragma pack(pop)
static_assert(sizeof(MetaHeader) == 48, "backup meta header must be 48 bytes");
static_assert(offsetof(MetaHeader, crc32c) == 40, "meta crc offset");
static_assert(sizeof(BackupSegEntry) == 40, "backup seg entry must be 40 bytes");
static_assert(offsetof(BackupSegEntry, entry_crc32c) == 36, "seg entry crc offset");

constexpr uint16_t kFlagNoCheckpoint = 1u << 0;
constexpr uint16_t kFlagNoPages = 1u << 1;
// 由在线备份产出：页文件是在持写闸门时拷的，内容等于 end_lsn 那一刻。
// 老版本读到这里只当未知位置位、不影响其它语义，所以不必升 version。
constexpr uint16_t kFlagOnline = 1u << 2;
// 增量集：头部之后紧跟一个扩展块（见 MetaExtIncremental）。**不扩 MetaHeader**
// 是为了不改 version —— 改了会让所有既有备份集（包括全量）一起失配。老读者
// 不认识这一位，会按「48 + n×40」算长度并与实际不符，直接报 size mismatch
// 拒绝：这是响亮失败，不是静默误读。
constexpr uint16_t kFlagIncremental = 1u << 3;

// 基线身份三元组。`base_end_lsn` + `base_last_seg_no` 定位「从哪续」，
// `base_page_crc32c` 确定「接在哪个页状态上」——两份 end_lsn 相同的基线可能
// 有不同的页，只有内容 CRC 能把它们区分开。
#pragma pack(push, 1)
struct MetaExtIncremental {
    uint64_t base_end_lsn;
    uint64_t base_last_seg_no;
    uint64_t base_page_bytes;
    uint32_t base_page_crc32c;
    uint32_t crc32c;  // 覆盖本结构前 28 字节
};
#pragma pack(pop)
static_assert(sizeof(MetaExtIncremental) == 32, "inc ext must be 32 bytes");
static_assert(offsetof(MetaExtIncremental, crc32c) == 28, "inc ext crc offset");

bool all_zero(const std::byte* p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (p[i] != std::byte{0}) return false;
    }
    return true;
}

bool file_exists(const std::string& path) {
    std::error_code ec;
    return fs::exists(path, ec) && !ec;
}

uint64_t file_size_path(const std::string& path) {
    const int fd = io::open_rd(path.c_str());
    if (fd < 0) return 0;
    const uint64_t n = io::file_size(fd);
    io::close(fd);
    return n;
}

// 目录是否存在 / 是否为空。*exists 返回存在性；返回 false 表示「不可用」。
bool dir_is_empty(const std::string& path, bool* exists, std::string* err) {
    std::error_code ec;
    *exists = fs::exists(path, ec);
    if (ec) {
        *err = "cannot stat " + path + ": " + ec.message();
        return false;
    }
    if (!*exists) return true;
    if (!fs::is_directory(path, ec) || ec) {
        *err = path + " exists but is not a directory";
        return false;
    }
    fs::directory_iterator it(path, ec);
    if (ec) {
        *err = "cannot enumerate " + path + ": " + ec.message();
        return false;
    }
    if (it != fs::directory_iterator()) {
        *err = path + " is not empty";
        return false;
    }
    return true;
}

// child 是否在 parent 之内（按 canonical 路径比较）。用于判断页文件是否
// 被源目录的 DirLock 覆盖。
bool is_under(const std::string& child, const std::string& parent) {
    std::error_code ec;
    const std::string c = fs::canonical(child, ec).string();
    if (ec) return false;
    const std::string p = fs::canonical(parent, ec).string();
    if (ec) return false;
    if (c.size() < p.size() || c.compare(0, p.size(), p) != 0) return false;
    if (c.size() == p.size()) return true;
    const char sep = c[p.size()];
    return sep == '/' || sep == '\\';
}

std::string seg_path(const std::string& dir, uint64_t seg_no) {
    return dir + "/" + SegmentManager::segment_filename(seg_no);
}

std::string set_wal_dir(const std::string& set_dir) {
    return set_dir + "/" + backup_wal_dirname();
}

// 列出目录中的段号（16 位十进制 + ".wal"），与 segment_manager.cpp:210-235
// 的解析规则一致：不合格的名字直接忽略，不当成段 0。
Result<std::vector<uint64_t>> list_segments(const std::string& dir) {
    std::vector<uint64_t> segs;
    std::error_code ec;
    fs::directory_iterator it(dir, ec);
    if (ec) return Result<std::vector<uint64_t>>::Err("cannot read dir " + dir);
    for (const auto& entry : it) {
        const std::string name = entry.path().filename().string();
        if (name.size() != 20 || name.compare(16, 4, ".wal") != 0) continue;
        uint64_t seg_no = 0;
        bool digits = true;
        for (int i = 0; i < 16; ++i) {
            const char c = name[static_cast<size_t>(i)];
            if (c < '0' || c > '9') {
                digits = false;
                break;
            }
            seg_no = seg_no * 10 + static_cast<uint64_t>(c - '0');
        }
        if (digits) segs.push_back(seg_no);
    }
    std::sort(segs.begin(), segs.end());
    return Result<std::vector<uint64_t>>::Ok(std::move(segs));
}

Status write_meta(const std::string& set_dir, const BackupMeta& meta) {
    MetaHeader h{};
    h.magic = kBackupMagic;
    h.version = kBackupVersion;
    h.flags = static_cast<uint16_t>(
        (meta.allow_no_checkpoint ? kFlagNoCheckpoint : 0u) |
        (meta.allow_without_pages ? kFlagNoPages : 0u) |
        (meta.online ? kFlagOnline : 0u) |
        (meta.incremental ? kFlagIncremental : 0u));
    h.end_lsn = meta.end_lsn;
    h.checkpoint_lsn = meta.checkpoint_lsn;
    h.page_bytes = meta.page_bytes;
    h.page_crc32c = meta.page_crc32c;
    h.seg_count = static_cast<uint32_t>(meta.segments.size());
    h.crc32c = crc32c(&h, offsetof(MetaHeader, crc32c));

    const size_t ext_size = meta.incremental ? sizeof(MetaExtIncremental) : 0;
    std::vector<std::byte> bytes(sizeof(MetaHeader) + ext_size +
                                 meta.segments.size() * sizeof(BackupSegEntry));
    std::memcpy(bytes.data(), &h, sizeof(h));
    size_t off = sizeof(MetaHeader);
    if (meta.incremental) {
        MetaExtIncremental x{};
        x.base_end_lsn = meta.base_end_lsn;
        x.base_last_seg_no = meta.base_last_seg_no;
        x.base_page_bytes = meta.base_page_bytes;
        x.base_page_crc32c = meta.base_page_crc32c;
        x.crc32c = crc32c(&x, offsetof(MetaExtIncremental, crc32c));
        std::memcpy(bytes.data() + off, &x, sizeof(x));
        off += sizeof(x);
    }
    for (const BackupSegEntry& e : meta.segments) {
        BackupSegEntry copy = e;
        copy.entry_crc32c = crc32c(&copy, offsetof(BackupSegEntry, entry_crc32c));
        std::memcpy(bytes.data() + off, &copy, sizeof(copy));
        off += sizeof(copy);
    }

    const std::string final_path = set_dir + "/" + backup_meta_filename();
    const std::string tmp_path = final_path + ".tmp";
    std::error_code ec;
    fs::remove(tmp_path, ec);
    const int fd = io::open_rw(tmp_path.c_str());
    if (fd < 0) return Status::Err("create failed: " + tmp_path);
    const bool wrote = pwrite_exact(fd, 0, bytes.data(), bytes.size());
    const int frc = io::fsync(fd);
    io::close(fd);
    if (!wrote) return Status::Err("write failed: " + tmp_path);
    if (frc != 0) return Status::Err("fsync failed: " + tmp_path);

    std::string err;
    if (io::rename_file(tmp_path.c_str(), final_path.c_str(), &err) != 0) {
        return Status::Err("rename failed: " + tmp_path + " -> " + final_path +
                           ": " + err);
    }
    return sync_dir(set_dir);
}

// 读文件到内存（仅 meta 与页头这种小文件）
Result<std::vector<std::byte>> read_file(const std::string& path,
                                         uint64_t max_bytes) {
    const int fd = io::open_rd(path.c_str());
    if (fd < 0) return Result<std::vector<std::byte>>::Err("open failed: " + path);
    const uint64_t size = io::file_size(fd);
    if (size > max_bytes) {
        io::close(fd);
        return Result<std::vector<std::byte>>::Err("file too large: " + path);
    }
    std::vector<std::byte> out(size);
    const bool ok = size == 0 || pread_exact(fd, 0, out.data(), size);
    io::close(fd);
    if (!ok) return Result<std::vector<std::byte>>::Err("read failed: " + path);
    return Result<std::vector<std::byte>>::Ok(std::move(out));
}

Result<BackupMeta> read_meta(const std::string& set_dir) {
    const std::string path = set_dir + "/" + backup_meta_filename();
    auto raw = read_file(path, 64u << 20);  // 条目上限远小于此（约 160 万段）
    if (!raw.ok()) return Result<BackupMeta>::Err(raw.error());
    if (raw.value().size() < sizeof(MetaHeader)) {
        return Result<BackupMeta>::Err("meta too short: " + path);
    }
    MetaHeader h{};
    std::memcpy(&h, raw.value().data(), sizeof(h));
    if (h.magic != kBackupMagic) {
        return Result<BackupMeta>::Err("meta magic mismatch: " + path);
    }
    if (h.version != kBackupVersion) {
        return Result<BackupMeta>::Err("unsupported meta version " +
                                       std::to_string(h.version) + ": " + path);
    }
    if (h.crc32c != crc32c(&h, offsetof(MetaHeader, crc32c))) {
        return Result<BackupMeta>::Err("meta header CRC mismatch: " + path);
    }
    BackupMeta meta;
    meta.incremental = (h.flags & kFlagIncremental) != 0;
    const uint64_t ext_size = meta.incremental ? sizeof(MetaExtIncremental) : 0;
    const uint64_t expect = sizeof(MetaHeader) + ext_size +
                            static_cast<uint64_t>(h.seg_count) *
                                sizeof(BackupSegEntry);
    if (raw.value().size() != expect) {
        return Result<BackupMeta>::Err(
            "meta size mismatch (seg_count=" + std::to_string(h.seg_count) +
            ", incremental=" + (meta.incremental ? "1" : "0") + "): " + path);
    }

    meta.end_lsn = h.end_lsn;
    meta.checkpoint_lsn = h.checkpoint_lsn;
    meta.allow_no_checkpoint = (h.flags & kFlagNoCheckpoint) != 0;
    meta.allow_without_pages = (h.flags & kFlagNoPages) != 0;
    meta.online = (h.flags & kFlagOnline) != 0;
    meta.page_bytes = h.page_bytes;
    meta.page_crc32c = h.page_crc32c;

    size_t seg_off = sizeof(MetaHeader);
    if (meta.incremental) {
        MetaExtIncremental x{};
        std::memcpy(&x, raw.value().data() + seg_off, sizeof(x));
        if (x.crc32c != crc32c(&x, offsetof(MetaExtIncremental, crc32c))) {
            return Result<BackupMeta>::Err("meta incremental-ext CRC mismatch: " +
                                           path);
        }
        meta.base_end_lsn = x.base_end_lsn;
        meta.base_last_seg_no = x.base_last_seg_no;
        meta.base_page_bytes = x.base_page_bytes;
        meta.base_page_crc32c = x.base_page_crc32c;
        seg_off += sizeof(x);
    }

    meta.segments.reserve(h.seg_count);
    for (uint32_t i = 0; i < h.seg_count; ++i) {
        BackupSegEntry e{};
        std::memcpy(&e,
                    raw.value().data() + seg_off +
                        static_cast<size_t>(i) * sizeof(BackupSegEntry),
                    sizeof(e));
        if (e.entry_crc32c != crc32c(&e, offsetof(BackupSegEntry, entry_crc32c))) {
            return Result<BackupMeta>::Err("meta entry CRC mismatch at index " +
                                           std::to_string(i) + ": " + path);
        }
        meta.segments.push_back(e);
    }
    return Result<BackupMeta>::Ok(std::move(meta));
}

// 校验页文件。判据与 FilePageStore::read 逐条对齐：
//   · 尾块 magic + CRC 全对 ⇒ 有效页
//   · 整槽全零 ⇒ 从未写过的页（稀疏文件的洞）
//   · 其余 ⇒ 损坏；但若 staging 里有该页的完整镜像，引擎会在打开时修好，
//     备份校验也必须放行（否则会拒绝一个引擎明明能用的备份）
Status verify_page_file(const std::string& path, VerifyReport* rep) {
    const int fd = io::open_rd(path.c_str());
    if (fd < 0) return Status::Err("open failed: " + path);
    const uint64_t size = io::file_size(fd);

    if (size < kPageFileHeaderSize) {
        io::close(fd);
        return Status::Err("page file shorter than header: " + path);
    }
    PageFileHeader h{};
    if (!pread_exact(fd, 0, &h, sizeof(h))) {
        io::close(fd);
        return Status::Err("read page header failed: " + path);
    }
    if (h.magic != kPageFileMagic) {
        io::close(fd);
        return Status::Err("page file magic mismatch (v2 file?): " + path);
    }
    if (h.version != kPageFileVersion) {
        io::close(fd);
        return Status::Err("unsupported page file version " +
                           std::to_string(h.version) + ": " + path);
    }
    if (h.page_size != kPageSize || h.slot_size != kPageSlotSize ||
        h.dwb_slots != kDwbSlots || h.dwb_slot_size != kDwbSlotSize ||
        h.dwb_base != kPageDwbBase || h.data_base != kPageDataBase) {
        io::close(fd);
        return Status::Err("page file geometry mismatch: " + path);
    }
    PageFileHeader hc = h;
    hc.crc32c = 0;
    if (crc32c(&hc, sizeof(hc)) != h.crc32c) {
        io::close(fd);
        return Status::Err("page file header CRC mismatch: " + path);
    }

    // 先收集有效的 staging 镜像：page_id → 有完整镜像
    std::map<uint64_t, bool> staging;
    std::vector<std::byte> slot(kDwbSlotSize);
    for (uint32_t i = 0; i < kDwbSlots; ++i) {
        const uint64_t off = kPageDwbBase + static_cast<uint64_t>(i) * kDwbSlotSize;
        if (off + kDwbSlotSize > size) break;
        if (!pread_exact(fd, off, slot.data(), slot.size())) {
            io::close(fd);
            return Status::Err("read staging slot failed: " + path);
        }
        DwbSlotTrailer tr{};
        std::memcpy(&tr, slot.data() + kPageSize, sizeof(tr));
        if (tr.magic != kDwbSlotMagic) continue;  // 已作废
        if (crc32c(slot.data(), kPageSize) != tr.crc32c) {
            io::close(fd);
            return Status::Err("staging slot " + std::to_string(i) +
                               " CRC mismatch: " + path);
        }
        staging[tr.page_id] = true;
        ++rep->staging_slots;
    }

    // 逐页槽
    std::vector<std::byte> pslot(kPageSlotSize);
    uint64_t off = kPageDataBase;
    uint64_t page_id = 1;
    while (off + kPageSlotSize <= size) {
        if (!pread_exact(fd, off, pslot.data(), pslot.size())) {
            io::close(fd);
            return Status::Err("read page slot " + std::to_string(page_id) +
                               " failed: " + path);
        }
        PageTrailer tr{};
        std::memcpy(&tr, pslot.data() + kPageSize, sizeof(tr));
        if (tr.magic == kPageTrailerMagic &&
            crc32c(pslot.data(), kPageSize) == tr.crc32c) {
            ++rep->pages;
        } else if (all_zero(pslot.data(), pslot.size())) {
            // 从未写过的页：稀疏文件的洞
        } else if (staging.count(page_id) != 0) {
            ++rep->pages_repairable;
        } else {
            io::close(fd);
            return Status::Err("page slot " + std::to_string(page_id) +
                               " corrupt at offset " + std::to_string(off) +
                               " (no staging image): " + path);
        }
        off += kPageSlotSize;
        ++page_id;
    }

    if (off != size) {
        // 尾部不足一个槽位：与 FilePageStore::read 的短读语义一致
        //（buffer_pool.cpp：「槽位从未被完整写过」= 零页，不算损坏）。
        // 但它意味着备份来自一个**正在写页时**被杀掉的源，必须让调用方知道。
        rep->warnings.push_back("page file has a trailing partial slot (" +
                                std::to_string(size - off) +
                                " bytes); treated as unwritten, per FilePageStore");
    }

    io::close(fd);
    return Status::Ok();
}

// 读整份文件并算 CRC（页文件 / 段的整段校验共用）
// 比较两个文件的 [0, n) 是否逐字节相同（分块，内存有界）。
//
// 用途只有一个：确认「基线末段」与「源目录同名段」同源。基线保存的是源段在
// 备份时刻裁到 valid_bytes 的副本，源段之后只会在尾部增长，所以前者必须是
// 后者的前缀。这条不成立就说明基线来自**另一个库**。
bool same_prefix(const std::string& a, const std::string& b, uint64_t n) {
    const int fa = io::open_rd(a.c_str());
    if (fa < 0) return false;
    const int fb = io::open_rd(b.c_str());
    if (fb < 0) {
        io::close(fa);
        return false;
    }
    std::vector<std::byte> ba(kCopyChunk);
    std::vector<std::byte> bb(kCopyChunk);
    bool same = true;
    uint64_t off = 0;
    while (off < n && same) {
        const size_t m =
            static_cast<size_t>(std::min<uint64_t>(kCopyChunk, n - off));
        if (!pread_exact(fa, off, ba.data(), m) ||
            !pread_exact(fb, off, bb.data(), m)) {
            same = false;
            break;
        }
        if (std::memcmp(ba.data(), bb.data(), m) != 0) same = false;
        off += m;
    }
    io::close(fa);
    io::close(fb);
    return same;
}

Status file_crc(const std::string& path, uint64_t limit, uint32_t* crc_out,
                uint64_t* bytes_out) {
    const int fd = io::open_rd(path.c_str());
    if (fd < 0) return Status::Err("open failed: " + path);
    const uint64_t size = io::file_size(fd);
    if (size < limit) {
        io::close(fd);
        return Status::Err("file shorter than expected: " + path);
    }
    std::vector<std::byte> buf(kCopyChunk);
    uint32_t running = 0xFFFFFFFFu;
    uint64_t off = 0;
    while (off < limit) {
        const size_t want =
            static_cast<size_t>(std::min<uint64_t>(kCopyChunk, limit - off));
        if (!pread_exact(fd, off, buf.data(), want)) {
            io::close(fd);
            return Status::Err("short read: " + path);
        }
        running = crc32c_extend(running, buf.data(), want);
        off += want;
    }
    io::close(fd);
    if (crc_out) *crc_out = running ^ 0xFFFFFFFFu;
    if (bytes_out) *bytes_out = limit;
    return Status::Ok();
}

}  // namespace

const char* backup_meta_filename() { return "BACKUP.meta"; }
const char* backup_wal_dirname() { return "wal"; }
const char* backup_page_filename() { return "pages.dat"; }

Result<BackupMeta> backup_read_meta(const std::string& set_dir) {
    return read_meta(set_dir);
}

Result<BackupReport> backup_create(const BackupOptions& opts) {
    if (opts.source_dir.empty() || opts.dest_dir.empty()) {
        return Result<BackupReport>::Err("source_dir and dest_dir are required");
    }
    if (!file_exists(opts.source_dir)) {
        return Result<BackupReport>::Err("source dir does not exist: " +
                                         opts.source_dir);
    }

    bool dest_exists = false;
    std::string why;
    if (!dir_is_empty(opts.dest_dir, &dest_exists, &why)) {
        return Result<BackupReport>::Err("dest: " + why);
    }

    // 源目录独占锁：既是「拒绝边写边备」，也防止备份中途有引擎打开源目录。
    // 锁覆盖整个拷贝过程（不只是校验那一下）。
    std::error_code ec;
    std::string canonical;
    try {
        canonical = fs::canonical(opts.source_dir, ec).string();
    } catch (const std::exception&) {
        return Result<BackupReport>::Err("canonical path failed: " + opts.source_dir);
    }
    if (ec) {
        return Result<BackupReport>::Err("canonical path failed: " + opts.source_dir);
    }
    std::string lock_reason;
    std::unique_ptr<DirLock> lock = DirLock::acquire(canonical, &lock_reason);
    if (!lock) {
        return Result<BackupReport>::Err(
            "source WAL is in use (close the engine before backup): " + lock_reason);
    }

    auto segs = list_segments(opts.source_dir);
    if (!segs.ok()) return Result<BackupReport>::Err(segs.error());
    if (segs.value().empty()) {
        return Result<BackupReport>::Err("no *.wal segment in " + opts.source_dir);
    }
    // 段号必须**相对连续**：回收会丢掉头部段，所以不要求从 0 开始
    //（design §8.3.3）。缺一段说明源目录本身不一致，备份它没有意义。
    for (size_t i = 1; i < segs.value().size(); ++i) {
        if (segs.value()[i] != segs.value()[i - 1] + 1) {
            return Result<BackupReport>::Err(
                "segment number gap: " + std::to_string(segs.value()[i - 1]) +
                " -> " + std::to_string(segs.value()[i]));
        }
    }

    BackupMeta meta;
    meta.allow_no_checkpoint = opts.allow_no_checkpoint;
    meta.allow_without_pages = opts.allow_without_pages;
    BackupReport report;

    // 先完整扫描并校验（只读），再拷贝。顺序很重要：拷完才发现源有问题，
    // 会留下半份备份集，而「半份」比「没有」更危险——它看起来是完整的。
    std::vector<SegmentScan> scans;
    scans.reserve(segs.value().size());
    for (uint64_t seg : segs.value()) {
        SegmentScan s = scan_segment_ro(seg_path(opts.source_dir, seg), seg);
        if (!s.error.empty()) return Result<BackupReport>::Err(s.error);
        if (s.truncated_header) {
            // 只有**最新**段可能是「创建了文件但没写段头」的残留
            //（segment_manager.cpp:296-303）；更早的段出现这种形状说明
            // 目录本身不可信。最新段跳过不拷：它不含任何记录。
            if (seg != segs.value().back()) {
                return Result<BackupReport>::Err(
                    "segment was never fully created but is not the newest: " +
                    std::to_string(seg));
            }
            continue;
        }
        scans.push_back(s);
    }
    if (scans.empty()) {
        return Result<BackupReport>::Err("all segments are empty; nothing to back up");
    }

    for (const SegmentScan& s : scans) {
        meta.end_lsn = std::max(meta.end_lsn, s.last_lsn);
        meta.checkpoint_lsn = std::max(meta.checkpoint_lsn, s.checkpoint_lsn);
        report.records += s.records;
    }
    if (meta.checkpoint_lsn == kNullLsn && !opts.allow_no_checkpoint) {
        return Result<BackupReport>::Err(
            "no decodable CHECKPOINT_END in WAL: recover() would refuse this set. "
            "Take a checkpoint before backup, or pass allow_no_checkpoint");
    }
    if (opts.page_file.empty() && !opts.allow_without_pages) {
        return Result<BackupReport>::Err(
            "page_file is required for a restorable backup (otherwise every page "
            "reads back as zero); pass allow_without_pages to skip it");
    }
    if (!opts.page_file.empty() && !file_exists(opts.page_file)) {
        return Result<BackupReport>::Err("page file does not exist: " + opts.page_file);
    }
    // DirLock 只锁 WAL 目录。页文件若在目录之外（常见布局：
    // `<root>/wal` + `<root>/pages.dat`），「源已停止写」只能由调用方保证。
    // 这个空档必须显式说出来 —— 静默当成「已受锁保护」正是本项目最反对的形状。
    if (!opts.page_file.empty() && !is_under(opts.page_file, opts.source_dir)) {
        report.warnings.push_back(
            "page file is outside the locked WAL dir; DirLock does not cover it, "
            "so the caller must ensure the engine is stopped");
    }

    const std::string wal_dir = set_wal_dir(opts.dest_dir);
    fs::create_directories(wal_dir, ec);
    if (ec) {
        return Result<BackupReport>::Err("create dir failed: " + wal_dir + ": " +
                                         ec.message());
    }
    Status st = sync_dir(opts.dest_dir);
    if (!st.ok()) return Result<BackupReport>::Err(st.error());

    // 拷贝段：长度 = valid_bytes，不是文件大小（见文件头约束 3）
    for (const SegmentScan& s : scans) {
        BackupSegEntry e{};
        e.seg_no = s.seg_no;
        e.first_lsn = s.first_lsn;
        e.last_lsn = s.last_lsn;
        const std::string dst = seg_path(wal_dir, s.seg_no);
        st = copy_prefix(seg_path(opts.source_dir, s.seg_no), dst, s.valid_bytes,
                         &e.crc32c, &e.bytes);
        if (!st.ok()) return Result<BackupReport>::Err(st.error());
        meta.segments.push_back(e);
        report.segments++;
        report.wal_bytes += e.bytes;
    }
    st = sync_dir(wal_dir);
    if (!st.ok()) return Result<BackupReport>::Err(st.error());

    // 拷贝页文件（整份，含 staging 区：恢复时的 sweep 要靠它修复撕裂页）
    if (!opts.page_file.empty()) {
        const uint64_t page_bytes = file_size_path(opts.page_file);
        const std::string dst = opts.dest_dir + "/" + backup_page_filename();
        uint64_t copied = 0;
        st = copy_prefix(opts.page_file, dst, page_bytes, &meta.page_crc32c, &copied);
        if (!st.ok()) return Result<BackupReport>::Err(st.error());
        meta.page_bytes = copied;
        report.page_bytes = copied;
        st = sync_dir(opts.dest_dir);
        if (!st.ok()) return Result<BackupReport>::Err(st.error());
    }

    // meta 最后写：它的存在即「段与页都已拷贝且 fsync」的证据
    report.end_lsn = meta.end_lsn;
    report.checkpoint_lsn = meta.checkpoint_lsn;
    st = write_meta(opts.dest_dir, meta);
    if (!st.ok()) return Result<BackupReport>::Err(st.error());

    return Result<BackupReport>::Ok(report);
}

Result<VerifyReport> backup_verify(const std::string& set_dir) {
    auto meta_ret = read_meta(set_dir);
    if (!meta_ret.ok()) return Result<VerifyReport>::Err(meta_ret.error());
    const BackupMeta& meta = meta_ret.value();

    VerifyReport rep;
    rep.end_lsn = meta.end_lsn;
    rep.checkpoint_lsn = meta.checkpoint_lsn;

    if (meta.segments.empty()) {
        return Result<VerifyReport>::Err("backup set has no segment entries");
    }

    const std::string wal_dir = set_wal_dir(set_dir);
    Lsn max_end = kNullLsn;
    Lsn max_ckpt = kNullLsn;
    for (size_t i = 0; i < meta.segments.size(); ++i) {
        const BackupSegEntry& e = meta.segments[i];
        const std::string path = seg_path(wal_dir, e.seg_no);
        if (!file_exists(path)) {
            return Result<VerifyReport>::Err(
                "segment listed in meta but missing: " + path);
        }
        // 段号连续（相对）——单段缺失会让恢复少一段日志而**看起来正常**，
        // 所以这里必须拒绝，与 manifest 的「清单说有、文件没有」同一口径。
        if (i > 0 && e.seg_no != meta.segments[i - 1].seg_no + 1) {
            return Result<VerifyReport>::Err(
                "segment sequence broken: " +
                std::to_string(meta.segments[i - 1].seg_no) + " -> " +
                std::to_string(e.seg_no));
        }

        SegmentScan s = scan_segment_ro(path, e.seg_no);
        if (!s.error.empty()) return Result<VerifyReport>::Err(s.error);
        if (s.truncated_header) {
            return Result<VerifyReport>::Err("segment in backup set has no header: " +
                                             path);
        }
        if (s.valid_bytes != e.bytes) {
            return Result<VerifyReport>::Err(
                "segment byte count mismatch (meta=" + std::to_string(e.bytes) +
                ", actual=" + std::to_string(s.valid_bytes) + "): " + path);
        }
        if (s.first_lsn != e.first_lsn || s.last_lsn != e.last_lsn) {
            return Result<VerifyReport>::Err(
                "segment LSN range mismatch (meta " +
                std::to_string(e.first_lsn) + "-" + std::to_string(e.last_lsn) +
                ", actual " + std::to_string(s.first_lsn) + "-" +
                std::to_string(s.last_lsn) + "): " + path);
        }

        // 整段字节 CRC：记录级 CRC 通过也不代表字节流一致（例如尾部被裁短
        // 但仍落在记录边界上），所以两层都要。
        uint32_t crc = 0;
        uint64_t bytes = 0;
        Status st = file_crc(path, e.bytes, &crc, &bytes);
        if (!st.ok()) return Result<VerifyReport>::Err(st.error());
        if (bytes != e.bytes || crc != e.crc32c) {
            return Result<VerifyReport>::Err("segment CRC mismatch: " + path);
        }

        max_end = std::max(max_end, s.last_lsn);
        max_ckpt = std::max(max_ckpt, s.checkpoint_lsn);
        rep.segments++;
        rep.records += s.records;
        rep.wal_bytes += e.bytes;
    }

    if (max_end != meta.end_lsn) {
        return Result<VerifyReport>::Err(
            "meta end_lsn (" + std::to_string(meta.end_lsn) +
            ") != max segment last_lsn (" + std::to_string(max_end) + ")");
    }
    if (max_ckpt != meta.checkpoint_lsn) {
        return Result<VerifyReport>::Err(
            "meta checkpoint_lsn (" + std::to_string(meta.checkpoint_lsn) +
            ") != max CHECKPOINT_END (" + std::to_string(max_ckpt) + ")");
    }
    if (meta.incremental) {
        // 自洽性：段范围必须真的从基线末段开始。这条是「接错基线」在集合
        // 内部的最后一道防线——恢复端还会用基线 meta 再验一次三元组。
        if (meta.segments.front().seg_no != meta.base_last_seg_no) {
            return Result<VerifyReport>::Err(
                "incremental set starts at segment " +
                std::to_string(meta.segments.front().seg_no) +
                " but declares base last segment " +
                std::to_string(meta.base_last_seg_no));
        }
        if (meta.end_lsn <= meta.base_end_lsn) {
            return Result<VerifyReport>::Err(
                "incremental set end_lsn (" + std::to_string(meta.end_lsn) +
                ") is not after base end_lsn (" +
                std::to_string(meta.base_end_lsn) + ")");
        }
    }
    // 增量集不要求自带检查点：检查点由基线提供，redo 从基线那个检查点起。
    if (meta.checkpoint_lsn == kNullLsn && !meta.allow_no_checkpoint &&
        !meta.incremental) {
        return Result<VerifyReport>::Err(
            "backup set has no checkpoint but does not declare allow_no_checkpoint");
    }

    if (meta.page_bytes == 0) {
        if (meta.incremental) {
            // 正常：增量的页由基线提供，不设 allow_without_pages —— 那一位的
            // 语义是「刻意放弃页」，而增量是「页在别处」，两者不能混成一个标记。
        } else if (!meta.allow_without_pages) {
            return Result<VerifyReport>::Err(
                "backup set has no page file but does not declare allow_without_pages");
        } else {
            rep.warnings.push_back(
                "backup set has no page file: not independently restorable");
        }
    } else {
        const std::string page_path = set_dir + "/" + backup_page_filename();
        if (!file_exists(page_path)) {
            return Result<VerifyReport>::Err("page file missing: " + page_path);
        }
        const uint64_t size = file_size_path(page_path);
        if (size != meta.page_bytes) {
            return Result<VerifyReport>::Err(
                "page file size mismatch (meta=" + std::to_string(meta.page_bytes) +
                ", actual=" + std::to_string(size) + ")");
        }
        uint32_t crc = 0;
        uint64_t bytes = 0;
        Status st = file_crc(page_path, meta.page_bytes, &crc, &bytes);
        if (!st.ok()) return Result<VerifyReport>::Err(st.error());
        if (crc != meta.page_crc32c) {
            return Result<VerifyReport>::Err("page file CRC mismatch: " + page_path);
        }
        st = verify_page_file(page_path, &rep);
        if (!st.ok()) return Result<VerifyReport>::Err(st.error());
    }

    if (!meta.restorable()) {
        if (meta.incremental) {
            rep.warnings.push_back(
                "incremental set: restorable only together with its base set "
                "(must cover up to end_lsn " + std::to_string(meta.base_end_lsn) +
                ")");
        } else {
            rep.warnings.push_back(
                "backup set is not independently restorable (see allow_* flags)");
        }
    }
    return Result<VerifyReport>::Ok(rep);
}

Result<RestoreReport> backup_restore(const std::string& set_dir,
                                     const std::string& dest_dir, bool overwrite) {
    if (dest_dir.empty()) {
        return Result<RestoreReport>::Err("dest_dir is required");
    }
    auto meta_ret = read_meta(set_dir);
    if (!meta_ret.ok()) return Result<RestoreReport>::Err(meta_ret.error());
    const BackupMeta& meta = meta_ret.value();
    if (!meta.restorable()) {
        return Result<RestoreReport>::Err(
            "refusing to restore a set that is not independently restorable "
            "(needs both a checkpoint and a page file)");
    }

    // 先完整校验：不校验就恢复等于把损坏扩散到一个新目录，而新目录看起来
    // 和好的一样。
    auto ver = backup_verify(set_dir);
    if (!ver.ok()) {
        return Result<RestoreReport>::Err("backup set failed verification: " +
                                          ver.error());
    }

    std::error_code ec;
    const bool exists = fs::exists(dest_dir, ec);
    if (ec) return Result<RestoreReport>::Err("cannot stat " + dest_dir);
    if (exists) {
        bool still_exists = false;
        std::string why;
        if (!dir_is_empty(dest_dir, &still_exists, &why)) {
            if (!overwrite) return Result<RestoreReport>::Err("dest: " + why);
            fs::remove_all(dest_dir, ec);
            if (ec) {
                return Result<RestoreReport>::Err("cannot clear " + dest_dir + ": " +
                                                  ec.message());
            }
        }
    }
    fs::create_directories(dest_dir, ec);
    if (ec) {
        return Result<RestoreReport>::Err("create dir failed: " + dest_dir + ": " +
                                          ec.message());
    }

    RestoreReport rep;
    rep.dir = dest_dir;
    const std::string wal_dir = set_wal_dir(set_dir);
    for (const BackupSegEntry& e : meta.segments) {
        const std::string src = seg_path(wal_dir, e.seg_no);
        const std::string dst = seg_path(dest_dir, e.seg_no);
        uint32_t crc = 0;
        uint64_t bytes = 0;
        Status st = copy_prefix(src, dst, e.bytes, &crc, &bytes);
        if (!st.ok()) return Result<RestoreReport>::Err(st.error());
        if (bytes != e.bytes || crc != e.crc32c) {
            return Result<RestoreReport>::Err("copied segment changed: " + src);
        }
        rep.segments++;
        rep.wal_bytes += bytes;
    }
    // 不写 manifest / .idx / .wal.lock：都是缓存或运行时状态（见文件头）。
    // 恢复后的 open() 会全量扫描并自行重建清单与索引边车。

    if (meta.page_bytes > 0) {
        const std::string src = set_dir + "/" + backup_page_filename();
        const std::string dst = dest_dir + "/" + backup_page_filename();
        uint32_t crc = 0;
        uint64_t bytes = 0;
        Status st = copy_prefix(src, dst, meta.page_bytes, &crc, &bytes);
        if (!st.ok()) return Result<RestoreReport>::Err(st.error());
        if (crc != meta.page_crc32c) {
            return Result<RestoreReport>::Err("copied page file changed: " + src);
        }
        rep.page_bytes = bytes;
    }

    Status st = sync_dir(dest_dir);
    if (!st.ok()) return Result<RestoreReport>::Err(st.error());
    return Result<RestoreReport>::Ok(rep);
}

Result<PitrReport> backup_restore_to_lsn(const std::string& set_dir,
                                         const std::string& dest_dir,
                                         const PitrOptions& opts) {
    if (dest_dir.empty()) {
        return Result<PitrReport>::Err("dest_dir is required");
    }
    if (opts.to_lsn == kNullLsn) {
        return Result<PitrReport>::Err(
            "to_lsn is required (0 is the null LSN, not a time point)");
    }

    auto meta_ret = read_meta(set_dir);
    if (!meta_ret.ok()) return Result<PitrReport>::Err(meta_ret.error());
    const BackupMeta& meta = meta_ret.value();
    if (!meta.restorable()) {
        return Result<PitrReport>::Err(
            "refusing PITR on a set that is not independently restorable "
            "(needs both a checkpoint and a page file)");
    }

    // 页基线：见头文件。`to_lsn <= checkpoint_lsn` 时页可能已含目标之后的
    // 改动，重放只会往前加、不会倒退 —— 结果「比要求更新」且无法发现，
    // 所以这不是「有点冒险」，而是必须拒绝。
    if (opts.to_lsn <= meta.checkpoint_lsn) {
        return Result<PitrReport>::Err(
            "target LSN " + std::to_string(opts.to_lsn) +
                " is not after the set's checkpoint at " +
                std::to_string(meta.checkpoint_lsn) +
                ": create_checkpoint() flushes dirty pages, so the page file is "
                "exactly at that checkpoint and replay cannot undo anything newer. "
                "PITR is only defined for targets after the last checkpoint");
    }
    // 在线备份的页是在持写闸门时拷的：内容不晚于 end_lsn，但**早到哪一刻
    // 无法确定**（页格式不持久化 page_lsn）。不能证明 to_lsn >= 页状态，
    // 就不能声称「恢复到 to_lsn」——所以一律拒绝，而不是碰运气。
    if (meta.online && opts.to_lsn <= meta.end_lsn) {
        return Result<PitrReport>::Err(
            "this set was created by an online backup: its page file was copied "
            "at the WAL end (" + std::to_string(meta.end_lsn) +
                ") and its exact page state is not persisted, so a target at or "
                "before that point cannot be guaranteed. Only a full restore is "
                "possible from an online set");
    }
    // 超过 WAL 末尾会「成功」但静默返回比要求更旧的状态 —— 拒绝。
    if (opts.to_lsn > meta.end_lsn + 1) {
        return Result<PitrReport>::Err(
            "target LSN " + std::to_string(opts.to_lsn) +
                " is beyond the set's WAL end (" + std::to_string(meta.end_lsn) +
                "); the set cannot reach that point");
    }

    // 先物化（内部含完整 verify），再截断。顺序不能反：截断是在还原后的
    // 目录上做的，而 verify 必须看原始备份集。
    auto rest = backup_restore(set_dir, dest_dir, opts.overwrite);
    if (!rest.ok()) {
        return Result<PitrReport>::Err("restore before truncate failed: " +
                                       rest.error());
    }

    PitrReport rep;
    rep.dir = dest_dir;
    rep.requested_lsn = opts.to_lsn;
    rep.checkpoint_lsn = meta.checkpoint_lsn;
    rep.wal_bytes = rest.value().wal_bytes;
    rep.page_bytes = rest.value().page_bytes;

    {
        // 零引擎改动：截断点落在历史段时，SegmentManager::truncate 会把该段
        // 变成当前段并裁尾（segment_manager.cpp:500-540），这条路径已由
        // checkpoint / 回收用例覆盖过，这里不另写一份截断逻辑。
        WalEngine wal(WalOptions{dest_dir, 0});
        const Status opened = wal.open();
        if (!opened.ok()) {
            return Result<PitrReport>::Err("open restored dir failed: " +
                                           opened.error());
        }
        const Status st = wal.truncate(opts.to_lsn);
        if (!st.ok()) {
            return Result<PitrReport>::Err("truncate to " +
                                           std::to_string(opts.to_lsn) +
                                           " failed: " + st.error());
        }
        for (const SegmentInfo& s : wal.segment_list()) {
            if (s.last_lsn != kNullLsn && s.last_lsn > rep.applied_until) {
                rep.applied_until = s.last_lsn;
            }
            ++rep.segments;
        }
    }

    // 截断必须真的发生了：残留记录 >= 目标说明截断逻辑失效，此时返回
    // 「成功」就是把一个更晚的状态伪装成 PITR 结果。
    if (rep.applied_until != kNullLsn && rep.applied_until >= opts.to_lsn) {
        return Result<PitrReport>::Err(
            "internal: WAL still contains a record at " +
            std::to_string(rep.applied_until) + " >= target " +
            std::to_string(opts.to_lsn) + " after truncate");
    }
    rep.segments_dropped = rest.value().segments > rep.segments
                               ? rest.value().segments - rep.segments
                               : 0;
    if (opts.to_lsn == meta.end_lsn + 1) {
        rep.warnings.push_back(
            "target equals the set's WAL end; nothing was truncated "
            "(this is a plain restore, not a point-in-time restore)");
    }
    return Result<PitrReport>::Ok(rep);
}

Result<BackupReport> backup_create_online(WalEngine& wal, BufferPool& pool,
                                          const OnlineBackupOptions& opts) {
    if (!wal.is_open()) {
        return Result<BackupReport>::Err("backup_create_online: engine is not open");
    }
    if (opts.dest_dir.empty()) {
        return Result<BackupReport>::Err("dest_dir is required");
    }
    bool dest_exists = false;
    std::string why;
    if (!dir_is_empty(opts.dest_dir, &dest_exists, &why)) {
        return Result<BackupReport>::Err("dest: " + why);
    }
    if (opts.page_file.empty() && !opts.allow_without_pages) {
        return Result<BackupReport>::Err(
            "page_file is required for a restorable backup (otherwise every page "
            "reads back as zero); pass allow_without_pages to skip it");
    }
    if (!opts.page_file.empty() && !file_exists(opts.page_file)) {
        return Result<BackupReport>::Err("page file does not exist: " +
                                         opts.page_file);
    }

    BackupMeta meta;
    meta.allow_no_checkpoint = opts.allow_no_checkpoint;
    meta.allow_without_pages = opts.allow_without_pages;
    meta.online = true;
    BackupReport report;
    report.warnings.push_back(
        "online backup holds the append gate while copying: writers are blocked "
        "for the duration (page file + closed segments)");

    // 1. 先把脏页刷干净。WAL-before-page 保证刷完之后每一页的内容都对应
    //    已 durable 的记录，即 <= 当前 WAL 末尾。
    {
        const Result<FlushResult> fr = pool.flush_dirty(wal);
        if (!fr.ok()) {
            return Result<BackupReport>::Err("flush_dirty failed: " + fr.error());
        }
    }

    // 段与页的拷贝全部在写闸门内完成：闸门独占期间没有新事务能 append/apply，
    // 页内容因此与下面记下的 end_lsn 对齐。这是「在线」与「拷到撕裂页」
    // 之间唯一可靠的隔断。
    {
        std::unique_lock<std::shared_mutex> gate(
            wal.txn_registry().append_gate());

        const Lsn end = wal.next_lsn();
        if (end != kNullLsn && end > 1) {
            // 组提交可能还没把最后几条记录写进段文件（它们在 stripe 里），
            // 直接 pread 会读到「文件比 next_lsn 短」——扫描会当成 torn 尾，
            // 备份就悄悄少了一截。先把 WAL 推到 end-1。
            const Status st = wal.flush(end - 1);
            if (!st.ok()) {
                return Result<BackupReport>::Err("flush before copy failed: " +
                                                 st.error());
            }
        }

        std::vector<SegmentScan> scans;
        std::vector<uint64_t> seg_nos;
        for (const SegmentInfo& si : wal.segment_list()) {
            if (si.valid_bytes <= kSegmentHeaderSize) continue;  // 刚建的空段
            const SegmentScan sc =
                scan_segment_ro(seg_path(wal.dir(), si.seg_no), si.seg_no);
            if (!sc.error.empty()) return Result<BackupReport>::Err(sc.error);
            if (sc.truncated_header) {
                return Result<BackupReport>::Err(
                    "online backup saw a segment without a header: " +
                    std::to_string(si.seg_no));
            }
            // 引擎与扫描器对「同一段有多长」必须一致。不一致说明拷贝窗口内
            // 文件被动过（或扫描器与引擎判据漂移）—— 此时拷出来的段长度
            // 是多少都不再可信，只能失败。
            if (sc.valid_bytes != si.valid_bytes) {
                return Result<BackupReport>::Err(
                    "segment " + std::to_string(si.seg_no) +
                        " length changed during online backup (engine " +
                        std::to_string(si.valid_bytes) + " vs scan " +
                        std::to_string(sc.valid_bytes) + ")");
            }
            scans.push_back(sc);
            seg_nos.push_back(si.seg_no);
        }
        if (scans.empty()) {
            return Result<BackupReport>::Err(
                "no non-empty segment to back up");
        }
        for (size_t i = 0; i < scans.size(); ++i) {
            meta.end_lsn = std::max(meta.end_lsn, scans[i].last_lsn);
            meta.checkpoint_lsn =
                std::max(meta.checkpoint_lsn, scans[i].checkpoint_lsn);
            report.records += scans[i].records;
        }
        if (meta.checkpoint_lsn == kNullLsn && !opts.allow_no_checkpoint) {
            return Result<BackupReport>::Err(
                "no decodable CHECKPOINT_END in WAL: recover() would refuse this "
                "set. Take a checkpoint before backup, or pass allow_no_checkpoint");
        }

        std::error_code ec;
        const std::string wal_dir = set_wal_dir(opts.dest_dir);
        fs::create_directories(wal_dir, ec);
        if (ec) {
            return Result<BackupReport>::Err("create dir failed: " + wal_dir +
                                             ": " + ec.message());
        }
        Status st = sync_dir(opts.dest_dir);
        if (!st.ok()) return Result<BackupReport>::Err(st.error());

        for (size_t i = 0; i < scans.size(); ++i) {
            BackupSegEntry e{};
            e.seg_no = scans[i].seg_no;
            e.first_lsn = scans[i].first_lsn;
            e.last_lsn = scans[i].last_lsn;
            const std::string dst = seg_path(wal_dir, e.seg_no);
            st = copy_prefix(seg_path(wal.dir(), e.seg_no), dst,
                             scans[i].valid_bytes, &e.crc32c, &e.bytes);
            if (!st.ok()) return Result<BackupReport>::Err(st.error());
            meta.segments.push_back(e);
            report.segments++;
            report.wal_bytes += e.bytes;
        }
        st = sync_dir(wal_dir);
        if (!st.ok()) return Result<BackupReport>::Err(st.error());

        if (!opts.page_file.empty()) {
            const uint64_t page_bytes = file_size_path(opts.page_file);
            const std::string dst =
                opts.dest_dir + "/" + backup_page_filename();
            uint64_t copied = 0;
            st = copy_prefix(opts.page_file, dst, page_bytes, &meta.page_crc32c,
                             &copied);
            if (!st.ok()) return Result<BackupReport>::Err(st.error());
            meta.page_bytes = copied;
            report.page_bytes = copied;
            st = sync_dir(opts.dest_dir);
            if (!st.ok()) return Result<BackupReport>::Err(st.error());
        }
    }  // 放闸门：写入恢复

    report.end_lsn = meta.end_lsn;
    report.checkpoint_lsn = meta.checkpoint_lsn;
    // meta 最后写：它的存在即「段与页都已拷贝且 fsync」的证据（与离线同）
    const Status st = write_meta(opts.dest_dir, meta);
    if (!st.ok()) return Result<BackupReport>::Err(st.error());
    return Result<BackupReport>::Ok(report);
}


Result<BackupReport> backup_create_incremental(const IncrementalOptions& opts) {
    if (opts.source_dir.empty() || opts.base_set.empty() ||
        opts.dest_dir.empty()) {
        return Result<BackupReport>::Err(
            "source_dir, base_set and dest_dir are required");
    }
    if (!file_exists(opts.source_dir)) {
        return Result<BackupReport>::Err("source dir does not exist: " +
                                         opts.source_dir);
    }

    // 基线必须是**完整**备份集：有页、有检查点、且本身不是增量。
    const Result<BackupMeta> bm = read_meta(opts.base_set);
    if (!bm.ok()) return Result<BackupReport>::Err("base set: " + bm.error());
    const BackupMeta& base = bm.value();
    if (base.incremental) {
        return Result<BackupReport>::Err(
            "base set is itself an incremental set; chaining increments is not "
            "supported. Restore it into a directory and take a full backup there "
            "first");
    }
    if (!base.restorable()) {
        return Result<BackupReport>::Err(
            "base set is not independently restorable (needs a checkpoint and a "
            "page file): " + opts.base_set);
    }
    if (base.segments.empty()) {
        return Result<BackupReport>::Err("base set has no segment entries");
    }
    if (base.segments.back().last_lsn != base.end_lsn) {
        return Result<BackupReport>::Err(
            "base set meta is inconsistent: last segment last_lsn (" +
            std::to_string(base.segments.back().last_lsn) + ") != end_lsn (" +
            std::to_string(base.end_lsn) + ")");
    }
    const uint64_t base_last_seg = base.segments.back().seg_no;

    bool dest_exists = false;
    std::string why;
    if (!dir_is_empty(opts.dest_dir, &dest_exists, &why)) {
        return Result<BackupReport>::Err("dest: " + why);
    }

    // 与离线全量备份同一口径：源目录独占锁，拒绝边写边备。
    std::error_code ec;
    std::string canonical;
    try {
        canonical = fs::canonical(opts.source_dir, ec).string();
    } catch (const std::exception&) {
        return Result<BackupReport>::Err("canonical path failed: " +
                                         opts.source_dir);
    }
    if (ec) {
        return Result<BackupReport>::Err("canonical path failed: " +
                                         opts.source_dir);
    }
    std::string lock_reason;
    std::unique_ptr<DirLock> lock = DirLock::acquire(canonical, &lock_reason);
    if (!lock) {
        return Result<BackupReport>::Err(
            "source WAL is in use (close the engine before backup): " +
            lock_reason);
    }

    const Result<std::vector<uint64_t>> segs = list_segments(opts.source_dir);
    if (!segs.ok()) return Result<BackupReport>::Err(segs.error());
    if (segs.value().empty()) {
        return Result<BackupReport>::Err("no *.wal segment in " +
                                         opts.source_dir);
    }
    for (size_t i = 1; i < segs.value().size(); ++i) {
        if (segs.value()[i] != segs.value()[i - 1] + 1) {
            return Result<BackupReport>::Err(
                "segment number gap: " + std::to_string(segs.value()[i - 1]) +
                " -> " + std::to_string(segs.value()[i]));
        }
    }
    // 基线末段必须还在。它被回收了 = 基线依赖的 WAL 已不存在，增量接上去会
    // 缺一截而**看不出来**（后续段号仍然是连续的）。这种情形只能重做全量。
    const auto it = std::lower_bound(segs.value().begin(), segs.value().end(),
                                     base_last_seg);
    if (it == segs.value().end() || *it != base_last_seg) {
        return Result<BackupReport>::Err(
            "base last segment " + std::to_string(base_last_seg) +
            " is no longer present in the source dir (reclaimed after the base "
            "backup?); a new full backup is required");
    }
    // 基线末段必须与源目录同名段**逐字节同前缀**。
    //
    // 这是「接错库」唯一能检测的地方：段号连续、三元组各自自洽，都无法说明
    // 两边是同一个数据库。两个都从段 0 开始、写入轮数相同的小库，段号会完全
    // 对得上；恢复时把 A 的页和 B 的 WAL 拼起来，数据全错而且看起来正常。
    {
        const BackupSegEntry& be = base.segments.back();
        const std::string base_seg =
            seg_path(set_wal_dir(opts.base_set), be.seg_no);
        // 文件缺失与「不是同一个库」必须报成两件事：前者是备份集坏了，
        // 后者是调用方给错了基线。混成一条会让排查方向完全走偏。
        if (!file_exists(base_seg)) {
            return Result<BackupReport>::Err(
                "base set is missing its last segment: " + base_seg);
        }
        if (!same_prefix(base_seg, seg_path(opts.source_dir, be.seg_no),
                         be.bytes)) {
            return Result<BackupReport>::Err(
                "base last segment " + std::to_string(be.seg_no) +
                " does not match the same segment in the source dir (first " +
                std::to_string(be.bytes) +
                " bytes differ): this base set belongs to a different database");
        }
    }
    const size_t first_idx = static_cast<size_t>(it - segs.value().begin());

    BackupMeta meta;
    meta.incremental = true;
    meta.base_end_lsn = base.end_lsn;
    meta.base_last_seg_no = base_last_seg;
    meta.base_page_bytes = base.page_bytes;
    meta.base_page_crc32c = base.page_crc32c;
    BackupReport report;
    // 基线里已有、本次没重拷的段数（= 源目录中 base_last_seg 之前的段数）
    report.segments_skipped = first_idx;

    std::vector<SegmentScan> scans;
    scans.reserve(segs.value().size() - first_idx);
    for (size_t i = first_idx; i < segs.value().size(); ++i) {
        const uint64_t seg = segs.value()[i];
        SegmentScan s = scan_segment_ro(seg_path(opts.source_dir, seg), seg);
        if (!s.error.empty()) return Result<BackupReport>::Err(s.error);
        if (s.truncated_header) {
            // 只有最新段可能是「建了文件没写段头」的残留（同全量备份）
            if (i + 1 != segs.value().size()) {
                return Result<BackupReport>::Err(
                    "segment was never fully created but is not the newest: " +
                    std::to_string(seg));
            }
            continue;
        }
        scans.push_back(s);
    }
    if (scans.empty()) {
        return Result<BackupReport>::Err(
            "no readable records after base end_lsn " +
            std::to_string(base.end_lsn) + ": nothing to back up");
    }

    for (const SegmentScan& s : scans) {
        meta.end_lsn = std::max(meta.end_lsn, s.last_lsn);
        meta.checkpoint_lsn = std::max(meta.checkpoint_lsn, s.checkpoint_lsn);
        report.records += s.records;
    }
    // 空增量：段在、但一条新记录都没有。产出这样一个集合只会让调用方以为
    // 「备份成功」，而它没有增加任何可恢复性 —— 必须报出来。
    if (meta.end_lsn <= base.end_lsn) {
        return Result<BackupReport>::Err(
            "no new records after base end_lsn " +
            std::to_string(base.end_lsn) +
            " (the base set already covers this WAL); nothing to back up");
    }

    const std::string wal_dir = set_wal_dir(opts.dest_dir);
    fs::create_directories(wal_dir, ec);
    if (ec) {
        return Result<BackupReport>::Err("create dir failed: " + wal_dir + ": " +
                                         ec.message());
    }
    Status st = sync_dir(opts.dest_dir);
    if (!st.ok()) return Result<BackupReport>::Err(st.error());

    // 段范围 = [base_last_seg, ...]，**含首段且整段重拷**。基线时刻该段被
    // 裁到当时的 valid_bytes，之后又长长了；只拷「段号 > base_last_seg」会
    // 丢掉 base_end_lsn 之后、该段末尾之前的记录，而恢复会「成功」。
    for (const SegmentScan& s : scans) {
        BackupSegEntry e{};
        e.seg_no = s.seg_no;
        e.first_lsn = s.first_lsn;
        e.last_lsn = s.last_lsn;
        const std::string dst = seg_path(wal_dir, s.seg_no);
        st = copy_prefix(seg_path(opts.source_dir, s.seg_no), dst, s.valid_bytes,
                         &e.crc32c, &e.bytes);
        if (!st.ok()) return Result<BackupReport>::Err(st.error());
        meta.segments.push_back(e);
        report.segments++;
        report.wal_bytes += e.bytes;
    }
    st = sync_dir(wal_dir);
    if (!st.ok()) return Result<BackupReport>::Err(st.error());

    report.end_lsn = meta.end_lsn;
    report.checkpoint_lsn = meta.checkpoint_lsn;
    // meta 最后写：它的存在即「段都已拷贝且 fsync」的证据（与全量同）
    st = write_meta(opts.dest_dir, meta);
    if (!st.ok()) return Result<BackupReport>::Err(st.error());
    return Result<BackupReport>::Ok(report);
}

Result<IncrementalRestoreReport> backup_restore_incremental(
    const std::string& inc_set, const std::string& base_set,
    const std::string& dest_dir, bool overwrite) {
    if (dest_dir.empty()) {
        return Result<IncrementalRestoreReport>::Err("dest_dir is required");
    }
    const Result<BackupMeta> im = read_meta(inc_set);
    if (!im.ok()) {
        return Result<IncrementalRestoreReport>::Err("incremental set: " +
                                                     im.error());
    }
    const BackupMeta& inc = im.value();
    if (!inc.incremental) {
        return Result<IncrementalRestoreReport>::Err(
            "not an incremental set (use backup_restore for a full set): " +
            inc_set);
    }
    const Result<BackupMeta> bm = read_meta(base_set);
    if (!bm.ok()) {
        return Result<IncrementalRestoreReport>::Err("base set: " + bm.error());
    }
    const BackupMeta& base = bm.value();
    if (base.incremental) {
        return Result<IncrementalRestoreReport>::Err(
            "base set is itself an incremental set; chaining is not supported");
    }
    if (!base.restorable()) {
        return Result<IncrementalRestoreReport>::Err(
            "base set is not independently restorable: " + base_set);
    }

    // 三元组：这是「接错基线」唯一能被检测的地方。接错不会让恢复失败 ——
    // 它会产出一个带着错误数据、看起来完全正常的库。
    if (base.end_lsn != inc.base_end_lsn) {
        return Result<IncrementalRestoreReport>::Err(
            "base set end_lsn (" + std::to_string(base.end_lsn) +
            ") != incremental base_end_lsn (" +
            std::to_string(inc.base_end_lsn) + "): wrong base set");
    }
    const uint64_t base_last = base.segments.empty()
                                   ? 0
                                   : base.segments.back().seg_no;
    if (base.segments.empty() || base_last != inc.base_last_seg_no) {
        return Result<IncrementalRestoreReport>::Err(
            "base set last segment (" + std::to_string(base_last) +
            ") != incremental base_last_seg_no (" +
            std::to_string(inc.base_last_seg_no) + "): wrong base set");
    }
    if (base.page_bytes != inc.base_page_bytes ||
        base.page_crc32c != inc.base_page_crc32c) {
        return Result<IncrementalRestoreReport>::Err(
            "base set page file (" + std::to_string(base.page_bytes) +
            " bytes, crc " + std::to_string(base.page_crc32c) +
            ") != incremental baseline page (" +
            std::to_string(inc.base_page_bytes) + " bytes, crc " +
            std::to_string(inc.base_page_crc32c) + "): wrong base set");
    }
    if (inc.segments.empty() ||
        inc.segments.front().seg_no != inc.base_last_seg_no) {
        return Result<IncrementalRestoreReport>::Err(
            "incremental set does not start at its declared base last segment");
    }

    // 两边都要完整校验：不校验就恢复等于把损坏扩散到一个看起来正常的目录。
    const Result<VerifyReport> vb = backup_verify(base_set);
    if (!vb.ok()) {
        return Result<IncrementalRestoreReport>::Err(
            "base set failed verification: " + vb.error());
    }
    const Result<VerifyReport> vi = backup_verify(inc_set);
    if (!vi.ok()) {
        return Result<IncrementalRestoreReport>::Err(
            "incremental set failed verification: " + vi.error());
    }

    std::error_code ec;
    const bool exists = fs::exists(dest_dir, ec);
    if (ec) {
        return Result<IncrementalRestoreReport>::Err("cannot stat " + dest_dir);
    }
    if (exists) {
        bool still_exists = false;
        std::string why;
        if (!dir_is_empty(dest_dir, &still_exists, &why)) {
            if (!overwrite) {
                return Result<IncrementalRestoreReport>::Err("dest: " + why);
            }
            fs::remove_all(dest_dir, ec);
            if (ec) {
                return Result<IncrementalRestoreReport>::Err(
                    "cannot clear " + dest_dir + ": " + ec.message());
            }
        }
    }
    fs::create_directories(dest_dir, ec);
    if (ec) {
        return Result<IncrementalRestoreReport>::Err(
            "create dir failed: " + dest_dir + ": " + ec.message());
    }

    IncrementalRestoreReport rep;
    rep.dir = dest_dir;

    // 1. 基线：段 + 页
    const std::string base_wal = set_wal_dir(base_set);
    for (const BackupSegEntry& e : base.segments) {
        uint32_t crc = 0;
        uint64_t bytes = 0;
        Status st = copy_prefix(seg_path(base_wal, e.seg_no),
                                seg_path(dest_dir, e.seg_no), e.bytes, &crc,
                                &bytes);
        if (!st.ok()) return Result<IncrementalRestoreReport>::Err(st.error());
        if (bytes != e.bytes || crc != e.crc32c) {
            return Result<IncrementalRestoreReport>::Err(
                "copied base segment changed: " + std::to_string(e.seg_no));
        }
        rep.base_segments++;
        rep.wal_bytes += bytes;
    }
    if (base.page_bytes > 0) {
        uint32_t crc = 0;
        uint64_t bytes = 0;
        Status st = copy_prefix(base_set + "/" + backup_page_filename(),
                                dest_dir + "/" + backup_page_filename(),
                                base.page_bytes, &crc, &bytes);
        if (!st.ok()) return Result<IncrementalRestoreReport>::Err(st.error());
        if (crc != base.page_crc32c) {
            return Result<IncrementalRestoreReport>::Err(
                "copied base page file changed");
        }
        rep.page_bytes = bytes;
    }

    // 2. 增量段覆盖同名基线段。copy_prefix 会删除重建目标，所以基线里那个
    //    更短的旧版本不会留下尾巴 —— 这正是「末段必须整段重拷」能成立的原因。
    const std::string inc_wal = set_wal_dir(inc_set);
    for (const BackupSegEntry& e : inc.segments) {
        const std::string dst = seg_path(dest_dir, e.seg_no);
        const bool existed = file_exists(dst);
        uint32_t crc = 0;
        uint64_t bytes = 0;
        Status st = copy_prefix(seg_path(inc_wal, e.seg_no), dst, e.bytes, &crc,
                                &bytes);
        if (!st.ok()) return Result<IncrementalRestoreReport>::Err(st.error());
        if (bytes != e.bytes || crc != e.crc32c) {
            return Result<IncrementalRestoreReport>::Err(
                "copied incremental segment changed: " +
                std::to_string(e.seg_no));
        }
        if (existed) rep.overwritten++;
        rep.inc_segments++;
        rep.wal_bytes += bytes;
    }

    const Status st = sync_dir(dest_dir);
    if (!st.ok()) return Result<IncrementalRestoreReport>::Err(st.error());
    return Result<IncrementalRestoreReport>::Ok(rep);
}

}  // namespace wal
