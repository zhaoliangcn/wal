// buffer_pool.cpp —— 最小页缓存实现
#include "wal/buffer_pool.h"

#include <algorithm>
#include <cstring>
#include <filesystem>

#include "wal/wal_io.h"

namespace fs = std::filesystem;

namespace wal {

namespace {

std::vector<std::byte> zero_page() {
    return std::vector<std::byte>(kPageSize, std::byte{0});
}

}  // namespace

// ---------------------------------------------------------------- FilePageStore

FilePageStore::FilePageStore(std::string path) : path_(std::move(path)) {
    std::error_code ec;
    const fs::path p(path_);
    if (p.has_parent_path()) {
        fs::create_directories(p.parent_path(), ec);
    }
    fd_ = io::open_rw(path_.c_str());
}

FilePageStore::~FilePageStore() {
    if (fd_ >= 0) io::close(fd_);
}

Status FilePageStore::read(PageId id, std::vector<std::byte>& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ < 0) return Status::Err("page store not open: " + path_);
    out = zero_page();

    const uint64_t off = id * static_cast<uint64_t>(kPageSize);
    const ssize_t n = io::pread(fd_, out.data(), kPageSize, off);
    if (n < 0) return Status::Err("page read failed at id " + std::to_string(id));
    if (n < static_cast<ssize_t>(kPageSize)) {
        // 文件尚不存在这一页（尾部短读）。保持零页即可：新页天然无内容，
        // 不算错误——读旧页时这部分应为 0，尾部短读只可能是新页。
    }
    return Status::Ok();
}

Status FilePageStore::write(PageId id, const std::vector<std::byte>& data) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ < 0) return Status::Err("page store not open: " + path_);
    const uint64_t off = id * static_cast<uint64_t>(kPageSize);
    const ssize_t n = io::pwrite(fd_, data.data(), data.size(), off);
    if (n != static_cast<ssize_t>(data.size())) {
        return Status::Err("page write failed at id " + std::to_string(id));
    }
    return Status::Ok();
}

Status FilePageStore::sync() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fd_ < 0) return Status::Err("page store not open: " + path_);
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
    auto it = pages_.find(id);
    if (it == pages_.end()) {
        return Status::Err("mark_dirty: page not pinned: " + std::to_string(id));
    }
    mark_dirty_locked(*it->second, lsn);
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
    // 不在缓存 == 尚未载入，其 page_lsn 必为 kNullLsn（page_lsn 不持久化）。
    if (it == pages_.end()) return Result<Lsn>::Ok(kNullLsn);
    return Result<Lsn>::Ok(it->second->page_lsn);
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
    constexpr int kMaxAttempts = 8;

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

        // 复核：阶段 1 之后是否有页的 page_lsn 超过了已持久化的 WAL 位置
        bool must_retry = false;
        for (PageId id : ids) {
            auto it = pages_.find(id);
            if (it == pages_.end()) continue;          // 期间被驱逐
            if (it->second->page_lsn > durable) {
                must_retry = true;
                break;
            }
        }
        if (must_retry) continue;

        // 阶段 2a：写页。此时所有待写页都满足 page_lsn <= durable。
        // 复核与整页读在**同一次持锁期间**，而页内容的唯一变更入口
        // apply_bytes 也持同一把锁——因此这里写出的字节必然是复核所对应的
        // 那个完整状态，绝不可能是某次 memcpy 中途的撕裂页。
        for (PageId id : ids) {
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
        for (PageId id : ids) {
            auto it = pages_.find(id);
            if (it == pages_.end()) continue;
            Page& p = *it->second;
            if (!p.dirty) continue;
            p.dirty = false;
            if (p.rec_lsn != kNullLsn) {
                result.rec_lsns[p.id] = p.rec_lsn;
                p.rec_lsn = kNullLsn;   // 已上报，勿重复计入 DPT
            }
            ++result.pages_written;
        }
        return Result<FlushResult>::Ok(std::move(result));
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