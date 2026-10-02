// wal_engine.cpp —— WAL 引擎门面：append / flush / scan / truncate / recover
#include "wal/wal_engine.h"
#include "wal/txn_registry.h"

#include <cstring>
#include <thread>

// 线程局部的「恢复写者」标记。只有持 RecoveryWriterScope 的那个线程能
// 在恢复期间 append —— 用计数器或普通成员变量都不行，那会让其它线程
// 一起被放行，守卫就白设了。
namespace {
thread_local int tls_recovery_writer = 0;
}  // namespace

namespace wal {

void WalEngine::RecoveryWriterScope::enter() { ++tls_recovery_writer; }
void WalEngine::RecoveryWriterScope::exit() { --tls_recovery_writer; }


WalEngine::WalEngine(WalOptions opts)
    : opts_(std::move(opts)),
      segments_(opts_.dir, opts_.segment_capacity),
      registry_(new TxnRegistry()) {}

WalEngine::~WalEngine() {
    // FlushCoordinator 析构时停止刷盘线程和日志写入
    //
    // 活跃事务表也一并清空：不该有事务活过一次引擎的生命周期。留着会让
    // 下一次 open() 后的检查点记下上一个引擎的僵尸事务。
    if (registry_) registry_->clear();
}

Status WalEngine::open() {
    // 防重入：重复 open 会泄漏/悬挂旧的写线程
    if (coordinator_) return Status::Err("engine already open");

    Status st = segments_.open();
    if (!st.ok()) return st;

    // LSN 分配器必须接在文件末尾之后。
    //
    // 写线程的 next_expected_lsn_ 取自 segments_.file_end_lsn()。若分配器
    // 仍从 1 开始，两者永不相遇：写线程死等一个永远不会出现的 LSN，
    // ring 很快填满，append() 的背压自旋就永久挂起。
    // recover() 里也做同样的重置，两处必须一致。
    const Lsn end = segments_.file_end_lsn();
    allocator_.reset(end == kNullLsn ? 1 : end + 1);

    coordinator_ = std::make_unique<FlushCoordinator>(segments_);
    st = coordinator_->start();
    if (!st.ok()) {
        // 失败时必须释放：open() 开头的 `if (coordinator_)` 防重入检查会
        // 让后续任何 open() 重试都直接失败，引擎永久卡死
        coordinator_.reset();
        return st;
    }

    return Status::Ok();
}

size_t WalEngine::stripe_for_this_thread() {
    return static_cast<size_t>(
        std::hash<std::thread::id>{}(std::this_thread::get_id()) %
        kStripeCount);
}

Result<Lsn> WalEngine::append(RecordType type, uint64_t txn_id, Lsn prev_lsn,
                              std::vector<std::byte> body) {
    if (!coordinator_) {
        return Result<Lsn>::Err("engine not open");
    }
    // 恢复期间拒绝写入。理由见 wal_engine.h 的 begin_recovery()：一个在
    // 恢复快照里仍「活跃」的事务若此刻提交，恢复随后会把它 Undo 掉 ——
    // 而客户端拿到的 commit() 返回值是 OK。静默丢已提交数据。
    if (in_recovery() && tls_recovery_writer == 0) {
        return Result<Lsn>::Err(
            "engine is in recovery mode: append is rejected until recovery "
            "finishes (otherwise recovery could undo a transaction that has "
            "already reported commit success)");
    }

    // 1. 分配 LSN 并构造记录（CRC 在 Make 内计算）
    Lsn lsn = allocator_.allocate();
    WalRecord rec = WalRecord::Make(type, txn_id, lsn, prev_lsn,
                                    std::move(body));

    // 2. 序列化为 header + body 一次性入队
    std::vector<std::byte> wire(sizeof(WalRecordHeader) + rec.body.size());
    std::memcpy(wire.data(), &rec.header, sizeof(rec.header));
    if (!rec.body.empty()) {
        std::memcpy(wire.data() + sizeof(rec.header), rec.body.data(),
                    rec.body.size());
    }

    // 3. 按线程哈希选择 stripe，无锁推入；缓冲区满则阻塞重试，
    //    保证 LSN 不产生空洞（写线程持续排空，重试终将成功）
    size_t idx = stripe_for_this_thread();
    while (!coordinator_->try_push(idx, lsn, wire)) {
        // 写线程已停止时 ring 不会再被排空，无条件自旋会永久挂死。
        // 此时该记录无法持久化，必须让调用方知道而不是假装成功。
        if (!coordinator_->running()) {
            return Result<Lsn>::Err(
                "wal writer stopped; record not accepted");
        }
        coordinator_->notify_pending();  // 催促写线程排空
        std::this_thread::yield();
    }

    // 4. 唤醒写线程
    coordinator_->notify_pending();

    return Result<Lsn>::Ok(lsn);
}

Status WalEngine::flush(Lsn lsn) {
    if (!coordinator_) return Status::Err("engine not open");
    Status st = coordinator_->wait_durable(lsn);
    if (!st.ok()) return st;  // 持久化失败（含错误详情）
    if (coordinator_->durable_lsn() < lsn) {
        // 引擎停机且目标 LSN 未持久化
        std::string err = coordinator_->error_message();
        return Status::Err(err.empty()
                               ? "flush interrupted before lsn " +
                                     std::to_string(lsn)
                               : err);
    }
    return Status::Ok();
}

Result<std::vector<WalRecord>> WalEngine::scan(Lsn start, Lsn end) const {
    return segments_.read_range(start, end);
}

Status WalEngine::truncate(Lsn lsn) {
    if (!coordinator_) return Status::Err("truncate: engine not open");
    if (in_recovery()) return Status::Err("truncate: engine is in recovery mode");

    // **必须先停写线程，再截断。**
    //
    // 写线程按 LSN **连续前缀**消费：它记着自己的 `next_expected_lsn_`，
    // 遇到空洞就停下等。截断会同时改变两件事——文件尾被砍掉、分配器从截断点
    // 重新发号。若不先停线程：
    //
    //   · 写线程仍拿着旧的 next_expected_lsn_（比如 61）
    //   · 分配器已经重新发号（45、46、47…）
    //   · 两边对不上 → 写线程等一个永远不会来的 LSN
    //   · 它连 `stop_and_join()` 都收不回来，于是后续的 `open()` / `recover()`
    //     **永久挂起**（本轮实测：整个恢复测试卡死在这里）
    //
    // 这与 `recover()` 用同一套 stop → 改状态 → start 生命周期。
    coordinator_->stop_and_join();

    const Status st = segments_.truncate(lsn);
    if (!st.ok()) {
        // 截断失败意味着段状态已不可信。不重启写线程：让它继续在一个
        // 未知状态上跑，比明确停用更危险。调用方应把引擎视为已关闭。
        return st;
    }

    // LSN 分配器必须同步回退，否则截断后追加的记录会从「截断前的末条 + 1」
    // 继续，在日志中间留下一段永远不会被写入的 LSN（空洞）。而
    // `durable_lsn` 的语义是**连续已落盘前缀**的末尾，中间缺记录就到不了，
    // 于是此后每次 `flush()` 都在等一个永远不会到来的 LSN —— 永久挂起。
    const Lsn end = segments_.file_end_lsn();
    allocator_.reset(end == kNullLsn ? 1 : end + 1);

    return coordinator_->start();
}

Result<size_t> WalEngine::discard_before(Lsn lsn) {
    // 回收会删掉恢复正在读的段 —— 与恢复并发会读到已被删除的段文件。
    if (in_recovery()) {
        return Result<size_t>::Err(
            "discard_before: engine is in recovery mode");
    }
    return segments_.discard_before(lsn);
}

Status WalEngine::begin_recovery() {
    // CAS 而不是「置位再检查」：两个线程同时 begin 时，只有��个成功，
    // 另一个拿到明确错误 —— 嵌套恢复会让两次 Undo 互相踩踏。
    bool expected = false;
    if (!recovering_.compare_exchange_strong(expected, true,
                                            std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
        return Status::Err("engine is already in recovery mode");
    }
    return Status::Ok();
}

void WalEngine::end_recovery() noexcept {
    recovering_.store(false, std::memory_order_release);
}
std::vector<wal::SegmentInfo> WalEngine::segment_list() const {
    return segments_.segment_list();
}

SegmentManager::ReadStats WalEngine::read_stats() const {
    return segments_.read_stats();
}

Result<Lsn> WalEngine::recover() {
    if (!coordinator_) return Result<Lsn>::Err("engine not open");
    // 先停写线程并 join，避免 recover 重开段文件与写线程竞争 fd_
    coordinator_->stop_and_join();

    Status st = segments_.open();
    if (!st.ok()) return Result<Lsn>::Err(st.error());

    Lsn end = segments_.file_end_lsn();
    // LSN 分配器从文件末尾继续，保证全局单调。
    // file_end_lsn_ 已由 truncate_tail 同步回退，故此处反映截断后的真实末尾
    allocator_.reset(end == kNullLsn ? 1 : end + 1);

    // 重启写线程，恢复服务
    st = coordinator_->start();
    if (!st.ok()) return Result<Lsn>::Err(st.error());

    return Result<Lsn>::Ok(end);
}

}  // namespace wal
