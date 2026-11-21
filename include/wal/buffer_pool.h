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
    // 读入一页。页从未写盘（文件尾部之外）时返回零页。
    // 载体存在但校验失败（撕裂页 / 位翻转）时必须返回错误——静默补零会把
    // 撕裂页当成「新页」，已提交数据从此不可见。
    virtual Status read(PageId id, std::vector<std::byte>& out) = 0;
    // 原子性由调用方保证（write + sync 两步）；sync 成功前数据不得视为
    // 已持久化。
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

// 页文件槽位布局：每页占 kPageSlotSize 字节 = 页数据 + 尾块。
//
// 尾块对整页做 CRC-32C 校验——这是「页级撕裂可检测」的实现：崩溃发生在
// 4KB 页写中途会留下校验不过的槽位，读取时显式报错，而不是静默补零
//（补零等于把半新半旧的页当成空白页，已提交数据从此不可见）。
//
// **刻意不持久化 page_lsn**：page_lsn 只在分配它的那次 WAL 生命周期内有
// 意义。truncate 会把 LSN 空间回绕（分配器重置到 file_end+1），盘上的旧
// page_lsn 与新纪元的 LSN 无法区分——redo 的幂等判据会把新纪元 LSN 较小的
// 已提交改动错误跳过（静默丢页更新）。所以 page_lsn 始终是内存状态，
// 重启后 redo 从 redo_start 盲重放（等长更新幂等，本来即正确）。
#pragma pack(push, 1)
struct PageTrailer {
    uint32_t magic;      // kPageTrailerMagic ("PGTR")
    uint32_t crc32c;     // 覆盖页数据，标准 CRC-32C
    uint64_t reserved;   // 恒为 0，留给将来的页级元数据
};
#pragma pack(pop)
static_assert(sizeof(PageTrailer) == 16, "page trailer size must be 16");

constexpr uint32_t kPageTrailerMagic = 0x50475452u;  // "PGTR"
constexpr uint32_t kPageSlotSize =
    kPageSize + static_cast<uint32_t>(sizeof(PageTrailer));

// ---------------------------------------------------------------------------
// doublewrite 区（页级撕裂的根治，design-c++17.md §12.6）
//
// 问题：PageTrailer CRC 只能**检测**页撕裂。页文件是页面内容的唯一副本，
// 一旦 4 KB 原位写被断电截断，恢复读这一页就必然失败——redo 需要它做
// 部分覆盖的基底，读不出来整个库就打不开。
//
// 做法（InnoDB 式）：脏页先顺序写进 staging 槽并 fsync，再写原位；崩溃后
// 原位页损坏时，staging 里有一份**校验完整的镜像**可以原地修复。每批协议：
//
//     staging 写 → fsync → 原位写 → fsync → 作废 staging → fsync
//
// 三条不变量（任一被破坏都会**静默丢数据**，评审时逐条核对）：
//   1. staging 的 fsync 严格早于原位写——否则撕裂时 staging 也不完整；
//   2. **staging 里的镜像永不旧于原位已持久内容**：每次写页都先过 staging，
//      且 staging 的 fsync 在原位写之前。因此「用 staging 覆盖原位」只会
//      前滚到本批要写的版本，不可能把页回退；
//   3. 作废只在**本批原位写 fsync 之后**。作废阶段崩溃只会留下「等于原位
//      内容」的镜像，再修一次是幂等的。
//
// **修复发生在打开页文件时**（构造器里扫一遍 staging），不在读路径上：
// 撕裂只可能由断电产生，而断电必然终结进程——所以「撕裂页」只存在于
// 「上一个进程留下的文件」里。打开时一次性修掉，比让每次 read 都可能
// 触发修复更确定，也不会把「这一页的备份还算不算数」变成跨批次的时序问题。
// （读路径仍保留一次兜底扫描：真实磁盘的 pwrite 中途 I/O 失败也能撕裂页。）
//
// 槽位数 kDwbSlots 就是单批上限：超过就分批（每批 3 次 fsync），因为整批
// staging 必须全部落盘后才能开始原位写。
// ---------------------------------------------------------------------------
constexpr uint32_t kDwbSlots = 64;
constexpr uint32_t kDwbSlotTrailerSize = 32;
constexpr uint32_t kDwbSlotSize = kPageSize + kDwbSlotTrailerSize;

// 页文件布局 v3（**与 v2 不兼容，且无迁移工具**：v2 文件没有头部，无法
// 与「全零的新文件」区分，只能显式拒绝——静默按新布局解读会把每一页都
// 读错位置）：
//
//   [0, 4096)                       PageFileHeader
//   [4096, 4096 + 64*4128)          doublewrite staging 槽（4096 + 32 尾块）
//   kPageDataBase + id*4112         第 id 页的槽位（4096 + 16 尾块；id 从 1 起）
//
// staging 放在**头部之后**而不是「文件尾部」：页槽按 id 稀疏增长，尾部预留
// 会与高 id 页槽冲突；固定区段才能让偏移与页数无关。
constexpr uint64_t kPageFileHeaderSize = kPageSize;
constexpr uint64_t kPageDwbBase = kPageFileHeaderSize;
constexpr uint64_t kPageDataBase =
    kPageDwbBase + static_cast<uint64_t>(kDwbSlots) * kDwbSlotSize;
constexpr uint32_t kPageFileMagic = 0x5047464Cu;   // "PGFL"
constexpr uint16_t kPageFileVersion = 3;
constexpr uint32_t kDwbSlotMagic = 0x44574253u;    // "DWBS"

#pragma pack(push, 1)
struct PageFileHeader {
    uint32_t magic;          // kPageFileMagic
    uint16_t version;        // kPageFileVersion
    uint16_t flags;          // bit0 = 布局含 doublewrite 区
    uint32_t page_size;      // kPageSize
    uint32_t slot_size;      // kPageSlotSize
    uint32_t dwb_slots;      // kDwbSlots
    uint32_t dwb_slot_size;  // kDwbSlotSize
    uint64_t dwb_base;       // kPageDwbBase
    uint64_t data_base;      // kPageDataBase
    uint32_t crc32c;         // 覆盖本结构（本字段置 0 后计算）
    uint32_t reserved0;
    uint64_t reserved1;
    uint64_t reserved2;
};
static_assert(sizeof(PageFileHeader) == 64, "page file header must be 64B");

// staging 槽的尾块：与页槽一样自带 CRC，另带页码。**magic 归零 = 这个槽
// 已作废**（本批原位写已 fsync，镜像不再需要），所以「有效槽」永远只属于
// 一次未完成的写页批次。
struct DwbSlotTrailer {
    uint32_t magic;    // kDwbSlotMagic；0 = 已作废
    uint32_t crc32c;   // 覆盖槽内页数据
    uint64_t page_id;
    uint64_t reserved0;
    uint64_t reserved1;
};
static_assert(sizeof(DwbSlotTrailer) == kDwbSlotTrailerSize,
              "dwb slot trailer size mismatch");
#pragma pack(pop)

// 固定大小页的文件存储：第 id 页的槽位位于 kPageDataBase + id * kPageSlotSize。
class FilePageStore : public PageStore {
public:
    explicit FilePageStore(std::string path);
    ~FilePageStore() override;

    Status read(PageId id, std::vector<std::byte>& out) override;
    // 只登记待写页，真正的写盘在 sync() 里按 doublewrite 协议分批完成。
    // 语义仍然满足 PageStore 的约定：sync() 成功前数据不视为已持久化。
    Status write(PageId id, const std::vector<std::byte>& data) override;
    Status sync() override;

    const std::string& path() const noexcept { return path_; }

    // 本次进程生命周期内由 staging 修复过的页数。仅用于验证/观测：
    // 撕裂注入下它必须 > 0，否则「零显式损坏」可能只是没走到修复路径。
    uint64_t repaired_pages() const;

private:
    struct PendingPage {
        PageId id;
        std::vector<std::byte> data;
    };

    // 构造期握手：新建文件写头部；已存在的文件校验头部/几何/CRC。
    // 失败信息存进 init_error_，由 read/write/sync 显式报出——构造不能
    // 返回 Status，而「静默降级成无头文件的旧布局」是不能接受的。
    void init_or_verify_locked();
    // 构造期调用：把上一进程留下的「未作废 staging 槽」全部应用回原位页，
    // 然后作废它们。撕裂页就是在这里被修好的（早于任何 read / redo）。
    void sweep_dwb_slots_locked();
    // 作废 [0, count) 号槽：只把 tail 的 magic 写零（4 字节），不整槽清零。
    Status invalidate_dwb_slots_locked(size_t count);
    Status write_page_slot_locked(PageId id, const std::byte* data);
    Status write_dwb_slot_locked(uint32_t slot, PageId id, const std::byte* data);
    // 读原位槽失败后：在 staging 里找该页的完整镜像并修复原位槽（兜底，
    // 正常路径由 sweep_dwb_slots_locked 在打开时处理干净）。
    bool repair_from_dwb_locked(PageId id, std::vector<std::byte>& out);

    std::string path_;
    int fd_{-1};
    // 构造时这个文件是否**新建**的。新建的页文件必须先让目录项持久化，
    // 再对内容 fsync：fsync(fd) 只保证内容，不保证「名字出现在目录里」。
    // 否则断电后整个页文件可能消失，而 WAL 完好 —— 检查点之前的页状态
    // 就永久丢了（redo 只从检查点起）。
    bool created_{false};
    bool dir_synced_{false};
    // 诊断开关（WAL_NO_DOUBLEWRITE=1）：关掉 staging 路径，用于量化
    // doublewrite 的收益与代价。**不是受支持的配置**，只做 A/B 取证。
    bool doublewrite_{true};
    std::string init_error_;
    std::vector<PendingPage> pending_;
    uint64_t repaired_{0};
    mutable std::mutex mutex_;
};

struct BufferPoolOptions {
    // 可缓存的页帧数。超出时必须先刷脏页、且不能驱逐被 pin 的页。
    size_t capacity{256};
};

// 刷盘结果。recLSNs 是本次刷盘中「需要 redo」的页及其 recLSN，
// 即 DPT 的内容——ARIES Analysis 靠它确定 redo 起点。
//
// **只在 Ok() 时整体可信**：多轮循环里每一轮写盘成功后都会累加进 rec_lsns，
// 但中途任一轮失败会以 Err 整体返回（错误路径的 Result 不携带值）。若将来
// 有调用方依赖它做增量 DPT 上报，必须先把失败路径改成「保留已写轮次的部分
// 结果」——当前所有调用方只看 ok 与否，无正确性影响。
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
    // 页不在缓存时会按需载入（与 apply_bytes 相同）；容量不足时驱逐干净页。
    // 不再要求调用方先 pin——DELETE 的 after-image 为空，redo 时页往往
    // 根本没被载入过。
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

    // 只读访问器：页在缓存中返回其内存 page_lsn；不在缓存返回 kNullLsn。
    // page_lsn **不持久化**（理由见 PageTrailer：LSN 空间回绕后盘上的旧值
    // 会让 redo 幂等判据撒谎）；重启后 redo 从 redo_start 盲重放，等长更新
    // 幂等，正确性不依赖持久化的 page_lsn。
    Result<Lsn> page_lsn(PageId id) const;

    // 只读快照：页内 [offset, offset+len) 的当前字节（不在缓存则按需载入）。
    //
    // **不标脏、不动 page_lsn、不改变页的可驱逐性**——它只回答「这一页此刻
    // 是什么」。唯一用途是 Undo 前置校验（redo.h 的 undo_change）：应用
    // before-image 之前确认页上确实是这条记录写下的 after-image。
    // 与 apply_bytes 一样在池锁内拷贝，因此不会读到刷盘中途的撕裂状态。
    //
    // 偏移 + 长度越界、或页载入失败都返回错误（撕裂页读不出来必须显式报错）。
    Result<std::vector<std::byte>> peek_bytes(PageId id, uint32_t offset,
                                             size_t len);

    // LSN 空间回绕（truncate 后分配器重置）之后调用：清空所有**干净**页的
    // page_lsn / rec_lsn。旧值属于已回绕的 LSN 纪元：留着它会让下一次
    // flush_dirty 去等一个「新纪元要写很多条记录才能到达」的水位（过度
    // 等待甚至看似挂死），并让 redo 幂等判据在新旧纪元间张冠李戴。
    //
    // **脏页不得存在**：脏页的 page_lsn 是 WAL-before-page 的依据，清掉它
    // 等于允许「无日志写页」。有脏页时返回错误——调用方必须先 flush_dirty
    // （truncate_wal 包装函数已保证这一点）。
    Status handle_lsn_rewind();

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