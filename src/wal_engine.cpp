// wal_engine.cpp —— WAL 引擎门面：append / flush / scan / truncate / recover
#include "wal/wal_engine.h"
#include "wal/txn_registry.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <thread>

// 线程局部的「恢复写者」标记。只有持 RecoveryWriterScope 的那个线程能
// 在恢复期间 append —— 用计数器或普通成员变量都不行，那会让其它线程
// 一起被放行，守卫就白设了。
namespace {
thread_local int tls_recovery_writer = 0;

// 诊断开关（仅供测量，见 wal_engine.h 的 diag_skip_maint_gate_）。
// Windows 上 std::getenv 会触发 MSVC 的弃用告警，故走 getenv_s。
bool env_set(const char* name) {
    char buf[16] = {0};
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
    // 与工程其它开关一致：只认 "0"/"false" 为假，其余视为真。
    return !(std::strcmp(buf, "0") == 0 || std::strcmp(buf, "false") == 0);
}
}  // namespace

namespace wal {

void WalEngine::RecoveryWriterScope::enter() { ++tls_recovery_writer; }
void WalEngine::RecoveryWriterScope::exit() { --tls_recovery_writer; }


WalEngine::WalEngine(WalOptions opts)
    : opts_(std::move(opts)),
      segments_(opts_.dir, opts_.segment_capacity),
      registry_(new TxnRegistry()) {
    diag_skip_maint_gate_ = env_set("WAL_DIAG_NO_MAINT_GATE");
    if (diag_skip_maint_gate_) {
        // 喊出来：这是一个会破坏维护窗口语义的开关，不该被误当成优化选项。
        std::fprintf(stderr,
                     "WARN WAL_DIAG_NO_MAINT_GATE=1: append 跳过 "
                     "maintenance_gate_ 共享锁（仅供测量，单线程 + 无 "
                     "truncate/recover 才安全）\n");
        std::fflush(stderr);
    }
}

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
    // 写线程已在运行后才开始接受记录
    accepting_.store(true, std::memory_order_release);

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

    // 维护窗口（truncate / recover）持独占锁跨越「停写线程 → 重置分配器 →
    // 重启写线程」。append 全程持共享锁，保证这里的 LSN 分配与 push 不会
    // 落在窗口内部而随后被丢弃、LSN 被复用。
    //
    // 必须在**分配 LSN 之前**检查 accepting_：旧的检查只在 try_push 失败
    // 后看 running()，而 stop 之前的 append 能成功 push，之后被 start() 的
    // drain_all 丢弃 —— 调用方却已拿到 Ok(lsn)，记录从未持久化。
    //
    // optional：诊断开关 WAL_DIAG_NO_MAINT_GATE=1 时整段跳过（仅供测量锁的
    // 开销，见 wal_engine.h 的成员说明）。默认路径多一次成员读与一次
    // optional 的 engaged 检查，锁的获取/释放与原来完全一致——评估本身
    // （§11.4）就是拿这条路径与跳过它的路径做 A/B。
    std::optional<std::shared_lock<std::shared_mutex>> maintenance;
    if (!diag_skip_maint_gate_) maintenance.emplace(maintenance_gate_);
    if (!accepting_.load(std::memory_order_acquire) ||
        !coordinator_->running()) {
        return Result<Lsn>::Err(
            "wal writer is not accepting records (maintenance in progress or "
            "writer stopped); record was not assigned an LSN");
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

Result<size_t> WalEngine::scan_stream(
    Lsn start, Lsn end, const SegmentManager::RecordSink& sink) const {
    return segments_.read_range_stream(start, end, sink);
}

Status WalEngine::truncate(Lsn lsn) {
    if (!coordinator_) return Status::Err("truncate: engine not open");
    if (in_recovery()) return Status::Err("truncate: engine is in recovery mode");
    // kNullLsn == 0，截断语义是「移除所有 lsn >= 给定值」。传入 0 会删掉
    // 整份 WAL（包括唯一可用的检查点）。这是已运行证实的清库路径，
    // 必须在最低层拒绝——上层 compute_truncate_lsn 的修复只是第一道防线。
    if (lsn == kNullLsn) {
        return Status::Err(
            "truncate: refusing kNullLsn/0 — it would erase the entire WAL "
            "(including the checkpoint). Pass a real truncate watermark.");
    }

    // 锁序：append_gate 独占 → maintenance 独占。
    // 先等所有在途 update/commit/abort 完成（它们持 append_gate 共享，
    // 且把「append → apply」当作一个整体），再进入维护窗口。否则一个
    // 已 append、尚未 apply 的 UPDATE 会被截断丢弃，页却随后被标脏。
    std::unique_lock<std::shared_mutex> txn_gate(registry_->append_gate());
    std::unique_lock<std::shared_mutex> maintenance(maintenance_gate_);
    // 进入窗口：新 append 必须在分配 LSN 之前被拒绝
    accepting_.store(false, std::memory_order_release);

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
        // accepting_ 保持 false，后续 append 会被明确拒绝而不是假持久化。
        return st;
    }

    // LSN 分配器必须同步回退，否则截断后追加的记录会从「截断前的末条 + 1」
    // 继续，在日志中间留下一段永远不会被写入的 LSN（空洞）。而
    // `durable_lsn` 的语义是**连续已落盘前缀**的末尾，中间缺记录就到不了，
    // 于是此后每次 `flush()` 都在等一个永远不会到来的 LSN —— 永久挂起。
    const Lsn end = segments_.file_end_lsn();
    allocator_.reset(end == kNullLsn ? 1 : end + 1);

    const Status start_st = coordinator_->start();
    if (!start_st.ok()) {
        return start_st;   // 写线程没起来：accepting_ 继续保持 false
    }
    accepting_.store(true, std::memory_order_release);
    return Status::Ok();
}

Result<size_t> WalEngine::discard_before(Lsn lsn) {
    // 回收会删掉恢复正在读的段 —— 与恢复并发会读到已被删除的段文件。
    if (in_recovery()) {
        return Result<size_t>::Err(
            "discard_before: engine is in recovery mode");
    }
    // 与 truncate 的维护窗口串行：两者都会裁剪段目录并重开当前段 fd，
    // 并发执行会让「清单已重写、文件已删除、fd 已换」三者的顺序错乱。
    // 这里不需要 accept false：append 只是追加当前段，SegmentManager 的
    // mutex_ 会与裁剪/重开串行化。
    std::unique_lock<std::shared_mutex> maintenance(maintenance_gate_);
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

    // 低层 recover() 也必须进入恢复模式：它重开段文件、重置 LSN 分配器，
    // 若别的线程此刻 append 并提交，恢复随后会把它 Undo 掉（假持久化）。
    // 作用域到此函数结束为止——这里不能长期置位，否则会让后续正常写入
    // 永远被拒。
    //
    // 注意：上层恢复入口 recover(wal, pool)（checkpoint.cpp）**不调用**本
    // 函数——它自己做扫描 + redo + undo，不停写线程、不进维护窗口，只持
    // append_gate 独占（CLR 要靠写线程组提交落盘）。两个入口各自进入恢复
    // 模式，begin_recovery 的 CAS 保证不会嵌套。
    const Status mode = begin_recovery();
    if (!mode.ok()) return Result<Lsn>::Err(mode.error());
    struct RecoveryModeGuard {
        WalEngine* w;
        ~RecoveryModeGuard() { w->end_recovery(); }
    } mode_guard{this};

    // 与 truncate 相同的维护窗口：append_gate 独占 → maintenance 独占。
    // 恢复期间不允许任何事务在「append → apply」中途被重置打断。
    std::unique_lock<std::shared_mutex> txn_gate(registry_->append_gate());
    std::unique_lock<std::shared_mutex> maintenance(maintenance_gate_);
    accepting_.store(false, std::memory_order_release);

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

    accepting_.store(true, std::memory_order_release);
    return Result<Lsn>::Ok(end);
}

}  // namespace wal
