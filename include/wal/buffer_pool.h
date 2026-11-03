#pragma once
// buffer_pool.h —— 最小可用的页缓存
//
// Redo / Undo / DPT / WAL-before-page 四项都依赖它，因此单独定义并可测。
// 刻意不做完整 buffer pool：没有 clock sweep、没有 victim list 择优、
// 没有多缓冲池。只提供恢复路径必需的最小能力：
//   · 固定大小的页帧 + pin/unpin
//   · 脏页追踪与批量刷盘
//   · **WAL-before-page 的结构性强制**（见 flush_dirty）
//   · needs-redo 捕获（recLSN），供 Analysis 构造 DPT
//
// 页的持久化由 PageStore 抽象，本文件给出一个基于文件的实现。
//
// ---------------------------------------------------------------------------
// 锁纪律不变量（**所有**调用方与评审都必须遵守，可被 TSAN 验证）：
//
//     **`Page::data` 与 `Page::page_lsn` 的所有访问都必须在 `mutex_` 内。**
//
// `fetch_page` 返回的 `Page*` 自此**只读**，且仅限单线程场景/测试；
// 一切页内容变更都必须走 `apply_bytes`。
//
// 为什么：检查点 worker 的 `flush_dirty` 在池锁内整页读 `p.data` 写盘。若
// 调用方在锁外对同一页 memcpy，两者构成对同一内存位置的无同步并发读写——
// 形式上是 data race（UB），实质上是把「半新半旧」的撕裂页写进磁盘，而这条
// 路径恢复期修不回来（见 design-c++17.md §7.8 与 plan-bufferpool-page-race.md
// §1.2：撕裂发生在 WAL 记录落盘之前，重放里没有它）。
// ---------------------------------------------------------------------------
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "wal/lsn.h"
#include "wal/result.h"
#include "wal/wal_engine.h"

namespace wal {

// 单页字节数。固定尺寸是 WAL-before-page 与 DPT 能对齐页边界的前提。
constexpr uint32_t kPageSize = 4096;

// 页在内存中的形态。
struct Page {
    PageId id{kInvalidPageId};
    std::vector<std::byte> data;   // 恰好 kPageSize 字节
    // 已应用到本页的最大 LSN。WAL-before-page 的判据：刷盘时必须满足
    // page_lsn <= wal.durable_lsn。
    Lsn page_lsn{kNullLsn};
    bool dirty{false};
    // 本页从干净变脏时捕获的 LSN，即 recLSN。DPT 的 (page_id → recLSN)
    // 就来自这里。它必须早于任何可能损坏该页的更新，否则恢复会跳过它。
    Lsn rec_lsn{kNullLsn};
    uint32_t pin_count{0};
};

// 页的持久化后端。测试可用内存实现，生产用文件实现。
class PageStore {
public:
    virtual ~PageStore() = default;
    virtual Status read(PageId id, std::vector<std::byte>& out) = 0;
    virtual Status write(PageId id, const std::vector<std::byte>& data) = 0;
    // 把此前 write 的数据强制落到稳定存储。
    //
    // **没有它，BufferPool 声称的持久化是假的**：write 返回只说明数据进了
    // OS 页缓存，不代表掉电后还在。若 flush_dirty 在 write 之后不 sync 就把
    // 页标成干净，那么「干净」的含义就退化成「已交给内核」——恢复时会把
    // 这些页当成无需 redo，丢数据。
    //
    // 语义要求：sync 失败时，此前 write 的数据**不得**被认为已持久化。
    virtual Status sync() = 0;
};

// 固定大小页的文件存储：第 id 页位于偏移 id * kPageSize。
class FilePageStore : public PageStore {
public:
    explicit FilePageStore(std::string path);
    ~FilePageStore() override;

    Status read(PageId id, std::vector<std::byte>& out) override;
    Status write(PageId id, const std::vector<std::byte>& data) override;
    Status sync() override;

    const std::string& path() const noexcept { return path_; }

private:
    std::string path_;
    int fd_{-1};
    std::mutex mutex_;
};

struct BufferPoolOptions {
    // 可缓存的页帧数。超出时必须先刷脏页、且不能驱逐被 pin 的页。
    size_t capacity{256};
};

// 刷盘结果。recLSNs 是本次刷盘中「需要 redo」的页及其 recLSN，
// 即 DPT 的内容——ARIES Analysis 靠它确定 redo 起点。
struct FlushResult {
    size_t pages_written{0};
    std::map<PageId, Lsn> rec_lsns;
};

class BufferPool {
public:
    BufferPool(std::unique_ptr<PageStore> store, BufferPoolOptions opts);
    ~BufferPool();

    BufferPool(const BufferPool&) = delete;
    BufferPool& operator=(const BufferPool&) = delete;

    // 取得页并 pin。必要时从 PageStore 读入。
    // 页帧不足且全部被 pin 时返回错误（不做等待，避免隐藏容量问题）。
    //
    // **返回的 `Page*` 只许读**（见文件头锁纪律）：改内容请用 `apply_bytes`，
    // 读 `page_lsn` 请用 `page_lsn()`。锁外写 `data` 会撕裂页。
    Result<Page*> fetch_page(PageId id);

    // 当前 DPT 快照：所有脏页及其 recLSN。
    //
    // 必须在刷脏页**之前**采集：flush_dirty 会把已上报的 rec_lsn 清成
    // kNullLsn，之后再采就只剩还没刷的页，恢复时会漏掉已刷的那部分。
    std::map<PageId, Lsn> snapshot_dpt() const;

    // 解除 pin。页帧不足时由 unpin_page 触发驱逐（只驱逐干净的）。
    Status unpin_page(PageId id);

    // 标记页为脏。lsn 是本次更新对应的日志 LSN，将成为新的 page_lsn。
    // 从干净变脏时同时捕获 rec_lsn（若尚未捕获）。
    //
    // 保留给「只标脏、不改内容」的特例（DELETE 的 after-image 为空）。
    // 改页内容请用 apply_bytes——它把「取页 → 改 → 标脏」收进同一次临界区。
    Status mark_dirty(PageId id, Lsn lsn);

    // 在池锁内对页做**等长**字节替换并标脏。一次临界区完成：
    //   取页（不在缓存则从 PageStore 载入）→ memcpy → mark_dirty 语义。
    // 页在整个临界区内不可被驱逐（全程持锁），调用方无需 pin/unpin。
    //
    // 这是页内容变更的**唯一**入口，理由见文件头的锁纪律不变量：memcpy 与
    // flush_dirty 的整页读必须在同一把锁下互斥，否则磁盘上会出现撕裂页。
    //
    // offset + len 必须 <= kPageSize；len == 0 报错（与 update 的约束一致）。
    // lsn 语义与 mark_dirty 完全一致：首次变脏捕获 rec_lsn，page_lsn 取单调最大。
    Status apply_bytes(PageId id, uint32_t offset,
                       const std::byte* img, size_t len, Lsn lsn);

    // 只读访问器：页在缓存中返回其 page_lsn，不在缓存返回 kNullLsn
    // （与「新从盘载入的页 page_lsn 恒为 kNullLsn」语义等价，因为
    //  page_lsn 本就不持久化）。替代「fetch 后锁外裸读」的用法。
    Result<Lsn> page_lsn(PageId id) const;

    // 刷全部脏页。**WAL-before-page 在此被结构性强制**：
    // 任何 page_lsn > wal.durable_lsn() 的页都会先把 WAL 刷到该 LSN，
    // 再写页。因此调用方无法通过本接口违反该规则。
    //
    // 页只有在 PageStore::sync() 成功之后才被标为干净——同步失败时全部
    // 保持脏页，下次重试。这保证「干净」等价于「已持久化」。
    Result<FlushResult> flush_dirty(WalEngine& wal);

    size_t size() const;
    size_t dirty_count() const;
    size_t capacity() const noexcept { return opts_.capacity; }

private:
    // 驱逐一个干净且未被 pin 的页。无候选返回 false。
    bool evict_one_locked();
    // 取得页帧（**不 pin**）：不在缓存则从 PageStore 载入，必要时驱逐。
    // 须在持有 mutex_ 时调用。fetch_page 与 apply_bytes 共用同一份载入逻辑。
    Result<Page*> acquire_locked(PageId id);
    // 标脏（recLSN 首次捕获 + page_lsn 单调最大）。须在持有 mutex_ 时调用。
    void mark_dirty_locked(Page& p, Lsn lsn);
    // 收集 recLSN 用于 DPT；调用前须清理其内容。
    void collect_rec_lsns_locked(std::map<PageId, Lsn>& out);

    std::unique_ptr<PageStore> store_;
    BufferPoolOptions opts_;
    mutable std::mutex mutex_;
    std::map<PageId, std::unique_ptr<Page>> pages_;
};

}  // namespace wal