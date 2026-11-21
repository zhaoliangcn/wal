// buffer_pool.cpp —— 最小页缓存实现
#include "wal/buffer_pool.h"

#include <algorithm>
#include <cstring>
#include <filesystem>

#include "wal/crc32c.h"
#include "wal/wal_io.h"

namespace fs = std::filesystem;

namespace wal {

namespace {

std::vector<std::byte> zero_page() {
    return std::vector<std::byte>(kPageSize, std::byte{0});
}

// 页尾块 CRC：覆盖页数据，标准 CRC-32C（与 format.cpp 的记录口径一致：
// 原始状态 0xFFFFFFFF 起步、续算、最后统一取反一次）。
uint32_t page_trailer_crc(const std::byte* data) {
    return crc32c_extend(0xFFFFFFFFu, data, kPageSize) ^ 0xFFFFFFFFu;
}

// 页文件所在目录（供目录项 fsync 用）。字符串切分而不是 path::parent_path：
// 后者在 Windows 上给出反斜杠形式，与断电模型按 '/' 记的键对不上。
std::string parent_dir(const std::string& path) {
    const size_t pos = path.find_last_of("/\\");
    return pos == std::string::npos ? std::string(".") : path.substr(0, pos);
}

uint32_t crc_of(const void* p, size_t n) {
    return crc32c_extend(0xFFFFFFFFu, p, n) ^ 0xFFFFFFFFu;
}

bool all_zero(const std::byte* p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (p[i] != std::byte{0}) return false;
    }
    return true;
}

// 环境开关（诊断用）。Windows 上 std::getenv 会触发 MSVC 的弃用告警，
// 与 wal_io.h 的 read_trace_env 用同一套写法。
bool env_set(const char* name) {
#if defined(_WIN32)
    char buf[8];
    size_t sz = 0;
    return getenv_s(&sz, buf, sizeof(buf), name) == 0 && sz > 0;
#else
    return std::getenv(name) != nullptr;
#endif
}

// 一块完整的页槽：页数据 + 尾块。
std::vector<std::byte> make_page_slot(const std::byte* data) {
    PageTrailer tr;
    tr.magic = kPageTrailerMagic;
    tr.crc32c = page_trailer_crc(data);
    tr.reserved = 0;
    std::vector<std::byte> slot(kPageSlotSize);
    std::memcpy(slot.data(), data, kPageSize);
    std::memcpy(slot.data() + kPageSize, &tr, sizeof(tr));
    return slot;
}

}  // namespace

// ---------------------------------------------------------------- FilePageStore

FilePageStore::FilePageStore(std::string path) : path_(std::move(path)) {
    std::error_code ec;
    const fs::path p(path_);
    if (p.has_parent_path()) {
        fs::create_directories(p.parent_path(), ec);
    }
    doublewrite_ = !env_set("WAL_NO_DOUBLEWRITE");
    created_ = !io::exists_raw(path_.c_str());
    fd_ = io::open_rw(path_.c_str());
    if (fd_ < 0) {
        init_error_ = "page store not open: " + path_;
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    init_or_verify_locked();
    if (init_error_.empty() && doublewrite_) sweep_dwb_slots_locked();
}

FilePageStore::~FilePageStore() {
    if (fd_ >= 0) io::close(fd_);
}

void FilePageStore::init_or_verify_locked() {
    std::vector<std::byte> blk(kPageFileHeaderSize, std::byte{0});
    const ssize_t n = io::pread(fd_, blk.data(), blk.size(), 0);
    if (n < 0) {
        init_error_ = "page file header read failed: " + path_;
        return;
    }

    PageFileHeader hdr{};
    if (n >= static_cast<ssize_t>(sizeof(hdr))) {
        std::memcpy(&hdr, blk.data(), sizeof(hdr));
    }

    if (n >= static_cast<ssize_t>(sizeof(hdr)) && hdr.magic == kPageFileMagic) {
        PageFileHeader probe = hdr;
        probe.crc32c = 0;
        if (crc_of(&probe, sizeof(probe)) != hdr.crc32c) {
            init_error_ = "page file header checksum mismatch (bit rot?): " + path_;
            return;
        }
        if (hdr.version != kPageFileVersion) {
            init_error_ = "page file format v" + std::to_string(hdr.version) +
                          " is not supported (this build speaks v" +
                          std::to_string(kPageFileVersion) + "): " + path_;
            return;
        }
        // 几何必须与编译期常量一致：槽位大小/槽数/基址任一不同，偏移就会
        // 全部错位。宁可显式拒绝，也不能按错误的布局去读页。
        if (hdr.page_size != kPageSize || hdr.slot_size != kPageSlotSize ||
            hdr.dwb_slots != kDwbSlots ||
            hdr.dwb_slot_size != kDwbSlotSize || hdr.dwb_base != kPageDwbBase ||
            hdr.data_base != kPageDataBase) {
            init_error_ = "page file geometry does not match this build: " + path_;
            return;
        }
        return;
    }

    // 没有可识别的头部。只有**全零**才允许按新文件初始化：全零意味着这个
    // 文件从未有过任何持久内容（新建后未及 fsync 就断电，或稀疏文件的洞）。
    bool zero = n == 0 || all_zero(blk.data(), blk.size());
    if (!zero) {
        init_error_ =
            "unrecognized page file: no v3 header and the first block is not "
            "zero. Files created before the doublewrite layout (format v2) "
            "cannot be read by this build — there is no migration path "
            "(静默按新布局解读会把每一页都读错位置): " +
            path_;
        return;
    }

    PageFileHeader h{};
    h.magic = kPageFileMagic;
    h.version = kPageFileVersion;
    h.flags = 1;   // 布局含 doublewrite 区
    h.page_size = kPageSize;
    h.slot_size = kPageSlotSize;
    h.dwb_slots = kDwbSlots;
    h.dwb_slot_size = kDwbSlotSize;
    h.dwb_base = kPageDwbBase;
    h.data_base = kPageDataBase;
    h.crc32c = 0;
    h.crc32c = crc_of(&h, sizeof(h));
    std::memcpy(blk.data(), &h, sizeof(h));   // 其余字节保持全零

    if (io::pwrite(fd_, blk.data(), blk.size(), 0) !=
        static_cast<ssize_t>(blk.size())) {
        init_error_ = "page file header write failed: " + path_;
        return;
    }
    // 头部必须先于任何页槽持久：页槽的偏移由头部声明的几何决定，头部丢了
    // 就等于整个文件不可解读。构造期就地 fsync 一次（每进程一次）。
    if (io::fsync(fd_) != 0) {
        init_error_ = "page file header fsync failed: " + path_;
        return;
    }
    created_ = true;   // 名字可能刚出现，仍需刷目录项
}

void FilePageStore::sweep_dwb_slots_locked() {
    std::vector<std::byte> slot(kDwbSlotSize);
    bool found = false;
    for (uint32_t i = 0; i < kDwbSlots; ++i) {
        const uint64_t base = kPageDwbBase +
                              static_cast<uint64_t>(i) * kDwbSlotSize;
        DwbSlotTrailer tr;
        if (io::pread(fd_, &tr, sizeof(tr), base + kPageSize) !=
            static_cast<ssize_t>(sizeof(tr))) {
            continue;   // 这个槽还没被分配（文件还没这么长）
        }
        if (tr.magic != kDwbSlotMagic) continue;
        found = true;
        if (io::pread(fd_, slot.data(), slot.size(), base) !=
            static_cast<ssize_t>(slot.size())) {
            continue;
        }
        // 槽自己的 CRC 不过 = 这块镜像本身被撕裂了：不能用（用了就是把
        // 半新半旧的字节写进原位），但照样要作废，免得下次开机再试一遍。
        if (page_trailer_crc(slot.data()) != tr.crc32c) continue;
        if (write_page_slot_locked(static_cast<PageId>(tr.page_id),
                                   slot.data())
                .ok()) {
            ++repaired_;
        }
    }
    if (!found) return;
    // 全部作废并落盘：此后任何一次读都不会再看到这些镜像。
    if (!invalidate_dwb_slots_locked(kDwbSlots).ok()) return;
    io::fsync(fd_);
}

Status FilePageStore::invalidate_dwb_slots_locked(size_t count) {
    const uint32_t zero = 0;
    for (size_t i = 0; i < count; ++i) {
        const uint64_t off = kPageDwbBase +
                             static_cast<uint64_t>(i) * kDwbSlotSize + kPageSize;
        if (io::pwrite(fd_, &zero, sizeof(zero), off) !=
            static_cast<ssize_t>(sizeof(zero))) {
            return Status::Err("doublewrite invalidation failed at slot " +
                               std::to_string(i) + ": " + path_);
        }
    }
    return Status::Ok();
}

Status FilePageStore::read(PageId id, std::vector<std::byte>& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    out.assign(kPageSize, std::byte{0});
    if (fd_ < 0 || !init_error_.empty()) {
        return Status::Err(init_error_.empty() ? "page store not open: " + path_
                                               : init_error_);
    }

    // 读己之写：本批已登记但还没落盘的页，直接给内存里的那份。旧实现
    // write() 直接 pwrite，读会通过 OS 页缓存看到新内容；改成「sync 才写盘」
    // 之后必须显式补上这一条，否则「写后未 sync 就重读」会拿到旧页。
    for (const PendingPage& p : pending_) {
        if (p.id == id) {
            out = p.data;
            return Status::Ok();
        }
    }

    // **必须读进槽位大小的临时缓冲**：pread 的目标缓冲若只有 kPageSize 而
    // 请求长度是 kPageSlotSize，每次读已有页都会越界写 16 字节——堆被静默
    // 破坏，MSVC Debug CRT 会在之后的 free 处弹断言对话框（表现为测试
    // 「挂死」；cdb 抓到的正是 _CrtDbgReport → MessageBox）。
    std::vector<std::byte> slot(kPageSlotSize);
    const uint64_t off = kPageDataBase + static_cast<uint64_t>(id) * kPageSlotSize;
    const ssize_t n = io::pread(fd_, slot.data(), slot.size(), off);
    if (n < 0) return Status::Err("page read failed at id " + std::to_string(id));
    if (n < static_cast<ssize_t>(slot.size())) {
        // 文件尚不存在这一页（尾部短读）。保持零页即可：新页天然无内容，
        // 不算错误——尾部短读只可能是「槽位从未被完整写过」的新页。
        return Status::Ok();
    }

    PageTrailer tr;
    std::memcpy(&tr, slot.data() + kPageSize, sizeof(tr));
    if (tr.magic == kPageTrailerMagic &&
        page_trailer_crc(slot.data()) == tr.crc32c) {
        std::memcpy(out.data(), slot.data(), kPageSize);   // 剥掉尾块
        return Status::Ok();
    }
    // **全零槽位是「从未写过的页」，不是损坏**：pwrite 会把文件稀疏地
    // 扩展到所写槽位的末尾，中间从未写过的槽位读出来就是全零（短读判定
    // 只对文件尾有效，覆盖不了这种文件内部的洞）。真实写过的页尾块必然
    // 带非零 magic，所以「整个槽位全零」可以安全地按新页处理。撕裂写的
    // 残留不会是全零——它至少带着被写了一半的页数据。
    if (all_zero(slot.data(), slot.size())) return Status::Ok();

    // 兜底：打开时的扫描已把上一进程的撕裂页修好，走到这里说明是**本进程
    // 运行期**出现的损坏（pwrite 中途 I/O 失败等）。staging 里有完整镜像
    // 就修，没有就显式报错。
    if (repair_from_dwb_locked(id, out)) {
        ++repaired_;
        return Status::Ok();
    }
    return Status::Err(
        "page " + std::to_string(id) +
        " is corrupt: trailer " +
        (tr.magic == kPageTrailerMagic ? "checksum" : "magic") +
        " mismatch and no valid doublewrite image (torn page or bit rot; "
        "the page image on disk cannot be trusted)");
}

bool FilePageStore::repair_from_dwb_locked(PageId id,
                                           std::vector<std::byte>& out) {
    if (!doublewrite_) return false;

    std::vector<std::byte> slot(kDwbSlotSize);
    for (uint32_t i = 0; i < kDwbSlots; ++i) {
        const uint64_t base = kPageDwbBase +
                              static_cast<uint64_t>(i) * kDwbSlotSize;
        if (io::pread(fd_, slot.data(), slot.size(), base) !=
            static_cast<ssize_t>(slot.size())) {
            continue;   // 槽未分配（文件还没这么长）
        }
        DwbSlotTrailer tr;
        std::memcpy(&tr, slot.data() + kPageSize, sizeof(tr));
        if (tr.magic != kDwbSlotMagic || tr.page_id != id) continue;
        if (page_trailer_crc(slot.data()) != tr.crc32c) continue;   // 槽自己撕裂
        if (!write_page_slot_locked(id, slot.data()).ok()) {
            return false;   // 修不好就报错，绝不假装成功
        }
        // 修复的持久化：pending_ 非空时不 fsync——那会把未完成的写页批次
        // 一起刷下去，破坏「staging 先于原位」的顺序（不变量 1）。无 pending
        // 时（恢复读页的常态）修复立刻持久；否则留给下一次 sync()。
        if (pending_.empty()) io::fsync(fd_);
        out.assign(slot.begin(), slot.begin() + kPageSize);
        return true;
    }
    return false;
}

Status FilePageStore::write_page_slot_locked(PageId id, const std::byte* data) {
    const std::vector<std::byte> slot = make_page_slot(data);
    const uint64_t off = kPageDataBase + static_cast<uint64_t>(id) * kPageSlotSize;
    if (io::pwrite(fd_, slot.data(), slot.size(), off) !=
        static_cast<ssize_t>(slot.size())) {
        return Status::Err("page write failed at id " + std::to_string(id));
    }
    return Status::Ok();
}

Status FilePageStore::write_dwb_slot_locked(uint32_t slot, PageId id,
                                            const std::byte* data) {
    DwbSlotTrailer tr;
    tr.magic = kDwbSlotMagic;
    tr.crc32c = page_trailer_crc(data);
    tr.page_id = id;
    tr.reserved0 = 0;
    tr.reserved1 = 0;

    std::vector<std::byte> buf(kDwbSlotSize);
    std::memcpy(buf.data(), data, kPageSize);
    std::memcpy(buf.data() + kPageSize, &tr, sizeof(tr));

    const uint64_t off = kPageDwbBase +
                         static_cast<uint64_t>(slot) * kDwbSlotSize;
    if (io::pwrite(fd_, buf.data(), buf.size(), off) !=
        static_cast<ssize_t>(buf.size())) {
        return Status::Err("doublewrite staging write failed for page " +
                           std::to_string(id));
    }
    return Status::Ok();
}

Status FilePageStore::write(PageId id, const std::vector<std::byte>& data) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ < 0 || !init_error_.empty()) {
        return Status::Err(init_error_.empty() ? "page store not open: " + path_
                                               : init_error_);
    }
    if (data.size() != kPageSize) {
        return Status::Err("page write: size " +
                           std::to_string(data.size()) +
                           " != kPageSize (page " + std::to_string(id) + ")");
    }
    // 只登记，写盘留给 sync()：doublewrite 要求「整批 staging 落盘 → 整批
    // 原位写」，散的 write 无法保证这个顺序。同一页重复登记时保留最后一份
    // （BufferPool 每页每轮只写一次；重复登记会白占 staging 槽）。
    for (auto& p : pending_) {
        if (p.id == id) {
            p.data = data;
            return Status::Ok();
        }
    }
    pending_.push_back(PendingPage{id, data});
    return Status::Ok();
}

Status FilePageStore::sync() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ < 0 || !init_error_.empty()) {
        return Status::Err(init_error_.empty() ? "page store not open: " + path_
                                               : init_error_);
    }
    // 新建页文件的**目录项**必须先持久化，再对内容 fsync。
    //
    // fsync(fd) 只保证文件内容落盘，不保证「这个文件名出现在目录里」。
    // 页文件是页面内容的唯一副本，目录项丢失 = 整个页文件消失，而 WAL
    // 完好——此时 redo 只从检查点起重放，检查点之前的页状态永久丢失
    // （而引擎会「成功地」恢复，是静默丢数据）。由 roadmap 1.2 的元数据
    // 丢失注入测出（design-c++17.md §12.5）。
    //
    // kUnsupported（Windows）不报错也不重试：平台做不到，如实降级。
    if (created_ && !dir_synced_) {
        std::string derr;
        const io::DirSyncResult ds = io::fsync_dir(parent_dir(path_), &derr);
        if (ds == io::DirSyncResult::kFailed) {
            return Status::Err("page store directory fsync failed: " + derr);
        }
        dir_synced_ = true;
    }

    if (pending_.empty()) {
        if (io::fsync(fd_) != 0) {
            return Status::Err("page store fsync failed: " + path_);
        }
        return Status::Ok();
    }

    size_t done = 0;
    while (done < pending_.size()) {
        const size_t batch = std::min<size_t>(pending_.size() - done, kDwbSlots);

        if (doublewrite_) {
            // 阶段 1：整批镜像写进 staging（此时**不动**原位页）。
            for (size_t i = 0; i < batch; ++i) {
                const Status st = write_dwb_slot_locked(
                    static_cast<uint32_t>(i), pending_[done + i].id,
                    pending_[done + i].data.data());
                if (!st.ok()) return Status::Err(st.error());
            }
            // 不变量 1：staging 整批落盘之后才允许动原位页。
            if (io::fsync(fd_) != 0) {
                return Status::Err("doublewrite staging fsync failed: " + path_);
            }

            // 阶段 2：原位写 + fsync。这一步被撕裂时，阶段 1 的镜像就是
            // 修复依据——打开页文件时扫到它，覆盖回原位。
            for (size_t i = 0; i < batch; ++i) {
                const Status st = write_page_slot_locked(
                    pending_[done + i].id, pending_[done + i].data.data());
                if (!st.ok()) return Status::Err(st.error());
            }
            if (io::fsync(fd_) != 0) {
                return Status::Err("page store fsync failed: " + path_);
            }

            // 阶段 3：作废本批 staging 并落盘。崩溃在阶段 3 中间只会留下
            // 「等于原位已持久内容」的镜像，再修一次是幂等的（不变量 3）。
            const Status ist = invalidate_dwb_slots_locked(batch);
            if (!ist.ok()) return ist;
            if (io::fsync(fd_) != 0) {
                return Status::Err("doublewrite invalidation fsync failed: " +
                                   path_);
            }
        } else {
            // 诊断路径（WAL_NO_DOUBLEWRITE=1）：直接原位写，用于量化
            // doublewrite 的收益与代价。撕裂不再可修复。
            for (size_t i = 0; i < batch; ++i) {
                const Status st = write_page_slot_locked(
                    pending_[done + i].id, pending_[done + i].data.data());
                if (!st.ok()) return Status::Err(st.error());
            }
            if (io::fsync(fd_) != 0) {
                return Status::Err("page store fsync failed: " + path_);
            }
        }
        done += batch;
    }
    pending_.clear();
    return Status::Ok();
}

uint64_t FilePageStore::repaired_pages() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return repaired_;
}

// ------------------------------------------------------------------ BufferPool

BufferPool::BufferPool(std::unique_ptr<PageStore> store,
                       BufferPoolOptions opts)
    : store_(std::move(store)), opts_(opts) {
    if (opts_.capacity == 0) opts_.capacity = 1;
}

BufferPool::~BufferPool() = default;

bool BufferPool::evict_one_locked() {
    for (auto it = pages_.begin(); it != pages_.end(); ++it) {
        if (it->second->pin_count == 0 && !it->second->dirty) {
            pages_.erase(it);
            return true;
        }
    }
    return false;
}

Result<Page*> BufferPool::acquire_locked(PageId id) {
    auto it = pages_.find(id);
    if (it != pages_.end()) return Result<Page*>::Ok(it->second.get());

    // 容量不足：反复驱逐干净的未 pin 页。
    // 只驱逐干净的——驱逐脏页等于丢数据；驱逐 pin 住的页等于破坏调用方
    // 持有的指针。都不做，宁可返回错误。
    while (pages_.size() >= opts_.capacity) {
        if (!evict_one_locked()) {
            return Result<Page*>::Err(
                "buffer pool exhausted: all " + std::to_string(pages_.size()) +
                " frames are pinned or dirty (capacity=" +
                std::to_string(opts_.capacity) + ")");
        }
    }

    auto page = std::unique_ptr<Page>(new Page());
    page->id = id;
    page->data = zero_page();
    const Status st = store_->read(id, page->data);
    if (!st.ok()) return Result<Page*>::Err(st.error());
    // page_lsn 不持久化（见 PageTrailer 的说明）：载入页一律从 kNullLsn
    // 起步，redo 的幂等性由「从 redo_start 升序盲重放 + 等长更新」保证。

    Page* raw = page.get();
    pages_[id] = std::move(page);
    return Result<Page*>::Ok(raw);
}

Result<Page*> BufferPool::fetch_page(PageId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    Result<Page*> got = acquire_locked(id);
    if (!got.ok()) return got;
    ++got.value()->pin_count;
    return got;
}

void BufferPool::mark_dirty_locked(Page& p, Lsn lsn) {
    if (!p.dirty) {
        // 干净 → 脏：此刻捕获 rec_LSN。必须是**第一次**变脏时的 LSN，
        // 若等到刷盘前才捕获，DPT 会漏掉本页，恢复将跳过它。
        if (p.rec_lsn == kNullLsn) p.rec_lsn = lsn;
        p.dirty = true;
    }
    // page_lsn 取单调最大值：同一页可能被多条记录更新
    if (lsn > p.page_lsn) p.page_lsn = lsn;
}

Status BufferPool::unpin_page(PageId id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = pages_.find(id);
    if (it == pages_.end()) {
        return Status::Err("unpin_page: page not cached: " +
                           std::to_string(id));
    }
    if (it->second->pin_count == 0) {
        return Status::Err("unpin_page: pin count already zero: " +
                           std::to_string(id));
    }
    --it->second->pin_count;

    // 容量有余时顺手驱逐干净的页，避免下次 fetch 时才驱逐
    if (pages_.size() > opts_.capacity) {
        evict_one_locked();
    }
    return Status::Ok();
}

Status BufferPool::mark_dirty(PageId id, Lsn lsn) {
    std::lock_guard<std::mutex> lock(mutex_);
    // 不再要求页已被 pin/缓存：DELETE 的 after-image 为空，redo 只标脏、
    // 不改内容，此时页很可能从未载入。旧实现直接返回「page not pinned」，
    // 让一条合法的 DELETE 重放失败（恢复直接中止）。走 acquire_locked
    // 与 apply_bytes 同一套「按需载入」逻辑，容量不足时同样会驱逐干净页。
    Result<Page*> got = acquire_locked(id);
    if (!got.ok()) return Status::Err(got.error());
    mark_dirty_locked(*got.value(), lsn);
    return Status::Ok();
}

Status BufferPool::apply_bytes(PageId id, uint32_t offset,
                               const std::byte* img, size_t len, Lsn lsn) {
    // 参数校验放在加锁之前：这些是调用方的用法错误，与池状态无关。
    if (img == nullptr) {
        return Status::Err("apply_bytes: null image for page " +
                           std::to_string(id));
    }
    if (len == 0) {
        return Status::Err("apply_bytes: empty image for page " +
                           std::to_string(id));
    }
    if (static_cast<size_t>(offset) + len > kPageSize) {
        return Status::Err("apply_bytes: offset " + std::to_string(offset) +
                           " + len " + std::to_string(len) +
                           " exceeds page size " + std::to_string(kPageSize) +
                           " (page " + std::to_string(id) + ")");
    }

    // 取页 → 改内容 → 标脏，全在同一次临界区内完成。
    // 这是撕裂页的根修复：memcpy 与 flush_dirty 的整页读现在互斥。
    std::lock_guard<std::mutex> lock(mutex_);
    Result<Page*> got = acquire_locked(id);
    if (!got.ok()) return Status::Err(got.error());

    Page& p = *got.value();
    std::memcpy(p.data.data() + offset, img, len);
    mark_dirty_locked(p, lsn);
    return Status::Ok();
}

Result<std::vector<std::byte>> BufferPool::peek_bytes(PageId id, uint32_t offset,
                                                    size_t len) {
    if (len == 0) {
        return Result<std::vector<std::byte>>::Err(
            "peek_bytes: empty range for page " + std::to_string(id));
    }
    if (static_cast<size_t>(offset) + len > kPageSize) {
        return Result<std::vector<std::byte>>::Err(
            "peek_bytes: offset " + std::to_string(offset) + " + len " +
            std::to_string(len) + " exceeds page size " +
            std::to_string(kPageSize) + " (page " + std::to_string(id) + ")");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    // 与 apply_bytes 共用 acquire_locked：页不在缓存时从 PageStore 载入。
    // 载入本身不改页（不 mark_dirty），所以这里不会凭空制造脏页。
    Result<Page*> got = acquire_locked(id);
    if (!got.ok()) return Result<std::vector<std::byte>>::Err(got.error());
    const Page& p = *got.value();
    std::vector<std::byte> out(p.data.begin() + offset,
                               p.data.begin() + offset + len);
    return Result<std::vector<std::byte>>::Ok(std::move(out));
}

Result<Lsn> BufferPool::page_lsn(PageId id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = pages_.find(id);
    // 不在缓存 == 尚未载入，其 page_lsn 必为 kNullLsn（page_lsn 不持久化，
    // 理由见 PageTrailer）。
    if (it == pages_.end()) return Result<Lsn>::Ok(kNullLsn);
    return Result<Lsn>::Ok(it->second->page_lsn);
}

Status BufferPool::handle_lsn_rewind() {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t dirty = 0;
    for (auto& kv : pages_) {
        Page& p = *kv.second;
        if (p.dirty) {
            ++dirty;
            continue;
        }
        // 干净页：内容与磁盘一致，其 page_lsn/rec_lsn 已无意义（旧纪元）。
        p.page_lsn = kNullLsn;
        p.rec_lsn = kNullLsn;
    }
    if (dirty != 0) {
        return Status::Err(
            "handle_lsn_rewind: " + std::to_string(dirty) +
            " dirty page(s) reference the rewound LSN epoch; flush_dirty "
            "must run before the WAL is truncated (see truncate_wal)");
    }
    return Status::Ok();
}

Result<FlushResult> BufferPool::flush_dirty(WalEngine& wal) {
    FlushResult result;

    // 两阶段：
    //   阶段 1 —— 采集脏页 id 与所需 WAL 位置，在锁外把 WAL 刷到位；
    //   阶段 2 —— 重新加锁，**逐页复核** page_lsn <= durable_lsn，
    //              写页 + sync，全部成功后才统一标干净。
    //
    // 为什么必须复核：阶段 1 释放了锁。这期间别的线程可能 mark_dirty 到
    // 更高的 page_lsn。若直接写，页上的 page_lsn 就会超过已持久化的 WAL
    // 位置——正是 WAL-before-page 要禁止的状态，而且是在「结构性强制」的
    // 函数里发生的，这比不做强制更糟。
    //
    // 重试上限而非死循环：反复有写线程把 page_lsn 推高说明容量或负载已经
    // 不合理，死循环会把它伪装成挂起。超限即报错并保持脏页。
    //
    // 但**每轮必须缩小待写集合**。旧实现每轮都重写整批页：并发写线程只要
    // 在「WAL flush → 复核」之间碰到其中一页，整批 must_retry，8 轮后
    // 直接失败——并发检查点用例实测 checkpoints_failed=1。
    // 现在每轮只写 `page_lsn <= durable` 的页（它们在 WAL-before-page 约束
    // 下已经合法可写），把「更新比 WAL 还新」的页留到下一轮。每轮至少
    // 推进一部分，不会因为个别热点页而让整批永远失败。
    //
    // 上限放宽到 64：稳健地覆盖「每页都被写线程反复弄脏」的最坏情况；
    // 真正无法收敛时仍显式报错，绝不假装成功。
    constexpr int kMaxAttempts = 64;

    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        std::vector<PageId> ids;
        Lsn needed_wal = kNullLsn;
        // 页的 page_lsn 若越过 WAL 末尾，则「WAL 刷到该位置」永远不会成立：
        // wait_durable 会一直等一个不再追加的位置——**挂起**，而不是报错。
        // 这种页只可能来自人工构造（真实路径的 page_lsn 一律是已追加记录的
        // LSN，必然 < next_lsn）。显式拒绝，绝不把用法错误伪装成卡住。
        std::string beyond;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& kv : pages_) {
                Page& p = *kv.second;
                if (!p.dirty) continue;
                // ⚠️ wal_end 必须在**观察到这一页的 page_lsn 之后**读。
                //
                // 原实现把 `wal.next_lsn()` 提到加锁之前读一次。于是有：
                //   T1 读 wal_end = 82
                //   T2 append 拿到 LSN 85，apply_bytes 把 page_lsn 写成 85
                //   T1 加锁看到 page_lsn 85 → 「越过 WAL 末尾」→ 误报
                // 那不是未来的 LSN，而是**过期的上界**。next_lsn 单调递增，
                // 后读必然覆盖先写，所以逐页读（原子 load，开销与一次内存
                // 访问同量级）就消除了这个窗口。
                //
                // 长稳压测（roadmap 4.3）在 4 写线程下 1 秒内就命中了它：
                // 这类假阳性会让 abort 的收尾直接失败，进而让整个事务层
                // 在最不相干的地方停摆。
                const Lsn wal_end = wal.next_lsn();
                if (beyond.empty() && p.page_lsn >= wal_end &&
                    p.page_lsn != kNullLsn) {
                    beyond = "page " + std::to_string(p.id) +
                             " has page_lsn " + std::to_string(p.page_lsn) +
                             " beyond WAL end " + std::to_string(wal_end) +
                             "; WAL-before-page can never be satisfied";
                }
                needed_wal = std::max(needed_wal, p.page_lsn);
                ids.push_back(p.id);
            }
        }
        if (!beyond.empty()) {
            return Result<FlushResult>::Err(
                "flush_dirty: " + beyond +
                " (page_lsn must come from an appended record)");
        }
        if (ids.empty()) return Result<FlushResult>::Ok(std::move(result));

        // WAL-before-page：先把 WAL 刷到覆盖所有待写页的位置。
        // 这里是**结构性强制**，不是文档约定——调用方无法通过本接口写出
        // 「页已落盘但对应 WAL 未落盘」的状态。若 flush 失败则一张页都不写。
        if (needed_wal != kNullLsn) {
            const Status st = wal.flush(needed_wal);
            if (!st.ok()) {
                return Result<FlushResult>::Err(
                    "WAL-before-page: cannot make WAL durable up to lsn " +
                    std::to_string(needed_wal) + ": " + st.error());
            }
        }

        const Lsn durable = wal.durable_lsn();

        std::lock_guard<std::mutex> lock(mutex_);

        // 复核：阶段 1 之后有的页被并发写到更高的 page_lsn。**只放弃这些
        // 页，不放弃整批**——它们会在下一轮重新取 needed_wal 后处理。
        std::vector<PageId> writable;
        writable.reserve(ids.size());
        for (PageId id : ids) {
            auto it = pages_.find(id);
            if (it == pages_.end()) continue;          // 期间被驱逐
            if (!it->second->dirty) continue;          // 期间被别的 flush 写完
            if (it->second->page_lsn <= durable) writable.push_back(id);
        }
        if (writable.empty()) {
            // 本轮没有一页可以安全写（全都比 WAL 新）。重新 flush WAL。
            continue;
        }

        // 阶段 2a：写页。此时所有写入页都满足 page_lsn <= durable。
        // 复核与整页读在**同一次持锁期间**，而页内容的唯一变更入口
        // apply_bytes 也持同一把锁——因此这里写出的字节必然是复核所对应的
        // 那个完整状态，绝不可能是某次 memcpy 中途的撕裂页。
        for (PageId id : writable) {
            auto it = pages_.find(id);
            if (it == pages_.end()) continue;
            Page& p = *it->second;
            if (!p.dirty) continue;
            const Status st = store_->write(p.id, p.data);
            if (!st.ok()) return Result<FlushResult>::Err(st.error());
        }

        // 阶段 2b：sync 必须在标干净之前。失败则全部保持脏页——宁可重写，
        // 也不能把「仅在 OS 页缓存里」当成已持久化。
        const Status sync_st = store_->sync();
        if (!sync_st.ok()) {
            return Result<FlushResult>::Err(
                "flush_dirty: page store sync failed, pages left dirty: " +
                sync_st.error());
        }

        // 阶段 2c：sync 成功，此刻才允许标干净并上报 DPT。
        for (PageId id : writable) {
            auto it = pages_.find(id);
            if (it == pages_.end()) continue;
            Page& p = *it->second;
            if (!p.dirty) continue;
            p.dirty = false;
            if (p.rec_lsn != kNullLsn) {
                // 保持**最早**的 rec_lsn：同一页可能在更早一轮已上报过。
                // 用 operator[] 覆盖成更新的值会把 DPT 起点往后推，redo 就
                // 可能漏掉更早的未持久化改动。
                result.rec_lsns.emplace(p.id, p.rec_lsn);
                p.rec_lsn = kNullLsn;   // 已上报，勿重复计入 DPT
            }
            ++result.pages_written;
        }

        // 还有页脏着（本轮写盘期间又被弄脏，或 page_lsn > durable）？
        // 有就继续下一轮；没有就完成。
        bool any_dirty_left = false;
        for (const auto& kv : pages_) {
            if (kv.second->dirty) { any_dirty_left = true; break; }
        }
        if (!any_dirty_left) return Result<FlushResult>::Ok(std::move(result));
    }

    return Result<FlushResult>::Err(
        "flush_dirty: gave up after " + std::to_string(kMaxAttempts) +
        " attempts; pages kept dirty (concurrent writers keep raising "
        "page_lsn above the durable WAL position)");
}

std::map<PageId, Lsn> BufferPool::snapshot_dpt() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::map<PageId, Lsn> out;
    for (const auto& kv : pages_) {
        // 只收脏页：干净页无需 redo。
        //
        // rec_lsn == kNullLsn 的脏页回退用 page_lsn：它已被 flush_dirty
        // 上报并清空，但页若在「写页成功、sync 失败」之间又变脏，就会出现
        // 「脏但 rec_lsn 为空」的状态。这种页的 redo 起点只能取 page_lsn
        // ——保守但正确。绝不能因为 rec_lsn 为空就把它当干净页跳过，
        // 那会让该页永远不被 redo。
        if (!kv.second->dirty) continue;
        out[kv.first] = kv.second->rec_lsn != kNullLsn ? kv.second->rec_lsn
                                                        : kv.second->page_lsn;
    }
    return out;
}

size_t BufferPool::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pages_.size();
}

size_t BufferPool::dirty_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t n = 0;
    for (const auto& kv : pages_) {
        if (kv.second->dirty) ++n;
    }
    return n;
}

}  // namespace wal