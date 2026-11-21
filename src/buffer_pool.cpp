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

}  // namespace

// ---------------------------------------------------------------- FilePageStore

FilePageStore::FilePageStore(std::string path) : path_(std::move(path)) {
    std::error_code ec;
    const fs::path p(path_);
    if (p.has_parent_path()) {
        fs::create_directories(p.parent_path(), ec);
    }
    created_ = !io::exists_raw(path_.c_str());
    fd_ = io::open_rw(path_.c_str());
}

FilePageStore::~FilePageStore() {
    if (fd_ >= 0) io::close(fd_);
}

Status FilePageStore::read(PageId id, std::vector<std::byte>& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    out.assign(kPageSize, std::byte{0});
    if (fd_ < 0) return Status::Err("page store not open: " + path_);

    // **必须读进槽位大小的临时缓冲**：pread 的目标缓冲若只有 kPageSize 而
    // 请求长度是 kPageSlotSize，每次读已有页都会越界写 16 字节——堆被静默
    // 破坏，MSVC Debug CRT 会在之后的 free 处弹断言对话框（表现为测试
    // 「挂死」；cdb 抓到的正是 _CrtDbgReport → MessageBox）。
    std::vector<std::byte> slot(kPageSlotSize);
    const uint64_t off = id * static_cast<uint64_t>(kPageSlotSize);
    const ssize_t n = io::pread(fd_, slot.data(), slot.size(), off);
    if (n < 0) return Status::Err("page read failed at id " + std::to_string(id));
    if (n < static_cast<ssize_t>(slot.size())) {
        // 文件尚不存在这一页（尾部短读）。保持零页即可：新页天然无内容，
        // 不算错误——尾部短读只可能是「槽位从未被完整写过」的新页。
        // 槽位完整但内容损坏的情况走下面的校验路径，不会到这里。
        return Status::Ok();
    }

    PageTrailer tr;
    std::memcpy(&tr, slot.data() + kPageSize, sizeof(tr));
    if (tr.magic != kPageTrailerMagic) {
        // **全零槽位是「从未写过的页」，不是损坏**：pwrite 会把文件稀疏地
        // 扩展到所写槽位的末尾，中间从未写过的槽位读出来就是全零（短读判定
        // 只对文件尾有效，覆盖不了这种文件内部的洞）。真实写过的页尾块必然
        // 带非零 magic，所以「整个槽位全零」可以安全地按新页处理。
        // 撕裂写的残留不会是全零——它至少带着被写了一半的页数据。
        bool all_zero = true;
        for (std::byte b : slot) {
            if (b != std::byte{0}) { all_zero = false; break; }
        }
        if (!all_zero) {
            return Status::Err(
                "page " + std::to_string(id) +
                " is corrupt: trailer magic mismatch (torn page or bit rot; "
                "the page image on disk cannot be trusted)");
        }
        return Status::Ok();   // out 已是零页
    }
    if (page_trailer_crc(slot.data()) != tr.crc32c) {
        return Status::Err(
            "page " + std::to_string(id) +
            " is corrupt: trailer checksum mismatch (torn page or bit rot; "
            "the page image on disk cannot be trusted)");
    }
    std::memcpy(out.data(), slot.data(), kPageSize);   // 剥掉尾块，只回页数据
    return Status::Ok();
}

Status FilePageStore::write(PageId id, const std::vector<std::byte>& data) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ < 0) return Status::Err("page store not open: " + path_);
    if (data.size() != kPageSize) {
        return Status::Err("page write: size " +
                           std::to_string(data.size()) +
                           " != kPageSize (page " + std::to_string(id) + ")");
    }
    PageTrailer tr;
    tr.magic = kPageTrailerMagic;
    tr.crc32c = page_trailer_crc(data.data());
    tr.reserved = 0;

    // 数据 + 尾块一次 pwrite 写完整槽位，尽量缩小撕裂窗口；撕裂本身
    // 由读取端的校验兜底（显式报错，绝不静默补零）。
    std::vector<std::byte> slot(kPageSlotSize);
    std::memcpy(slot.data(), data.data(), kPageSize);
    std::memcpy(slot.data() + kPageSize, &tr, sizeof(tr));

    const uint64_t off = id * static_cast<uint64_t>(kPageSlotSize);
    const ssize_t n = io::pwrite(fd_, slot.data(), slot.size(), off);
    if (n != static_cast<ssize_t>(slot.size())) {
        return Status::Err("page write failed at id " + std::to_string(id));
    }
    return Status::Ok();
}

Status FilePageStore::sync() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ < 0) return Status::Err("page store not open: " + path_);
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
    if (io::fsync(fd_) != 0) {
        return Status::Err("page store fsync failed: " + path_);
    }
    return Status::Ok();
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

        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& kv : pages_) {
                Page& p = *kv.second;
                if (!p.dirty) continue;
                needed_wal = std::max(needed_wal, p.page_lsn);
                ids.push_back(p.id);
            }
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