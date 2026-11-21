#pragma once
// segment_manager.h —— 段文件创建 / 滚动 / 追加 / fsync / 扫描
//
// 段边界由**累计字节数**决定（segment_capacity），与 LSN 无关。LSN 是记录
// 序号，不能反推文件偏移，故段目录 segments_ 显式记录每段的 LSN 范围，
// 供 read_range / truncate 定位。
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "wal/dir_lock.h"
#include "wal/format.h"
#include "wal/lsn.h"
#include "wal/manifest.h"
#include "wal/result.h"
#include "wal/seg_index.h"

namespace wal {

// 单段的 LSN 覆盖范围。空段（无任何记录）last_lsn 为 kNullLsn。
struct SegmentInfo {
    uint64_t seg_no{0};
    Lsn first_lsn{kNullLsn};
    Lsn last_lsn{kNullLsn};
    uint64_t valid_bytes{0};   // 含段头的有效字节数
};

class SegmentManager {
public:
    explicit SegmentManager(std::string dir, uint64_t segment_capacity = 0);
    ~SegmentManager();

    SegmentManager(const SegmentManager&) = delete;
    SegmentManager& operator=(const SegmentManager&) = delete;

    // 打开（或恢复）段管理器：扫描目录中已有段，重建段目录，定位写位置。
    // 若任一段内存在无法归类为 torn write 尾部的 CRC 校验失败，返回错误
    // 而不截断——静默截断等于丢弃已提交事务。
    Status open();

    // 追加一条完整记录（header + body，已按 LSN 升序）；不负责 fsync。
    // 当前段剩余容量不足时自动滚动到新段。
    Status append(const WalRecord& rec);

    // 刷盘当前段
    Status sync();

    // 读出 [start, end) LSN 范围内所有记录（按 LSN 升序）。
    // 段目录覆盖范围内若有段文件缺失，返回错误。
    Result<std::vector<WalRecord>> read_range(Lsn start, Lsn end) const;

    // read_range 的流式版本：逐条把记录交给 sink，不物化整个区间。
    // 恢复路径（analysis / redo / find_last_checkpoint）必须用它——它们面对
    // 的可能是整份日志，全量物化是 O(日志长度) 的内存峰值，大 WAL 下是
    // OOM 风险。sink 返回非 Ok 即中止迭代并把错误向上传播。
    // 返回成功交付的记录数。
    using RecordSink = std::function<Status(const WalRecord&)>;
    Result<size_t> read_range_stream(Lsn start, Lsn end,
                                     const RecordSink& sink) const;

    // 截断：移除所有 lsn >= 给定值的记录。
    // 完全落在范围内的整段会被删除；跨越段边界时截断边界段的尾部。
    Status truncate(Lsn lsn);

    // 保留策略专用：**丢弃头部**所有 last_lsn < lsn 的整段（段粒度）。
    //
    // 与 truncate() 方向相反：truncate 删的是尾部（用于回退到某个点），
    // 而保留策略要删的是**最老**的段。没有这个操作，WAL 目录只会单调增长。
    //
    // 段粒度是刻意的：重写段内记录需要搬移整个段，而保留策略本来就是按段
    // 回收的（一个多出来的段只是让恢复多扫一点，完全可接受）。
    // 保留下来那段的首条记录可能 < lsn——这是保守方向，安全。
    //
    // 返回实际删除的段数（0 表示无需删除）。
    Result<size_t> discard_before(Lsn lsn);

    Lsn file_end_lsn() const noexcept { return file_end_lsn_; }
    uint64_t current_segment() const noexcept { return current_seg_; }
    uint64_t segment_capacity() const noexcept { return segment_capacity_; }
    const std::string& dir() const noexcept { return dir_; }

    // 段目录快照（按 seg_no 升序），供测试与诊断
    std::vector<SegmentInfo> segment_list() const;

    static std::string segment_filename(uint64_t seg_no);

private:
    // 调用方须持有 mutex_
    Status roll_to_locked(uint64_t seg_no);
    Status roll_to(uint64_t seg_no);
    // 新段的首条记录写入后回填段头 start_lsn（调用方须持有 mutex_）
    Status patch_segment_start_lsn(Lsn lsn);
    // 截断后重建当前段的稀疏索引与 file_end_lsn_（调用方须持有 mutex_）
    void reindex_current();
    // 段目录中「无此段」的哨兵
    // 用清单重写已关闭段的条目（自愈 / 截断后）。调用方须持有 mutex_。
    void rewrite_manifest_locked();
    // 把给定条目原子地重写进清单。失败返回 Err（并标记 manifest_broken_），
    // 调用方**必须**在失败时放弃删除段文件：清单都没写对就删文件，会让
    // 下次 open 看到「清单缺段 / 目录多段」的不一致状态。
    Status write_manifest_entries_locked(
        const std::vector<ManifestEntry>& entries);
    // 当前段在 segments_ 中的下标；不存在返回 kNoSegment（调用方须持有 mutex_）
    size_t current_index_locked() const;
    // 取出某历史段的稀疏索引（懒载入 + 缓存）。返回空表示无索引，
    // 调用方须从段首扫。需可变对象（read_range 是 const，故用 mutable 锁与缓存）。
    const std::pair<SegIndexEntries, uint32_t>* hist_index_locked(
        uint64_t seg_no) const;
    // 把当前段的内存索引写成边车文件（段滚动 / 关闭前调用）。
    // 调用方须持有 mutex_。失败只影响性能，不影响正确性，故不返回错误。
    void persist_current_index_locked();
    // 为已扫描到的全部段写出索引边车（open() 全量扫描后调用）。
    void persist_all_indexes_locked(
        const std::map<uint64_t, SegIndexEntries>& by_seg);
    // 按段号定位目录条目；不存在返回 kNoSegment（调用方须持有 mutex_）。
    // roll_to_locked 必须用它而非 current_index_locked()。
    size_t index_of_segment_locked(uint64_t seg_no) const;

    std::string dir_;
    uint64_t segment_capacity_;
    // 目录独占锁。open() 时获取，持有到析构——同目录多实例会互相踩踏
    // （各自持有 fd 做 lseek/truncate），属静默数据损坏
    std::unique_ptr<DirLock> dir_lock_;
    mutable std::mutex mutex_;

    // 段目录，按 seg_no 升序、LSN 范围单调不交叠。读路径在锁内取快照后
    // 释放锁做 I/O。段边界由字节容量决定，不能从 LSN 反推，故须显式维护。
    std::vector<SegmentInfo> segments_;
    // 清单写入曾失败：本次会话不再信任磁盘上的清单（下次 open 全量重扫）
    bool manifest_broken_{false};

    std::atomic<uint64_t> current_seg_{0};
    uint64_t file_end_lsn_{kNullLsn};  // 最新段最后一条记录的 LSN
    std::string current_path_;
    int fd_{-1};
    uint64_t write_off_{0};  // 当前段写入偏移（含段头）
    // 段头 start_lsn 待回填（新建段写入首条记录后）
    bool pending_start_lsn_{false};

    // 当前段的 LSN → 文件偏移稀疏索引（每 kIndexStride 条一个检查点），
    // 避免 read_range 从段首线性扫描。
    //
    // **历史段的索引由 seg_index 边车文件提供**（`seg_index_<seg>.idx`），
    // 在段滚动时写入、读路径上按需载入并缓存在 hist_index_ 里。没有边车
    // 时回退从段首扫——正确，只是慢（seg_index.h）。
    std::map<Lsn, uint64_t> index_;
    uint64_t index_count_{0};
    // 历史段的稀疏索引缓存：seg_no → (条目, stride)。
    // mutable：read_range 是 const 查询，但懒载入缓存是合法的写。
    mutable std::map<uint64_t, std::pair<SegIndexEntries, uint32_t>> hist_index_;

    // 读放大统计：read_range 从历史段起点开始扫（未用索引）的次数，
    // 与成功用索引跳过段首的次数。这两个计数器直接反映恢复的 I/O 量，
    // 也是唯一能验证「索引真的被用上了」的观测点。
    mutable std::atomic<uint64_t> hist_index_hits_{0};
    mutable std::atomic<uint64_t> hist_index_misses_{0};

    // I/O 计数（见 ReadStats）。mutable：read_range_stream 是 const 查询。
    mutable std::atomic<uint64_t> preads_{0};
    mutable std::atomic<uint64_t> bytes_read_{0};
    mutable std::atomic<uint64_t> records_delivered_{0};
    mutable std::atomic<uint64_t> range_calls_{0};
    // 顺序读缓冲开关：构造时读 WAL_READ_UNBUFFERED，之后不变——
    // 它是诊断开关，运行期翻转会让同一批统计混着两种口径。
    bool buffered_reads_{true};

public:
    // 读取统计（供诊断与基准，见 docs 11.3 / roadmap 2.3）
    //
    // hist_* 反映**读放大**（有没有用上稀疏索引）；
    // preads / bytes_read / records / range_calls 反映**I/O 碎片化**——
    // 恢复期的 Undo 是随机跳转的链遍历，如果不做批量化，每条记录都要
    // 一次 open + 两次 pread（头 + 体），链越长系统调用越多。
    struct ReadStats {
        uint64_t hist_index_hits{0};    // 用索引跳过段首
        uint64_t hist_index_misses{0};  // 只能从段首扫（无索引 / 索引不可用）
        // ---- I/O 计数 ------------------------------------------------
        // 只统计 read_range_stream 的记录读路径，不含 open() 的段扫描与
        // 边车索引读取：那几个是每段一次的常数开销，混进来反而看不出
        // 「每条记录几次 I/O」这个关键比值。
        uint64_t preads{0};        // 实际 pread 调用次数
        uint64_t bytes_read{0};    // 累计读入字节（含顺序缓冲的过读）
        uint64_t records{0};       // 交付给 sink 的记录数
        uint64_t range_calls{0};   // read_range_stream 调用次数
        // 顺序读缓冲是否启用（WAL_READ_UNBUFFERED=1 时关闭，仅供 A/B 取证）
        bool buffered{false};
    };
    ReadStats read_stats() const {
        return ReadStats{hist_index_hits_.load(std::memory_order_relaxed),
                         hist_index_misses_.load(std::memory_order_relaxed),
                         preads_.load(std::memory_order_relaxed),
                         bytes_read_.load(std::memory_order_relaxed),
                         records_delivered_.load(std::memory_order_relaxed),
                         range_calls_.load(std::memory_order_relaxed),
                         buffered_reads_};
    }
};

}  // namespace wal
