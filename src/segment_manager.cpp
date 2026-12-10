// segment_manager.cpp —— 段文件的创建 / 追加 / fsync / 扫描 / 截断
#include "wal/segment_manager.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <vector>

#include "wal/fault_injector.h"
#include "wal/manifest.h"
#include "wal/wal_io.h"

namespace fs = std::filesystem;

namespace wal {

namespace {

constexpr uint64_t kSegHdrSize = sizeof(SegmentHeader);
// 稀疏索引采样间隔：每写入这么多条记录记录一个 (LSN → 偏移) 检查点
constexpr uint64_t kIndexStride = 256;
// 段目录中「无此段」的哨兵
constexpr size_t kNoSegment = static_cast<size_t>(-1);

Status io_err(const std::string& what, const std::string& path) {
    return Status::Err(what + ": " + path);
}

std::string io_err_str(const std::string& what, const std::string& path) {
    return what + ": " + path;
}

std::string offset_str(uint64_t off) { return std::to_string(off); }

// 诊断开关：关闭顺序读缓冲，回到「每条记录两次 pread」的旧路径。
// 只为 A/B 取证存在（roadmap 2.3），不是受支持的配置。
bool env_set(const char* name) {
    char buf[8] = {0};
    size_t len = 0;
#if defined(_MSC_VER)
    if (getenv_s(&len, buf, sizeof(buf), name) != 0) return false;
#else
    const char* v = std::getenv(name);
    if (v != nullptr) {
        std::snprintf(buf, sizeof(buf), "%s", v);
        len = std::strlen(buf);
    }
#endif
    if (len == 0 || buf[0] == '\0') return false;
    // 与工程其他开关一致：只认 "0"/"false"/空为假，其余一律视为真
    return !(len == 1 && (buf[0] == '0')) && !(buf[0] == 'f' && buf[1] == 'a');
}

// 顺序读缓冲的单块大小。取 32 KiB 的理由：
//   · 一条 UPDATE 记录约 60–100 字节 → 一块装 300–500 条，把「每条 2 次
//     pread」压成「每块 1 次」；
//   · 同时它是「随机单条读」的最坏过读量（32 KiB），在页缓存里可以忽略。
// 记录体超过块大小时按需从该记录起点重读，不影响正确性。
constexpr uint64_t kReadChunkSize = 32 * 1024;

// 记录读缓冲：把「头 + 体」两次 pread 合并成一次块读。
//
// 语义与逐条 pread 完全一致——read() 返回 false 就是「这段字节没读全」，
// 调用方照旧按 torn-tail / 真实损坏分支处理。它只是把系统调用次数降下来，
// 不改变任何判据。
class RecordReader {
public:
    RecordReader(int fd, uint64_t size, bool buffered,
                 std::atomic<uint64_t>* preads, std::atomic<uint64_t>* bytes)
        : fd_(fd), size_(size), buffered_(buffered),
          preads_(preads), bytes_(bytes) {}

    // 读 [off, off+len)；返回 true 表示 len 字节全读到。
    bool read(uint64_t off, void* dst, size_t len) {
        if (len == 0) return true;
        if (off >= size_) return false;
        if (!buffered_) {
            const ssize_t got = io::pread(fd_, dst, len, off);
            note(got);
            return got >= 0 && static_cast<uint64_t>(got) == len;
        }
        if (buf_len_ != 0 && off >= buf_off_ &&
            off + len <= buf_off_ + buf_len_) {
            std::memcpy(dst, buf_.data() + (off - buf_off_), len);
            return true;
        }
        // 装填一边块。want 至少覆盖本次请求（超大记录体时按需扩大），
        // 且不越过文件末尾——越界读在模拟层下会伪造出影子之外的零字节。
        const uint64_t remain = size_ - off;
        const uint64_t want =
            std::min<uint64_t>(std::max<uint64_t>(len, kReadChunkSize), remain);
        buf_.resize(static_cast<size_t>(want));
        const ssize_t got = io::pread(fd_, buf_.data(), want, off);
        note(got);
        if (got <= 0) {
            buf_len_ = 0;
            return false;
        }
        buf_off_ = off;
        buf_len_ = static_cast<uint64_t>(got);
        if (buf_len_ < len) return false;
        std::memcpy(dst, buf_.data(), len);
        return true;
    }

private:
    void note(ssize_t got) {
        preads_->fetch_add(1, std::memory_order_relaxed);
        if (got > 0) {
            bytes_->fetch_add(static_cast<uint64_t>(got),
                              std::memory_order_relaxed);
        }
    }

    int fd_;
    uint64_t size_;
    bool buffered_;
    std::atomic<uint64_t>* preads_;
    std::atomic<uint64_t>* bytes_;
    std::vector<std::byte> buf_;
    uint64_t buf_off_{0};
    uint64_t buf_len_{0};
};

}  // namespace

// 段扫描结果：合法末尾偏移 + 首/末 LSN + 稀疏索引
struct ScanResult {
    uint64_t valid_bytes{kSegHdrSize};
    Lsn first_lsn{kNullLsn};
    Lsn last_lsn{kNullLsn};
    std::vector<std::pair<Lsn, uint64_t>> index;  // (LSN, 记录起始偏移)
    std::string error;                            // 非空 = 真实损坏，不可上报
    // 文件比段头还短 ⇒ 它是在「创建文件」与「写段头」之间崩溃留下的。
    // 这**不是**损坏（见 scan_segment 的说明），但需要单独标记以便重建段头。
    bool truncated_header{false};
};

static ScanResult scan_segment(const std::string& path, uint64_t expect_seg);

SegmentManager::SegmentManager(std::string dir, uint64_t segment_capacity)
    : dir_(std::move(dir)),
      segment_capacity_(segment_capacity != 0 ? segment_capacity
                                              : kDefaultSegmentCapacity) {
    // 顺序读缓冲默认开启；WAL_READ_UNBUFFERED=1 关闭，仅用于 A/B 取证。
    // 在构造时定死（而不是每次读时查环境）是为了让一份 ReadStats 只有一种
    // 口径——运行期翻转会让「pread/记录」比值混着两种模式，测不出来。
    buffered_reads_ = !env_set("WAL_READ_UNBUFFERED");
}

SegmentManager::~SegmentManager() {
    if (fd_ >= 0) io::close(fd_);
}

std::string SegmentManager::segment_filename(uint64_t seg_no) {
    char name[32];
    std::snprintf(name, sizeof(name), "%016llu.wal",
                  static_cast<unsigned long long>(seg_no));
    return name;
}

std::vector<SegmentInfo> SegmentManager::segment_list() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return segments_;
}

size_t SegmentManager::current_index_locked() const {
    return index_of_segment_locked(
        current_seg_.load(std::memory_order_acquire));
}

// 按段号定位目录条目。不存在返回 kNoSegment。
//
// 注意：roll_to_locked 内部必须用它，而不是 current_index_locked()——
// 后者按 current_seg_ 查找，而 current_seg_ 在切换完成前仍是「上一段」，
// open() 首次进入时更是默认值 0，会把扫描结果写进错误的条目。
size_t SegmentManager::index_of_segment_locked(uint64_t seg_no) const {
    for (size_t i = 0; i < segments_.size(); ++i) {
        if (segments_[i].seg_no == seg_no) return i;
    }
    return kNoSegment;
}


Status SegmentManager::open() {
    std::error_code ec;
    fs::create_directories(dir_, ec);
    if (ec) return io_err("create_directories failed", dir_);

    // 同目录独占锁。只在首次 open() 时获取；recover() 会重复调用 open()，
    // 不能因此把自己锁在外面。锁持有到析构。
    if (!dir_lock_) {
        std::string canonical_dir;
        try {
            canonical_dir = fs::canonical(dir_, ec).string();
        } catch (const std::exception&) {
            return Status::Err("canonical path failed for " + dir_);
        }
        if (ec) return io_err("canonical path failed", dir_);
        std::string reason;
        dir_lock_ = DirLock::acquire(canonical_dir, &reason);
        if (!dir_lock_) {
            // 第二个引擎指向同一目录：必须明确拒绝，绝不静默接受
            return Status::Err(reason);
        }
    }

    // 1. 列出目录中所有段号
    std::vector<uint64_t> seg_nos;
    for (const auto& entry : fs::directory_iterator(dir_, ec)) {
        if (ec) break;
        const std::string name = entry.path().filename().string();
        if (name.size() == 20 && name.compare(16, 4, ".wal") == 0) {
            // 只接受 16 位十进制段号。旧实现的 strtoull 对非数字文件名
            //（如 "abcdefghijklmnop.wal"）返回 0，等于把任意垃圾文件当成
            // 段 0；后续 open 会按段 0 去重写/截断它。显式解析并校验。
            uint64_t seg_no = 0;
            bool all_digits = true;
            for (int i = 0; i < 16; ++i) {
                const char c = name[static_cast<size_t>(i)];
                if (c < '0' || c > '9') { all_digits = false; break; }
                seg_no = seg_no * 10 + static_cast<uint64_t>(c - '0');
            }
            if (all_digits) seg_nos.push_back(seg_no);
        }
    }
    std::sort(seg_nos.begin(), seg_nos.end());

    if (seg_nos.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        segments_.clear();
        return roll_to_locked(0);
    }

    // 2. 优先用清单重建已关闭段的目录（O(段数) 而非 O(整个 WAL)）。
    //    清单只是缓存：不可用或与目录不符时回退全量扫描，不报错。
    //    唯一例外是「清单说段存在、文件却不在」——那是数据缺失，必须报错。
    const std::string mpath = dir_ + "/" + manifest_filename();
    std::vector<SegmentInfo> dir;
    bool from_manifest = false;
    // 全量扫描路径下顺带收集到的稀疏索引，落盘为边车
    std::map<uint64_t, SegIndexEntries> scanned_index;
    {
        std::vector<ManifestEntry> men;
        std::string merr;
        if (!manifest_broken_ &&
            manifest_load(mpath, &men, &merr) &&
            men.size() == seg_nos.size() - 1) {
            // 清单必须覆盖除最后一个以外的全部段（当前段永远重扫，
            // 因为它可能留有 torn 尾部）
            bool consistent = true;
            for (size_t i = 0; i < men.size(); ++i) {
                if (men[i].seg_no != seg_nos[i]) { consistent = false; break; }
            }
            if (consistent) {
                for (const ManifestEntry& e : men) {
                    // 清单声称 valid_bytes 字节已持久，磁盘文件却更短 —— 这不是
                    // 「清单过期」：条目只在段数据 fsync **之后**才追加，所以清单
                    // 覆盖的长度必然真实存在过。变短只能来自外部破坏（拷贝不全、
                    // fsck 修复、误 truncate），属于真实数据缺失，必须在 open 期
                    // 就拒绝。否则 open 接受、读到尾部才报「record truncated」，
                    // 把缺失推迟给调用方——正是 roadmap 4.2 记录的分裂形态。
                    // 反过来「文件更长」不报错：超出清单边界的字节不属于这段日志
                    // （外部追加），read_range 以 valid_bytes 为界忽略它们。
                    // 代价是每段一次 stat，仍是 O(段数)，不破坏清单的初衷。
                    const std::string spath =
                        dir_ + "/" + segment_filename(e.seg_no);
                    const int sfd = io::open_rd(spath.c_str());
                    if (sfd < 0) {
                        return Status::Err(
                            "segment listed in manifest cannot be opened: " +
                            segment_filename(e.seg_no));
                    }
                    const uint64_t actual =
                        static_cast<uint64_t>(io::file_size(sfd));
                    io::close(sfd);
                    if (actual < e.valid_bytes) {
                        return Status::Err(
                            "segment shorter than manifest claims: " +
                            segment_filename(e.seg_no) + " (file=" +
                            std::to_string(actual) + ", manifest=" +
                            std::to_string(e.valid_bytes) + ")");
                    }
                    SegmentInfo info;
                    info.seg_no = e.seg_no;
                    info.first_lsn = e.first_lsn;
                    info.last_lsn = e.last_lsn;
                    info.valid_bytes = e.valid_bytes;
                    dir.push_back(info);
                }
                // 清单只覆盖已关闭段。当前段必须补一个占位条目——它可能有
                // torn 尾部，roll_to_locked 会重新扫描并填充实段信息。
                dir.push_back(SegmentInfo{});
                dir.back().seg_no = seg_nos.back();
                from_manifest = true;
            }
        }
        if (!from_manifest && !manifest_broken_) {
            // 清单列出但文件不存在 → 数据缺失，绝不回退
            if (manifest_load(mpath, &men, &merr)) {
                for (const ManifestEntry& e : men) {
                    const bool exists = std::binary_search(
                        seg_nos.begin(), seg_nos.end(), e.seg_no);
                    if (!exists) {
                        return Status::Err(
                            "segment listed in manifest is missing on disk: " +
                            segment_filename(e.seg_no));
                    }
                }
            }
        }
    }

    // 3. 回退路径：逐段扫描重建目录。任一段损坏都必须报错——即使损坏的是
    //    历史段，恢复逻辑也需要知道那段数据不可信。
    if (!from_manifest) {
        for (uint64_t seg : seg_nos) {
            const ScanResult scan =
                scan_segment(dir_ + "/" + segment_filename(seg), seg);
            if (!scan.error.empty()) return Status::Err(scan.error);
            // 未写完段头的段只能是**最新**的那一段：更早的段若还没写完段头，
            // 就不可能有更晚的段被创建出来。看到这种组合说明段目录本身
            // 不可信（有人手工塞文件、或目录枚举被污染），必须拒绝。
            if (scan.truncated_header && seg != seg_nos.back()) {
                return Status::Err(
                    "segment was never fully created but is not the newest: " +
                    segment_filename(seg));
            }
            SegmentInfo info;
            info.seg_no = seg;
            info.valid_bytes = scan.valid_bytes;
            info.first_lsn = scan.first_lsn;
            info.last_lsn = scan.last_lsn;
            dir.push_back(info);
            // 扫描时已经把稀疏索引算出来了，顺手落盘为边车：否则这次
            // open 之后历史段仍无索引，Undo 的随机点查要退化成全扫，
            // 直到下一次段滚动才改善。
            if (!scan.index.empty()) scanned_index[seg] = scan.index;
        }
    }

    // 4. 段号必须连续。缺口意味着数据缺失，不能当作「中间没有数据」
    for (size_t i = 1; i < dir.size(); ++i) {
        if (dir[i].seg_no != dir[i - 1].seg_no + 1) {
            return Status::Err("segment sequence gap: " +
                               segment_filename(dir[i - 1].seg_no) + " -> " +
                               segment_filename(dir[i].seg_no));
        }
    }
    // 5. LSN 范围必须单调不交叠 —— 段内 LSN 递增是恢复扫描的前提
    for (size_t i = 1; i < dir.size(); ++i) {
        if (dir[i - 1].last_lsn != kNullLsn && dir[i].first_lsn != kNullLsn &&
            dir[i].first_lsn <= dir[i - 1].last_lsn) {
            return Status::Err("segment LSN overlap at segment " +
                               segment_filename(dir[i].seg_no));
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    segments_ = std::move(dir);
    manifest_broken_ = false;
    // 边车索引不是必需的：写失败只会让恢复变慢，不影响正确性。故不报错。
    persist_all_indexes_locked(scanned_index);
    const Status st = roll_to_locked(seg_nos.back());
    if (!st.ok()) return st;
    // 自愈：全量扫描过的路径（或清单刚被追加过）之后，把「已关闭段」的条目
    // 一次性写齐，使下次 open 只需 O(段数) 读取。
    rewrite_manifest_locked();
    return Status::Ok();
}

// 调用方须持有 mutex_。清单只记录已关闭段（最后一段永远重扫）。
//
// **size() < 2 时也必须重写（成空清单），不能提前返回。** 截断 / 回收可能
// 正好把目录裁到只剩当前段，此时磁盘上的旧清单仍列着已被删除的段；若留着
// 不清，下次 open() 会因「清单说有、文件却不在」拒绝启动——一次合法的
// truncate/discard_before 就把 WAL 永久锁死（详见测试
// test_truncate_to_first_segment_reopen / test_reclaim_to_current_reopen）。
// 写成只有头的空清单后，manifest_load 返回「不可用」→ 回退全量扫描，安全。
Status SegmentManager::write_manifest_entries_locked(
    const std::vector<ManifestEntry>& entries) {
    std::string merr;
    if (!manifest_rewrite(dir_ + "/" + manifest_filename(), entries, &merr)) {
        // 清单写失败绝不能只是「记一笔」然后继续删段。调用方（truncate /
        // discard_before）必须在这里中止，保持 fd 与 segments_ 原样——
        // 否则磁盘上会出现「清单不完整 + 文件已被删」的组合，下次 open
        // 要么拒绝启动（清单说有的段不存在），要么静默少读一段历史。
        manifest_broken_ = true;
        return Status::Err("manifest rewrite failed: " + merr +
                           " (refusing to delete any segment file)");
    }
    return Status::Ok();
}

// 取 segs[from, from+count) 的清单条目（清单只覆盖已关闭段，即除最后一段外
// 的所有保留段）。必须在**裁剪 segments_ 之前**调用——这正是「先写清单、
// 后删文件」的关键：清单描述的是裁剪后的目标状态。
static std::vector<ManifestEntry> manifest_entries_range(
    const std::vector<SegmentInfo>& segs, size_t from, size_t count) {
    std::vector<ManifestEntry> entries;
    if (count >= 2) entries.reserve(count - 1);
    for (size_t i = from; i + 1 < from + count; ++i) {
        ManifestEntry me;
        me.seg_no = segs[i].seg_no;
        me.first_lsn = segs[i].first_lsn;
        me.last_lsn = segs[i].last_lsn;
        me.valid_bytes = segs[i].valid_bytes;
        entries.push_back(me);
    }
    return entries;
}

void SegmentManager::rewrite_manifest_locked() {
    (void)write_manifest_entries_locked(
        manifest_entries_range(segments_, 0, segments_.size()));
}


// 逐条校验记录（magic + CRC），返回该段的合法末尾偏移与首末 LSN。
//
// 关键语义：只有「最后一条记录不完整」（torn write，崩溃于 write 中途）才允许
// 静默截断。若在文件中部遇到 CRC 失败 / magic 错误，说明是真实存储损坏，
// 必须通过 error 上报——静默截断会丢掉已提交事务的数据。
static ScanResult scan_segment(const std::string& path, uint64_t expect_seg) {
    ScanResult res;
const int rfd = io::open_rd(path.c_str());
    if (rfd < 0) {
        res.error = "open failed: " + path;
        return res;
    }

    const uint64_t fsize = static_cast<uint64_t>(io::file_size(rfd));

    // **文件比段头还短** ⇒ 它是在段滚动的「创建文件」与「写段头」之间崩溃
    // 留下的。这不是磁盘损坏：
    //   · 记录只能在段头写完之后才追加（write_off_ 从 kSegHdrSize 起），
    //     所以短文件必然**不含任何记录**；
    //   · 文件不会因为崩溃而变短，所以短只可能是「没写完」。
    // 当成「段头损坏」报错，会让一次滚动中的崩溃把 WAL 永久锁死——而崩溃
    // 恰恰最容易聚集在这种低频事件上。
    //
    // 这里只做「可读性」判断；把它当成空段、并重建段头，由 roll_to_locked
    // 负责（open() 的目录扫描阶段还不能写文件）。
    if (fsize < sizeof(SegmentHeader)) {
        io::close(rfd);
        res.truncated_header = true;
        res.valid_bytes = 0;
        res.first_lsn = kNullLsn;
        res.last_lsn = kNullLsn;
        return res;
    }

    SegmentHeader hdr{};
    if (io::pread(rfd, &hdr, sizeof(hdr), 0) != sizeof(hdr) ||
        hdr.magic != kSegmentMagic) {
        io::close(rfd);
        res.error = "segment header invalid: " + path;
        return res;
    }
    // 版本检查：拒绝任何高于当前格式版本的段。当前只有格式 1，全仓库统一
    // 标准 CRC-32C；这一层检查只拦截未来格式，不参与算法选择。version 字段
    // 本身被 CRC 覆盖，篡改版本号会先被 CRC 检出。
    if (hdr.version > kFormatVersion) {
        io::close(rfd);
        res.error = "unsupported segment format version " +
                    std::to_string(hdr.version) + " (this build supports <= " +
                    std::to_string(kFormatVersion) + "): " + path;
        return res;
    }
    // 段头 CRC 校验：段头位翻转不能再被静默忽略
    if (segment_header_crc(hdr) != hdr.crc32c) {
        io::close(rfd);
        res.error = "segment header CRC mismatch: " + path;
        return res;
    }
    // 文件名与段头 segment_no 必须一致，否则滚动/恢复会写错文件
    if (hdr.segment_no != expect_seg) {
        io::close(rfd);
        res.error = "segment_no in header (" + std::to_string(hdr.segment_no) +
                    ") does not match filename (" +
                    std::to_string(expect_seg) + "): " + path;
        return res;
    }

uint64_t off = kSegHdrSize;
    uint64_t last_valid = kSegHdrSize;
    uint64_t since_index = 0;

    while (off + sizeof(WalRecordHeader) <= fsize) {
        WalRecordHeader rh{};
        if (io::pread(rfd, &rh, sizeof(rh), off) != sizeof(rh)) break;
        if (rh.magic != kRecordMagic) {
            res.error = "record magic mismatch at offset " + offset_str(off) +
                        " (lsn field=" + std::to_string(rh.lsn) + "): " + path;
            break;
        }
        const uint64_t total = sizeof(WalRecordHeader) + rh.length;
        if (off + total > fsize) break;  // 尾部不完整 → 合法 torn write

        std::vector<std::byte> body(rh.length);
        if (rh.length > 0) {
            if (io::pread(rfd, body.data(), rh.length,
                          off + sizeof(WalRecordHeader)) !=
                static_cast<ssize_t>(rh.length)) {
                break;  // 尾部不完整 → 合法 torn write
            }
        }
        if (!verify_record(rh, body.empty() ? nullptr : body.data())) {
            // 记录声明的长度能完整读出，但内容校验失败 → 真实损坏。
            // 若它恰好是文件最后一条，崩溃于 write 过程也可能产生这种结果，
            // 故仅当它后面没有更多数据时才降级为 torn write。
            if (off + total >= fsize) break;  // 合法 torn write（尾部）
            res.error = "CRC mismatch at offset " + offset_str(off) +
                        " (lsn=" + std::to_string(rh.lsn) + "): " + path;
            break;
        }

        if (since_index == 0) res.index.emplace_back(rh.lsn, off);
        if (++since_index >= kIndexStride) since_index = 0;

        if (res.first_lsn == kNullLsn) res.first_lsn = rh.lsn;
        last_valid = off + total;
        res.last_lsn = rh.lsn;
        off += total;
    }
    io::close(rfd);
    res.valid_bytes = last_valid;
    return res;
}

// 调用方须持有 mutex_
Status SegmentManager::roll_to_locked(uint64_t seg_no) {
    // 先记住「上一段」再关 fd_：open() 首次进入时 fd_ < 0，
    // 不存在上一段，不能往清单里写任何东西。
    const bool had_previous = fd_ >= 0;
    const uint64_t prev_seg = current_seg_.load(std::memory_order_acquire);

    if (had_previous) {
        const int rc = io::fsync(fd_);
        // 边车索引必须在段 fsync **之后**才写：它引用段内的字节偏移，
        // 段没落盘时索引可能指向尚未持久的偏移。不过它是缓存，即使写早了
        // 也只会让读取多扫一次（CRC/范围校验会兜住），所以顺序只为严谨。
        persist_current_index_locked();
        io::close(fd_);
        fd_ = -1;
        if (rc != 0) {
            return Status::Err("fsync failed before segment switch: " +
                               current_path_);
        }
    }

    current_path_ = dir_ + "/" + segment_filename(seg_no);
    bool new_file = !fs::exists(current_path_);

    fd_ = io::open_rw(current_path_.c_str());
    if (fd_ < 0) return io_err("open failed", current_path_);

    // 文件比段头还短 ⇒ 段滚动中途崩溃（「创建文件」与「写段头」之间）。
    // 它必然是空的（记录只能在段头写完后追加），所以按「新建」处理：
    // 重写段头并把写偏移复位。少了这一步，下一条记录会写到 offset 0 ——
    // **把段头覆盖掉**，于是这个段在下次 open 时被判为损坏。
    if (!new_file &&
        static_cast<uint64_t>(io::file_size(fd_)) < kSegHdrSize) {
        new_file = true;
    }

    // 崩溃点：新段文件已创建、段头还没写。此时磁盘上多出一个比段头还短的段
    // —— 恢复必须把它当成「空的崩溃残留段」而不是损坏（见 scan_segment）。
    FAULT_POINT("wal_roll_after_new_file_created");

    if (new_file) {
        // 关闭上一段时，把它固化进清单。顺序必须是
        // fsync(旧段) → 追加清单 → fsync(清单) → 创建新段。
        // 崩溃在任一步之间，清单只会「落后于」目录（→ open 回退全量扫描），
        // 绝不会出现「清单说有、文件却没有」的情况。
        if (had_previous && prev_seg != seg_no) {
            const size_t prev = index_of_segment_locked(prev_seg);
            if (prev != kNoSegment) {
                ManifestEntry me;
                me.seg_no = segments_[prev].seg_no;
                me.first_lsn = segments_[prev].first_lsn;
                me.last_lsn = segments_[prev].last_lsn;
                me.valid_bytes = segments_[prev].valid_bytes;
                std::string merr;
                if (!manifest_append(dir_ + "/" + manifest_filename(), me,
                                     &merr)) {
                    // 清单写失败不能丢数据：退回全量扫描模式即可，
                    // 但必须让调用方知道（open 会重扫，结果仍正确）
                    manifest_broken_ = true;
                }
            }
        }

        // 崩溃点：旧段的清单条目已追加，新段的段头还没写。
        // 此时清单与目录**一致**（都在），但最新段是空的 —— 恢复必须能处理。
        FAULT_POINT("wal_roll_after_manifest_append");

        // 目录中必须已有该段条目；若没有，只能是「当前段 +1」，
        // 此时追加新条目。段号出现缺口说明目录与磁盘不一致，必须拒绝。
        size_t idx = index_of_segment_locked(seg_no);
        if (idx == kNoSegment) {
            const bool dir_empty = segments_.empty();
            if (!dir_empty && seg_no != prev_seg + 1) {
                return Status::Err("refusing to create non-contiguous segment " +
                                   segment_filename(seg_no));
            }
            segments_.push_back(SegmentInfo{});
            segments_.back().seg_no = seg_no;
            idx = segments_.size() - 1;
        }
        SegmentHeader hdr{};
        hdr.magic = kSegmentMagic;
        hdr.version = kFormatVersion;
        hdr.segment_no = seg_no;
        hdr.start_lsn = kNullLsn;  // 首条记录写入后回填
        // 段头 CRC 用标准 CRC-32C
        hdr.crc32c = segment_header_crc(hdr);
        // 段头必须写在 offset 0，且文件长度恰好是 kSegHdrSize。
        //
        // 旧代码是 `::write(fd_, &hdr, sizeof(hdr))`，依赖 fd 当前偏移为 0。
        // 但新建分支之前调用过 `io::file_size(fd_)`，而旧实现把 fd 留在了
        // EOF——于是段头被写到文件末尾，offset 0 处仍是零字节。下次 open()
        // 读到 magic=0，报「segment header invalid」，把刚滚动的 WAL 判成损坏
        //（已运行证实 T1）。用 pwrite 显式指定偏移，并先定长，彻底摆脱对
        // 当前偏移（以及 file_size 实现细节）的依赖。
        if (io::truncate(fd_, kSegHdrSize) != 0) {
            return io_err("resize new segment to header size failed",
                          current_path_);
        }
        if (io::pwrite(fd_, &hdr, sizeof(hdr), 0) !=
            static_cast<ssize_t>(sizeof(hdr))) {
            return io_err("write segment header failed", current_path_);
        }
        // 崩溃点：段头已写入但未 fsync。文件短于段头 ⇒ 恢复按空段处理；
        // 段头完整 ⇒ 恢复正常识别。两种都必须能打开。
        FAULT_POINT("wal_roll_after_header_before_fsync");
        if (io::fsync(fd_) != 0) {
            return io_err("fsync segment header failed", current_path_);
        }
        // 目录项持久化：段头内容 fsync 只保证「文件里有正确字节」，不保证
        // 「这个文件名存在于目录里」。崩溃后目录项丢失时，该段等于从未出现，
        // 恢复会看到段号缺口并拒绝启动。Windows 上返回 kUnsupported（平台
        // 无法做到），不是失败，也不假装已持久化 —— 见 wal_io.h。
        std::string derr;
        const io::DirSyncResult ds = io::fsync_dir(dir_, &derr);
        if (ds == io::DirSyncResult::kFailed) {
            return io_err("directory fsync failed after creating segment: " +
                              derr,
                          current_path_);
        }
        write_off_ = kSegHdrSize;
        file_end_lsn_ = kNullLsn;
        index_.clear();
        index_count_ = 0;
        pending_start_lsn_ = true;
    } else {
        if (index_of_segment_locked(seg_no) == kNoSegment) {
            return Status::Err("segment not in directory: " + current_path_);
        }
        // 文件已存在：重扫定位合法末尾，截掉 torn write 尾巴
        const ScanResult scan = scan_segment(current_path_, seg_no);
        if (!scan.error.empty()) return Status::Err(scan.error);
        write_off_ = scan.valid_bytes;
        file_end_lsn_ = scan.last_lsn;
        index_.clear();
        for (const auto& kv : scan.index) index_[kv.first] = kv.second;
        index_count_ = 0;
        pending_start_lsn_ = (scan.first_lsn == kNullLsn);
        // 崩溃点：已定位 torn 边界，尚未截断
        FAULT_POINT("wal_open_before_truncate_tail");
        if (io::truncate(fd_, write_off_) != 0) {
            return io_err("truncate tail failed", current_path_);
        }
        // 该段可能来自清单占位条目，必须用扫描结果填齐首 LSN，
        // 否则 read_range 的 first_lsn 剪枝会漏掉整段记录。
        // 注意按 seg_no 定位，不能用 current_index_locked()——后者找的是
        // current_seg_，open() 首次进入时它还是默认值 0，会写错条目。
        const size_t idx0 = index_of_segment_locked(seg_no);
        if (idx0 != kNoSegment) {
            segments_[idx0].first_lsn = scan.first_lsn;
            segments_[idx0].last_lsn = scan.last_lsn;
            segments_[idx0].valid_bytes = scan.valid_bytes;
        }
    }

    current_seg_.store(seg_no, std::memory_order_release);
    const size_t cur = index_of_segment_locked(seg_no);
    if (cur != kNoSegment) {
        segments_[cur].valid_bytes = write_off_;
        // 当前段是空的（刚滚动过来、或滚动中途崩溃留下的残留段）时，
        // file_end_lsn_ 是 kNullLsn。此时它**不能**代表「日志的末尾」——
        // 最新的一条记录在**上一段**里。若让它停在 0：
        //   · `WalEngine::recover()` 会返回 0，LSN 分配器从 1 重新开始
        //   · 下一条记录拿到 LSN 1，与崩溃前的记录撞号
        // 而 LSN 撞号会直接毁掉整份日志（prev_lsn 链、Redo 幂等判定、
        // Undo 起点全部失效），且没有任何错误信号。
        //
        // 所以「当前段为空」时，末尾 LSN 取上一段的 last_lsn。
        if (file_end_lsn_ == kNullLsn && cur > 0) {
            file_end_lsn_ = segments_[cur - 1].last_lsn;
        }
        segments_[cur].last_lsn = file_end_lsn_;
        if (pending_start_lsn_) segments_[cur].first_lsn = kNullLsn;
    }
    return Status::Ok();
}


Status SegmentManager::roll_to(uint64_t seg_no) {
    std::lock_guard<std::mutex> lock(mutex_);
    return roll_to_locked(seg_no);
}

// 调用方须持有 mutex_
Status SegmentManager::patch_segment_start_lsn(Lsn lsn) {
    SegmentHeader hdr{};
    if (io::pread(fd_, &hdr, sizeof(hdr), 0) != sizeof(hdr)) {
        return io_err("pread segment header failed", current_path_);
    }
    hdr.start_lsn = lsn;
    // 回填后重算段头 CRC（覆盖 start_lsn，算法仍是标准 CRC-32C）
    hdr.crc32c = segment_header_crc(hdr);
    if (io::pwrite(fd_, &hdr, sizeof(hdr), 0) != sizeof(hdr)) {
        return io_err("pwrite segment header failed", current_path_);
    }
    return Status::Ok();
}

Status SegmentManager::append(const WalRecord& rec) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ < 0) return Status::Err("segment manager not open");

    const uint64_t rec_size = sizeof(WalRecordHeader) + rec.body.size();

    // 容量滚动：按**字节**而非记录数。write_off_ > kSegHdrSize 的条件保证
    // 单条超大记录仍能写入（独占一个新段），否则它永远写不进去。
    if (write_off_ > kSegHdrSize && write_off_ + rec_size > segment_capacity_) {
        const uint64_t next = current_seg_.load(std::memory_order_acquire) + 1;
        const Status st = roll_to_locked(next);
        if (!st.ok()) return st;
    }

    std::vector<std::byte> buf(rec_size);
    std::memcpy(buf.data(), &rec.header, sizeof(rec.header));
    if (!rec.body.empty()) {
        std::memcpy(buf.data() + sizeof(rec.header), rec.body.data(),
                    rec.body.size());
    }

    // 崩溃点：写入段文件之前（记录应完全不存在于磁盘）
    FAULT_POINT("wal_before_write");

    if (pending_start_lsn_) {
        const Status st = patch_segment_start_lsn(rec.header.lsn);
        if (!st.ok()) return st;
        pending_start_lsn_ = false;
    }

    // **必须走 io::pwrite，不能用 ::lseek + ::write。**
    // 记录写曾经是 lseek+write，直接落到 CRT 句柄上，于是完全绕过
    // wal_io.h 的断电模拟层：模拟层看不到 WAL 记录的写，断电时也就
    // 无从丢弃它们（::write 之后数据已在 OS 页缓存，_exit 不会丢），
    // 结果是 powercut 测试实际只覆盖了「进程被杀」，而非真实断电，
    // 且 torn-write 注入（需要截断在途写）在段文件上根本无从下手。
    // 段头写与 patch_segment_start_lsn 早已走 io::pwrite，此处在行为上
    // 与它们统一。
    const ssize_t n = io::pwrite(fd_, buf.data(), buf.size(), write_off_);
    if (n < 0 || static_cast<size_t>(n) != buf.size()) {
        return io_err("write record failed", current_path_);
    }

    const uint64_t rec_off = write_off_;
    write_off_ += buf.size();

    // 维护段目录：首/末 LSN 与有效字节数
    const size_t cur = current_index_locked();
    if (cur != kNoSegment) {
        if (segments_[cur].first_lsn == kNullLsn) {
            segments_[cur].first_lsn = rec.header.lsn;
        }
        segments_[cur].last_lsn = rec.header.lsn;
        segments_[cur].valid_bytes = write_off_;
    }
    file_end_lsn_ = rec.header.lsn;

    // 维护稀疏索引：每 kIndexStride 条记录一个 (LSN → 偏移) 检查点
    if (index_.empty() || ++index_count_ >= kIndexStride) {
        index_count_ = 0;
        index_[rec.header.lsn] = rec_off;
    }

    // 崩溃点：已写入但尚未 fsync（torn write，应被恢复截断）
    FAULT_POINT("wal_after_write_before_fsync");
    return Status::Ok();
}

Status SegmentManager::sync() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ < 0) return Status::Err("segment manager not open");
    // 测试注入的**非致命** sync 失败（见 fault_injector.h）：走与真实
    // fsync 失败完全相同的上报路径，但写线程保持存活。
    if (FaultInjector::consume_sync_failure()) {
        return Status::Err("fsync failed (injected): " + current_path_);
    }
    if (io::fsync(fd_) != 0) return io_err("fsync failed", current_path_);
    // 崩溃点：fsync 已完成（提交应被恢复认定）
    FAULT_POINT("wal_after_fsync");
    return Status::Ok();
}

Result<std::vector<WalRecord>> SegmentManager::read_range(Lsn start,
                                                          Lsn end) const {
    std::vector<WalRecord> out;
    const Result<size_t> n =
        read_range_stream(start, end, [&out](const WalRecord& rec) {
            out.push_back(rec);
            return Status::Ok();
        });
    if (!n.ok()) return Result<std::vector<WalRecord>>::Err(n.error());
    return Result<std::vector<WalRecord>>::Ok(std::move(out));
}

Result<size_t> SegmentManager::read_range_stream(
    Lsn start, Lsn end, const RecordSink& sink) const {
    size_t count = 0;
    range_calls_.fetch_add(1, std::memory_order_relaxed);
    if (start >= end) return Result<size_t>::Ok(count);

    // 1. 锁内取段目录快照 + 当前段索引起点，然后释放锁做 I/O
std::vector<SegmentInfo> dir;
    uint64_t start_off = kSegHdrSize;
    uint64_t hist_start_off = kSegHdrSize;
    uint64_t hist_seg_no = kNullLsn;   // hist_start_off 所属的段
    bool have_hist_off = false;
    uint64_t cur_seg_snap = kNullLsn;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        dir = segments_;
        // cur_seg_snap 必须与目录快照在**同一把锁**内取：若在锁外先读，
        // 写线程可能在两步之间滚动段——快照里已有的新当前段会被误判成
        // 历史段（is_last=false），于是它尾部一条尚未写完的记录被当成
        // 「历史段真实损坏」报错。
        cur_seg_snap = current_seg_.load(std::memory_order_acquire);
        const size_t cur = current_index_locked();
        if (cur != kNoSegment) {
            auto it = index_.upper_bound(start);
            if (it != index_.begin()) {
                --it;
                start_off = std::max<uint64_t>(it->second, kSegHdrSize);
            }
        }
// 历史段：定位到覆盖 [start, end) 的第一段，查它的边车索引。
    // 取不到（无边车 / 损坏 / 版本不符）就保持段首，即回退全扫——
    // 索引是缓存，它的问题绝不能变成读错误。
    //
    // 关键：hist_start_off 只属于**那一段**。跨段范围读时，后续段必须从各自
    // 的段首开始——把某一段的偏移套用到别的段文件上，会 seek 到记录中间，
    // 报出「record magic mismatch」这种看似数据损坏实为用错索引的错误。
    for (const SegmentInfo& info : dir) {
            if (info.last_lsn != kNullLsn && info.last_lsn < start) continue;
            if (info.first_lsn != kNullLsn && info.first_lsn >= end) break;
            if (info.first_lsn == kNullLsn && info.last_lsn == kNullLsn) continue;
            if (info.seg_no == cur_seg_snap) break;
            const auto* hi = hist_index_locked(info.seg_no);
            if (hi != nullptr && !hi->first.empty()) {
                uint64_t off = kSegHdrSize;
                if (seg_index_seek(hi->first, start, &off)) {
                    // 夹到 [段首, valid_bytes)。索引若过期（例如 truncate
                    // 之后），偏移可能指向已删除的区域；夹住即可彻底消除
                    // 这个风险，而不必去校验每条索引项。
                    hist_start_off = std::min(
                        std::max<uint64_t>(off, kSegHdrSize), info.valid_bytes);
                    hist_seg_no = info.seg_no;
                    have_hist_off = true;
                }
            }
            break;   // 只需第一段：它从 start 之后一直扫到底，会跨过后续段
        }
    }
    if (dir.empty()) {
        return Result<size_t>::Err(
            "empty segment directory; call open() first");
    }

// 2. 遍历与 [start, end) 相交的段。段目录按 seg_no 升序且 LSN 范围单调
    //    不交叠，故 last_lsn < start 的段可跳过，first_lsn >= end 可退出。
    for (const SegmentInfo& info : dir) {
        if (info.last_lsn != kNullLsn && info.last_lsn < start) continue;
        if (info.first_lsn != kNullLsn && info.first_lsn >= end) break;
        if (info.first_lsn == kNullLsn && info.last_lsn == kNullLsn) continue;

        const std::string path = dir_ + "/" + segment_filename(info.seg_no);
        const int rfd = io::open_rd(path.c_str());
        if (rfd < 0) {
            // 段丢失是真实的数据缺失，绝不静默跳过（否则恢复拿到残缺日志）
            return Result<size_t>::Err("segment missing: " + path);
        }
        // RAII 关闭：本函数有 6 条中途 return（truncated / magic / CRC ...），
        // 旧实现每条都直接 return，漏关 rfd。恢复反复读同一批段会耗尽句柄，
        // Windows 上残留句柄还会挡住保留策略的删除。
        struct FdGuard {
            int fd;
            ~FdGuard() { if (fd >= 0) io::close(fd); }
        } fd_guard{rfd};
        const uint64_t fsize = static_cast<uint64_t>(io::file_size(rfd));

        const bool is_last = (info.seg_no == cur_seg_snap);
        // 历史段的读取边界是**目录/清单声明的 valid_bytes**，不是文件大小。
        // 两者会分开：文件被外部截短（拷贝不全、fsck 修复、误 truncate）时
        // fsize 更小；被外部追加时 fsize 更大。拿 fsize 当边界，会把这两种
        // 外部故障报成「记录被撕裂 / magic 不符」——看起来像引擎缺陷，实际
        // 是边界取错了对象。更糟的是它与 open() 的判据分裂：清单路径下
        // open() 只核对清单、不读数据，因此照样接受，等真正读到才炸，
        // 「open 成功就必须能读出来」这条不变量就被破坏（roadmap 4.2 的
        // fuzz 违例正是这个形态：open OK + record truncated / magic mismatch）。
        // 当前段例外：它的尾部允许 torn write，且 roll 时已按扫描结果
        // truncate 过，两者本来就相等——用 fsize 保持「合法 torn 尾部」判定。
        // valid_bytes == 0 表示条目还没被填充（只有 open() 给当前段放的占位
        // 条目会这样），此时退回 fsize —— 把 0 当「空段」会读不到任何记录。
        const uint64_t limit =
            (is_last || info.valid_bytes == 0)
                ? fsize
                : std::min(fsize, info.valid_bytes);
        // 历史段用边车索引前移起点。安全性论证：索引项记录的是「某条记录的
        // 起始偏移，且其 LSN ≤ 目标」，段内 LSN 单调不降，故从该项起扫
        // 不会跳过任何 LSN ≥ start 的记录。循环顶部的 LSN 过滤保证结果集
        // 精确，提前 break 保证不会读到 end 之后。
// 用 have_hist_off 判定，而不是比较偏移大小：索引项指向的**可能就是**
    // 该段第一条记录（偏移恰为 kSegHdrSize）。那是一次正确的 seek，只是恰好
    // 没跳过任何东西，不该记成 miss。
uint64_t off = kSegHdrSize;
    // used_hist_index 记录「这一段是否真的从索引偏移开始读」。统计必须打在
    // 它上面，而不是打在「找到了索引」的位置——否则「算出偏移但没用它」
    // 也会被算作命中，指标就成了自欺。
    bool used_hist_index = false;
    if (is_last) {
        off = start_off;
    } else if (have_hist_off && info.seg_no == hist_seg_no &&
               hist_start_off < limit) {
        off = hist_start_off;
        used_hist_index = true;
    }
    if (used_hist_index) {
        // 索引是缓存，不能拿它赌正确性。索引项记录的是「某条记录的起始
        // 偏移」，但边车可能因外部截断/替换而过期；若那里已不是记录头
        //（magic 不符），直接退回段首全扫，并把这次记为 miss。
        // 旧实现只把偏移夹到 [kSegHdrSize, valid_bytes)，仍可能落在记录中间，
        // 于是把「用错索引」报成「record magic mismatch」——看起来像数据损坏。
        WalRecordHeader probe{};
        preads_.fetch_add(1, std::memory_order_relaxed);
        if (io::pread(rfd, &probe, sizeof(probe), off) !=
                static_cast<ssize_t>(sizeof(probe)) ||
            probe.magic != kRecordMagic) {
            off = kSegHdrSize;
            used_hist_index = false;
        }
    }
    if (used_hist_index) {
        hist_index_hits_.fetch_add(1, std::memory_order_relaxed);
    } else if (!is_last) {
        hist_index_misses_.fetch_add(1, std::memory_order_relaxed);
    }

        // 只有**当前段**的尾部才允许出现 torn write（崩溃于 write 中途）。
        // 历史段已关闭并 fsync，其任何一条记录读不出来都是真实损坏，
        // 必须报错——否则恢复逻辑会拿到残缺日志而毫无察觉。
        // 这条检查在清单路径下尤其关键：open() 不再扫描历史段，
        // 损坏只有在这里才可能被发现。
        //
        // 记录读走 RecordReader：顺序缓冲把「头 + 体两次 pread」压成
        // 「每 32 KiB 一次」，判据（读不全 = torn tail / 损坏）一字未改。
        RecordReader reader(rfd, fsize, buffered_reads_, &preads_, &bytes_read_);
        while (off + sizeof(WalRecordHeader) <= limit) {
            WalRecordHeader rh{};
            if (!reader.read(off, &rh, sizeof(rh))) {
                if (is_last) break;  // 尾部头不完整 → 合法 torn write
                return Result<size_t>::Err(
                    io_err_str("record header truncated", path));
            }
            if (rh.magic != kRecordMagic) {
                if (is_last && off + sizeof(WalRecordHeader) >= limit) break;
                return Result<size_t>::Err(
                    io_err_str("record magic mismatch at offset " +
                                   offset_str(off),
                               path));
            }
            const uint64_t total = sizeof(WalRecordHeader) + rh.length;
            if (off + total > limit) {
                if (is_last) break;  // 尾部记录不完整 → 合法 torn write
                return Result<size_t>::Err(
                    io_err_str("record truncated at offset " + offset_str(off),
                               path));
            }

            WalRecord rec;
            rec.header = rh;
            rec.body.resize(rh.length);
            if (rh.length > 0) {
                if (!reader.read(off + sizeof(WalRecordHeader),
                                 rec.body.data(), rh.length)) {
                    if (is_last) break;
                    return Result<size_t>::Err(
                        io_err_str("record body truncated at offset " +
                                       offset_str(off),
                                   path));
                }
            }
            if (!verify_record(rec.header,
                               rec.body.empty() ? nullptr : rec.body.data())) {
                if (is_last && off + total >= limit) break;  // 合法 torn write
                return Result<size_t>::Err(
                    io_err_str("CRC mismatch at offset " + offset_str(off) +
                                   " (lsn=" + std::to_string(rh.lsn) + ")",
                               path));
            }

            // 索引起点可能落在 start 之前，但至多偏差 kIndexStride 条，
            // 循环顶部的 LSN 过滤保证结果集精确
            if (rec.header.lsn >= start && rec.header.lsn < end) {
                const Status sink_st = sink(rec);
                if (!sink_st.ok()) return Result<size_t>::Err(sink_st.error());
                ++count;
            }
            if (rec.header.lsn >= end) break;  // 文件内 LSN 有序，可提前退出
            off += total;
        }
        io::close(rfd);
        fd_guard.fd = -1;   // 正常路径显式关闭，避免重复 close
    }
    records_delivered_.fetch_add(count, std::memory_order_relaxed);
    return Result<size_t>::Ok(count);
}

// 把当前段的内存索引写成边车。调用方须持有 mutex_。
// 段滚动 / 关闭前调用：滚动后旧段的索引必须落盘，否则下次 open 读历史段
// 只能从段首扫。
void SegmentManager::persist_current_index_locked() {
    if (fd_ < 0) return;
    const uint64_t seg = current_seg_.load(std::memory_order_acquire);
    SegIndexEntries entries;
    entries.reserve(index_.size());
    for (const auto& kv : index_) entries.emplace_back(kv.first, kv.second);
    if (entries.empty()) return;
    std::string err;
    // 失败只影响性能（回退全扫），不影响正确性，故不向上报错
    (void)seg_index_write(dir_ + "/" + seg_index_filename(seg), seg, entries,
                          static_cast<uint32_t>(kIndexStride), &err);
    hist_index_.erase(seg);   // 边车已是权威，清掉内存里的旧副本
}

void SegmentManager::persist_all_indexes_locked(
    const std::map<uint64_t, SegIndexEntries>& by_seg) {
    for (const auto& kv : by_seg) {
        if (kv.second.empty()) continue;
        std::string err;
        (void)seg_index_write(dir_ + "/" + seg_index_filename(kv.first),
                              kv.first, kv.second,
                              static_cast<uint32_t>(kIndexStride), &err);
    }
}

const std::pair<SegIndexEntries, uint32_t>*
SegmentManager::hist_index_locked(uint64_t seg_no) const {
    auto it = hist_index_.find(seg_no);
    if (it != hist_index_.end()) return &it->second;

    SegIndexEntries entries;
    uint32_t stride = 0;
    std::string err;
    if (!seg_index_read(dir_ + "/" + seg_index_filename(seg_no), seg_no,
                        &entries, &stride, &err)) {
        // 无索引 / 损坏 / 版本不符 → 回退全段扫描。这是缓存，不报错。
        // 记一个空条目，避免同一段每次读都重试读文件。
        hist_index_[seg_no] = {SegIndexEntries{}, 0};
        return nullptr;
    }
    auto res = hist_index_.emplace(
        seg_no, std::make_pair(std::move(entries), stride));
    return &res.first->second;
}

void SegmentManager::reindex_current() {
    file_end_lsn_ = kNullLsn;
    index_.clear();
    index_count_ = 0;
    const uint64_t fsize = static_cast<uint64_t>(io::file_size(fd_));
    uint64_t off = kSegHdrSize;
    uint64_t n = 0;
    Lsn first = kNullLsn;
    while (off + sizeof(WalRecordHeader) <= fsize) {
        WalRecordHeader rh{};
        if (io::pread(fd_, &rh, sizeof(rh), off) != sizeof(rh)) break;
        if (rh.magic != kRecordMagic) break;
        const uint64_t total = sizeof(WalRecordHeader) + rh.length;
        if (off + total > fsize) break;
        if (n++ % kIndexStride == 0) index_[rh.lsn] = off;
        if (first == kNullLsn) first = rh.lsn;
        file_end_lsn_ = rh.lsn;
        off += total;
    }
const size_t idx = current_index_locked();
    if (idx != kNoSegment) {
        segments_[idx].first_lsn = first;
        segments_[idx].last_lsn = file_end_lsn_;
        segments_[idx].valid_bytes = fsize;
        // 截断可能把当前段**清空**（截断点正好是当前段的第一条记录）。
        // 上面只扫了当前段，扫不到记录 ⇒ file_end_lsn_ 停在 kNullLsn。
        // 它不能代表「日志的末尾」——最新记录在上一段里。若让它停在 0，
        // 上层会据此重置 LSN 分配器，下一条记录拿到 LSN 1，与上一段仍存活的
        // 记录撞号，并在日志中间留下永远补不上的空洞。
        if (file_end_lsn_ == kNullLsn && idx > 0) {
            file_end_lsn_ = segments_[idx - 1].last_lsn;
            segments_[idx].last_lsn = file_end_lsn_;
        }
    }
}

Result<size_t> SegmentManager::discard_before(Lsn lsn) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ < 0) return Result<size_t>::Err("segment manager not open");
    if (segments_.empty()) return Result<size_t>::Ok(0);

    // 找出「最后一个可安全删除的段」：其 last_lsn 必须 < lsn。
    // 空段（last_lsn == kNullLsn）没有数据，可一并删除。
    //
    // 绝不能删当前段：它是唯一的写入目标，且 delete 会失败（Windows 上
    // 文件被占用时删不掉）。
    const uint64_t cur_seg = current_seg_.load(std::memory_order_acquire);
    size_t keep_from = 0;
    while (keep_from < segments_.size()) {
        const SegmentInfo& s = segments_[keep_from];
        if (s.seg_no == cur_seg) break;
        if (s.last_lsn != kNullLsn && s.last_lsn >= lsn) break;
        ++keep_from;
    }
    if (keep_from == 0) return Result<size_t>::Ok(0);

    // **先重写清单，再动任何文件。** 清单描述裁剪后的目标状态；写失败时
    // 必须原样返回：fd 仍打开、segments_ 未裁剪、文件未删除。旧实现是
    // 「先关 fd、裁目录、调 void rewrite_manifest_locked()（失败只置
    // manifest_broken_）、再删文件」——清单写失败后照样删段，磁盘上就留下
    // 「清单还列着已删段」或「清单缺段」的不一致，下次 open 拒绝启动。
    const Status mw = write_manifest_entries_locked(manifest_entries_range(
        segments_, keep_from, segments_.size() - keep_from));
    if (!mw.ok()) {
        return Result<size_t>::Err(mw.error());
    }

    // 关闭 fd：待删的段里可能包含当前段之外、仍被清单引用的文件。
    // 关掉之后删除才不会被占用句柄挡住（Windows）。
    io::fsync(fd_);
    io::close(fd_);
    fd_ = -1;

    // 待删段的段号先取出来：目录马上要裁剪。
    std::vector<uint64_t> doomed;
    for (size_t i = 0; i < keep_from; ++i) {
        doomed.push_back(segments_[i].seg_no);
    }
    // 段目录先在内存中裁剪。注意：裁剪后段号**不连续**（起点不再是 0）。
    segments_.erase(segments_.begin(),
                    segments_.begin() + static_cast<std::ptrdiff_t>(keep_from));

    // **清单已先于本步重写完毕**（见上，失败会直接返回，什么都没删）。
    // 任何崩溃点的清单都只覆盖保留段：崩溃只会让没删完的头部段「复活」
    //（回收少做一点），绝不会让下次 open 拒绝启动。

    for (const uint64_t seg : doomed) {
        // 目录项操作统一走 io::remove_file（可被断电模拟层观测/回退，
        // 见 roadmap 1.2）：段文件「删了但没持久」是真实故障形态，
        // 恢复必须能容忍它复活。
        std::string rerr;
        if (io::remove_file((dir_ + "/" + segment_filename(seg)).c_str(),
                            &rerr) != 0) {
            // 段文件删不掉（例如仍被外部进程打开）必须报错。
            // 静默跳过会让「目录里少了文件但清单还记着」，下次 open
            // 就会因「清单说有、文件没有」而拒绝启动。
            return Result<size_t>::Err("remove segment failed: " +
                                       segment_filename(seg) + " (" + rerr +
                                       ")");
        }
        // 边车索引必须与段文件同生共死
        seg_index_remove(dir_ + "/" + seg_index_filename(seg));
        hist_index_.erase(seg);
    }

    // 重新定位写位置：最老的那段现在可能是新段 0，也可能仍不是当前段。
    const uint64_t new_cur = segments_.back().seg_no;
    const Status st = roll_to_locked(new_cur);
    if (!st.ok()) return Result<size_t>::Err(st.error());
    // （清单已在删除文件之前重写完毕；roll_to_locked 此时不再追加条目。）

    // 删除是目录项变更：不刷目录的话，崩溃后可能看到「清单已不含这些段，
    // 但文件仍在」——那只是回收少做一点（安全）；反过来若目录项的删除
    // 先于清单持久化被观察到，就会看到「清单还有、文件已没」，下次 open
    // 拒绝启动。故删除完成后必须刷一次目录。
    if (!doomed.empty()) {
        std::string derr;
        const io::DirSyncResult ds = io::fsync_dir(dir_, &derr);
        if (ds == io::DirSyncResult::kFailed) {
            return Result<size_t>::Err(
                "directory fsync failed after discarding segments: " + derr);
        }
    }

    return Result<size_t>::Ok(keep_from);
}

Status SegmentManager::truncate(Lsn lsn) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ < 0) return Status::Err("segment manager not open");
    if (segments_.empty()) return Status::Err("no segments");
    // kNullLsn == 0：截断语义是「移除所有 lsn >= 给定值」，0 会删掉整份
    // WAL（含唯一可用的检查点）。这是已运行证实的清库路径，必须在**最低层**
    // 拒绝——WalEngine::truncate 的守卫只是第一道防线，本层是真正的兜底，
    // 任何绕过门面直接使用 SegmentManager 的调用方（retention / shipper /
    // 管理工具）同样受保护。checkpoint.cpp 里「SegmentManager::truncate 会
    // 显式拒绝 kNullLsn」的注释指的就是这里。
    if (lsn == kNullLsn) {
        return Status::Err(
            "truncate: refusing kNullLsn/0 — it would erase the entire WAL "
            "(including the checkpoint). Pass a real truncate watermark.");
    }

    // 1. 找出第一个「末条 LSN >= 截断点」的段 —— 它是**边界段**，
    //    自身保留（只截尾部），其后所有整段都要删除。
    size_t boundary = segments_.size();
    for (size_t i = 0; i < segments_.size(); ++i) {
        if (segments_[i].last_lsn != kNullLsn &&
            segments_[i].last_lsn >= lsn) {
            boundary = i;
            break;
        }
    }
    if (boundary == segments_.size()) {
        return Status::Ok();  // 截断点在所有数据之后：无事可做
    }
    const uint64_t keep_seg = segments_[boundary].seg_no;

    // **先重写清单（目标状态：只保留 [0, boundary]），失败则原样返回。**
    // 此后任何崩溃点，磁盘上的清单都不会引用即将被删的段；反过来（旧实现：
    // 先裁内存目录、再调 void 重写、失败只置标志、然后照样删文件）会留下
    // 「清单列着已删段」→ 下次 open 报「清单说有、文件不在」而拒绝启动。
    // 清单只列已关闭段，所以保留 boundary+1 段时写前 boundary 条。
    const Status mw = write_manifest_entries_locked(
        manifest_entries_range(segments_, 0, boundary + 1));
    if (!mw.ok()) return mw;

    // 2. 关闭当前 fd。边界段可能不是当前段——截断点落在历史段时，
    //    当前段整段都在删除范围内，必须连它的文件一起删。
    if (fd_ >= 0) {
        io::fsync(fd_);
        io::close(fd_);
        fd_ = -1;
    }

    // 待删段的段号先取出来：目录马上要裁剪，循环里不能再引用 segments_。
    std::vector<uint64_t> doomed;
    for (size_t i = boundary + 1; i < segments_.size(); ++i) {
        doomed.push_back(segments_[i].seg_no);
    }
    // 目录先在内存中裁到 [0, boundary]。段号仍连续——这正是「保留边界段而非
    // 当前段」的原因：保留当前段会在它与边界段之间留下无法填补的段号缺口。
    segments_.resize(boundary + 1);

    // **清单已先于删文件重写**（见上方，失败直接返回、未动任何状态）。
    // 崩溃只会让删不完的尾部段「复活」（截断丢失，与 FAULT_POINT 之前的
    // 语义一致），绝不会让 WAL 打不开。

    for (const uint64_t seg : doomed) {
        // 同 discard_before：目录项删除必须经过模拟层（roadmap 1.2）。
        std::string rerr;
        const int rr =
            io::remove_file((dir_ + "/" + segment_filename(seg)).c_str(), &rerr);
        // 边车索引必须与段文件同生共死：段没了索引留着，会让 read_range
        // 以为还有历史段可读（实际是段缺失报错），或读到已删除的偏移。
        seg_index_remove(dir_ + "/" + seg_index_filename(seg));
        hist_index_.erase(seg);
        if (rr != 0) {
            return Status::Err("remove segment failed: " +
                               segment_filename(seg) + " (" + rerr + ")");
        }
    }

    // 3. 打开边界段作为新的当前段
    current_path_ = dir_ + "/" + segment_filename(keep_seg);
    fd_ = io::open_rw(current_path_.c_str());
    if (fd_ < 0) return io_err("open failed", current_path_);
    current_seg_.store(keep_seg, std::memory_order_release);

    const ScanResult scan = scan_segment(current_path_, keep_seg);
    if (!scan.error.empty()) return Status::Err(scan.error);
    // pending_start_lsn_ 是「当前段还没有首条记录」的标记，必须跟新当前段
    // 的实际状态走。truncate 换了当前段却不重置的话，上一段遗留的 true 会让
    // 下一条 append 把边界段的段头 start_lsn 覆盖成日志中间的 LSN。
    pending_start_lsn_ = (scan.first_lsn == kNullLsn);

    // 4. 定位 lsn 边界并截断
    uint64_t cut = scan.valid_bytes;
    uint64_t off = kSegHdrSize;
    while (off + sizeof(WalRecordHeader) <= scan.valid_bytes) {
        WalRecordHeader rh{};
        if (io::pread(fd_, &rh, sizeof(rh), off) != sizeof(rh)) break;
        if (rh.magic != kRecordMagic) break;
        const uint64_t total = sizeof(WalRecordHeader) + rh.length;
        if (off + total > scan.valid_bytes) break;
        if (rh.lsn >= lsn) {
            cut = off;
            break;
        }
        off += total;
    }
if (io::truncate(fd_, cut) != 0) {
        return io_err("ftruncate failed", current_path_);
    }
    // 截断必须落盘：否则崩溃后文件尾又「长回来」。截断本身是元数据操作，
    // 只改 inode 不回写数据页；不 fsync 的话，已经承诺删除的记录在下次
    // open 时仍可能被读到（且与内存里的 file_end_lsn_ 不一致）。
    if (io::fsync(fd_) != 0) {
        return io_err("fsync after truncate failed", current_path_);
    }
    // 边界段的边车索引已随尾部截断而失效（它指向被删掉的偏移）。
    // 必须删除：留着它会让下一次 read_range seek 到不存在的区域。
    // 代价只是该段下次读时退化为从段首扫。
    seg_index_remove(dir_ + "/" + seg_index_filename(keep_seg));
    hist_index_.erase(keep_seg);
    write_off_ = cut;
    // file_end_lsn_ 必须同步回退：否则 recover() 会用陈旧的末尾 LSN 重置
    // LSN 分配器，导致已截断的 LSN 被重新分配（文件内出现重复 LSN）
    reindex_current();
    // 删除/截断都是目录项或 inode 变更：文件 fsync 已经保证边界段的新长度
    // 落盘，这里再刷目录，让「尾部段已删除」这一事实也持久化。若不刷，
    // 崩溃后可能看到清单已裁剪、尾部段文件仍在（安全，回收少做一点），
    // 或者在极端实现里看到相反顺序（致命）。Windows 上为 kUnsupported。
    if (!doomed.empty()) {
        std::string derr;
        const io::DirSyncResult ds = io::fsync_dir(dir_, &derr);
        if (ds == io::DirSyncResult::kFailed) {
            return Status::Err("directory fsync failed after truncate: " + derr);
        }
    }
    // （清单已在删除文件之前重写，见上方 rewrite_manifest_locked 的说明。）
    // 崩溃点：截断已落盘（恢复应反映截断后的状态）
    FAULT_POINT("wal_after_truncate");
    return Status::Ok();
}
}  // namespace wal
