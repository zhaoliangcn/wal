// checkpoint.cpp —— 检查点与 DPT 落盘
#include "wal/checkpoint.h"

#include <algorithm>
#include <cstring>

namespace wal {

namespace {

void put32(std::vector<std::byte>& b, uint32_t v) {
    const auto* p = reinterpret_cast<const std::byte*>(&v);
    b.insert(b.end(), p, p + sizeof(v));
}
void put64(std::vector<std::byte>& b, uint64_t v) {
    const auto* p = reinterpret_cast<const std::byte*>(&v);
    b.insert(b.end(), p, p + sizeof(v));
}
void put8(std::vector<std::byte>& b, uint8_t v) {
    const std::byte x{static_cast<unsigned char>(v)};
    b.push_back(x);
}

uint32_t get32(const std::vector<std::byte>& b, size_t& off) {
    uint32_t v = 0;
    if (off + sizeof(v) > b.size()) return v;
    std::memcpy(&v, b.data() + off, sizeof(v));
    off += sizeof(v);
    return v;
}
uint64_t get64(const std::vector<std::byte>& b, size_t& off) {
    uint64_t v = 0;
    if (off + sizeof(v) > b.size()) return v;
    std::memcpy(&v, b.data() + off, sizeof(v));
    off += sizeof(v);
    return v;
}
uint8_t get8(const std::vector<std::byte>& b, size_t& off) {
    if (off + 1 > b.size()) return 0;
    const uint8_t v = static_cast<unsigned char>(b[off]);
    ++off;
    return v;
}

}  // namespace

Result<std::vector<std::byte>> encode_checkpoint(const CheckpointData& d) {
    std::vector<std::byte> b;
    b.reserve(24 + d.att.size() * 25 + d.dpt.size() * 16);

    put32(b, kCheckpointMagic);
    put32(b, kCheckpointVersion);
    put64(b, d.begin_lsn);
    put32(b, static_cast<uint32_t>(d.att.size()));
    put32(b, static_cast<uint32_t>(d.dpt.size()));

    // ATT 按 txn_id 排序：同样的状态必须序列化成同样的字节。否则同一个
    // 检查点的 body 会因 unordered_map 的遍历顺序而变化，CRC 失去意义，
    // 且「同一个检查点」不再有唯一定义。
    std::vector<uint64_t> txns;
    txns.reserve(d.att.size());
    for (const auto& kv : d.att) txns.push_back(kv.first);
    std::sort(txns.begin(), txns.end());
    for (uint64_t t : txns) {
        const TxnState& st = d.att.at(t);
        put64(b, t);
        put64(b, st.first_lsn);
        put64(b, st.last_lsn);
        put8(b, static_cast<uint8_t>(st.status));
    }

    // DPT 用 std::map（已按 page_id 有序）
    for (const auto& kv : d.dpt) {
        put64(b, kv.first);
        put64(b, kv.second);
    }

    return Result<std::vector<std::byte>>::Ok(std::move(b));
}

Result<CheckpointData> decode_checkpoint(const std::vector<std::byte>& body) {
    if (body.size() < 24) {
        return Result<CheckpointData>::Err(
            "checkpoint body too short: " + std::to_string(body.size()));
    }
    size_t off = 0;
    const uint32_t magic = get32(body, off);
    const uint32_t ver = get32(body, off);
    if (magic != kCheckpointMagic) {
        return Result<CheckpointData>::Err("checkpoint bad magic");
    }
    if (ver != kCheckpointVersion) {
        return Result<CheckpointData>::Err(
            "checkpoint version mismatch: have " + std::to_string(ver) +
            ", want " + std::to_string(kCheckpointVersion));
    }

    CheckpointData d;
    d.begin_lsn = get64(body, off);
    const uint32_t n_txn = get32(body, off);
    const uint32_t n_pages = get32(body, off);

    // 提前校验总长，避免逐条读时越界才发现截断
    const size_t need = off + static_cast<size_t>(n_txn) * 25 +
                        static_cast<size_t>(n_pages) * 16;
    if (body.size() != need) {
        return Result<CheckpointData>::Err(
            "checkpoint length mismatch: have " + std::to_string(body.size()) +
            ", need " + std::to_string(need));
    }

    for (uint32_t i = 0; i < n_txn; ++i) {
        TxnState st;
        const uint64_t tid = get64(body, off);
        st.first_lsn = get64(body, off);
        st.last_lsn = get64(body, off);
        const uint8_t s = get8(body, off);
        if (s > static_cast<uint8_t>(TxnStatus::kAborted)) {
            return Result<CheckpointData>::Err(
                "checkpoint bad txn status " + std::to_string(s) +
                " for txn " + std::to_string(tid));
        }
        st.status = static_cast<TxnStatus>(s);
        d.att[tid] = st;
    }

    for (uint32_t i = 0; i < n_pages; ++i) {
        const PageId pid = get64(body, off);
        const Lsn rec = get64(body, off);
        d.dpt[pid] = rec;
    }

    return Result<CheckpointData>::Ok(std::move(d));
}

DirtyPageTable collect_dpt(const BufferPool& pool) {
    return DirtyPageTable(pool.snapshot_dpt());
}

Result<Lsn> create_checkpoint(WalEngine& wal, BufferPool& pool,
                              const AttProvider& att_provider) {
    if (!wal.is_open()) {
        return Result<Lsn>::Err("create_checkpoint: WAL engine is not open");
    }

    // 1. CHECKPOINT_BEGIN **先于**任何状态采集落日志。
    //
    //    采集 ATT 的时机必须晚于这一步。否则：
    //        t0  采集 ATT —— 事务 T 还不在表里
    //        t1  T 的 BEGIN 落日志，LSN = L < K
    //        t2  append CHECKPOINT_BEGIN，LSN = K
    //    恢复时 Analysis 从 K+1 起扫，扫不到 L；检查点的 ATT 里也没有 T。
    //    → 恢复漏掉 T，不 Undo，**未提交改动留在页上变成可见数据**。
    //    这个窗口覆盖 collect_dpt() 与编码的耗时，不是几条指令的窄缝。
    //    详见 checkpoint.h 的完整推导。
    const Result<Lsn> begin =
        wal.append(RecordType::CHECKPOINT_BEGIN, 0, kNullLsn, {});
    if (!begin.ok()) return Result<Lsn>::Err(begin.error());

    // 2. 现在才采集 ATT + DPT。
    //
    //    DPT 必须在**任何刷盘之前**采集。flush_dirty 会清掉已上报的
    //    rec_lsn，之后再采就只剩还没刷的页，恢复时会漏掉已刷的那部分。
    CheckpointData d;
    d.att = att_provider(wal);
    d.dpt = collect_dpt(pool);
    d.begin_lsn = begin.value();

    // 3. append CHECKPOINT_END（body 里要带上 begin_lsn）
    const Result<std::vector<std::byte>> body = encode_checkpoint(d);
    if (!body.ok()) return Result<Lsn>::Err(body.error());

    const Result<Lsn> end =
        wal.append(RecordType::CHECKPOINT_END, 0, kNullLsn, body.value());
    if (!end.ok()) return Result<Lsn>::Err(end.error());

    // CHECKPOINT_END 必须**先**持久化，然后才允许刷页。
    //
    // 顺序不能反。若先刷页后写 END（或 END 未持久化就刷页），崩溃后 END
    // 里的 DPT 描述的是刷盘**之后**的状态，而页已经写完了——redo 起点算错。
    const Status st = wal.flush(end.value());
    if (!st.ok()) return Result<Lsn>::Err("create_checkpoint: " + st.error());

    // 现在刷脏页。恢复时可以从这条检查点开始，无需重扫全量日志。
    //
    // 注意：这一步会清掉页上的 rec_lsn（已被 FlushResult 上报）。检查点
    // body 里已经记下了刷盘**前**的 DPT，所以不受影响——这正是「先采集、
    // 后刷盘」顺序的意义所在。
    const Result<FlushResult> fr = pool.flush_dirty(wal);
    if (!fr.ok()) return Result<Lsn>::Err(fr.error());

    return Result<Lsn>::Ok(end.value());
}

Result<Lsn> create_checkpoint(WalEngine& wal, BufferPool& pool) {
    return create_checkpoint(
        wal, pool, [](WalEngine& w) { return w.txn_registry().snapshot(); });
}

Result<Lsn> create_checkpoint(WalEngine& wal, BufferPool& pool,
                              const std::map<uint64_t, TxnState>& att) {
    return create_checkpoint(wal, pool,
                             [&att](WalEngine&) { return att; });
}

Result<CheckpointData> find_last_checkpoint(WalEngine& wal, Lsn end_lsn,
                                            bool* found_out) {
    if (found_out != nullptr) *found_out = false;
    if (end_lsn <= 1) return Result<CheckpointData>::Ok(CheckpointData{});

    const Result<std::vector<WalRecord>> recs = wal.scan(1, end_lsn);
    if (!recs.ok()) return Result<CheckpointData>::Err(recs.error());

    CheckpointData last;
    bool found = false;
    for (const WalRecord& r : recs.value()) {
        if (static_cast<RecordType>(r.header.type) != RecordType::CHECKPOINT_END) {
            continue;
        }
        const Result<CheckpointData> d = decode_checkpoint(r.body);
        // 损坏的检查点必须报错，不能静默跳过——那会让调用方以为它拿到了
        // 可用的状态，而实际是从一个错误的起点恢复。早于此的完整检查点
        // 仍是合法候选，故不直接终止恢复，但必须在 error 里说明。
        if (!d.ok()) {
            return Result<CheckpointData>::Err(
                "checkpoint at lsn " + std::to_string(r.header.lsn) +
                " is corrupt: " + d.error());
        }
        last = d.value();
        found = true;
    }
    if (!found) return Result<CheckpointData>::Ok(CheckpointData{});
    if (found_out != nullptr) *found_out = true;
    return Result<CheckpointData>::Ok(std::move(last));
}

// ---------------------------------------------------------------- CheckpointManager

CheckpointManager::CheckpointManager(WalEngine& wal, BufferPool& pool)
    : wal_(wal), pool_(pool) {}

CheckpointManager::~CheckpointManager() {
    // 必须无条件停线程：即使从未 start_periodic()，request_checkpoint()
    // 也可能已按需起过线程。析构一个仍 joinable 的 std::thread 会
    // std::terminate。
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

Status CheckpointManager::request_checkpoint() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (busy_ || pending_) {
            // 不排队：调用方需要知道自己的请求是否被接受。静默排队会让
            // 「检查点太频繁」这种配置错误完全不可见。
            return Status::Err("checkpoint already in progress or pending");
        }
        pending_ = true;
        // 按需起线程：request_checkpoint 必须能单独使用，不能要求调用方先
        // start_periodic()——否则「手动触发一次检查点」这个最基本的用法根本
        // 不存在（worker 无人消费 pending_，wait_for_idle 必然超时）。
        ensure_worker_locked();
    }
    cv_.notify_all();
    return Status::Ok();
}

Status CheckpointManager::wait_for_idle(int timeout_ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    const bool idle = cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                   [this] { return !busy_ && !pending_; });
    if (!idle) return Status::Err("checkpoint did not finish within timeout");
    return Status::Ok();
}

Status CheckpointManager::start_periodic(int interval_ms) {
    if (interval_ms <= 0) {
        return Status::Err("start_periodic: interval must be > 0");
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (started_) return Status::Err("periodic checkpoint already started");
        stop_ = false;
        started_ = true;
        interval_ms_ = interval_ms;
        ensure_worker_locked();
    }
    return Status::Ok();
}

void CheckpointManager::ensure_worker_locked() {
    if (thread_.joinable()) return;
    thread_ = std::thread([this] { worker(); });
}

Status CheckpointManager::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // 不能因为「没开周期模式」就提前返回：request_checkpoint() 已按需
        // 起过线程，提前返回会让线程永远停不下来。
        if (!started_ && !thread_.joinable()) return Status::Ok();
        stop_ = true;
        started_ = false;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    return Status::Ok();
}

void CheckpointManager::worker() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stop_) {
        // 未开启周期模式时长等：只有 request_checkpoint 能唤醒它。
        const int wait_ms = started_ ? interval_ms_ : 1000;
        cv_.wait_for(lock, std::chrono::milliseconds(wait_ms),
                     [this] { return stop_ || pending_; });
        if (stop_) break;
        // 周期模式下即使 pending_ 为空，超时本身也意味着「该做一次了」
        if (!pending_ && !started_) continue;

        pending_ = false;
        busy_ = true;
        lock.unlock();

        // ATT 取自进程内活跃事务表（txn_registry.h）。
        //
        // **不能传空表**：检查点时仍在运行的事务，其 BEGIN 早于检查点，
        // 增量 Analysis 看不到它。若 ATT 也漏了它，恢复就不会 Undo 它，
        // 未提交改动会留在页上变成可见数据（见 txn_registry.h）。
        //
        // 后台线程里绝不能让异常逃逸：逃逸出去会 std::terminate，直接杀掉
        // 整个进程，而调用方只看到「进程莫名崩了」。
        std::string err;
        try {
            const Result<Lsn> r =
                create_checkpoint(wal_, pool_);
            if (!r.ok()) err = r.error();
        } catch (const std::exception& e) {
            err = std::string("checkpoint threw: ") + e.what();
        } catch (...) {
            err = "checkpoint threw a non-std exception";
        }

        lock.lock();
        if (err.empty()) {
            ++completed_;
        } else {
            ++failed_;
            last_error_ = err;
        }
        busy_ = false;
        // 注意：这里**不能** lock.unlock() 再回到 wait_for —— 见头文件
        // 「worker 循环的实现约束」。保持持锁，让 wait_for 自己释放。
        cv_.notify_all();
    }
}

size_t CheckpointManager::checkpoints_completed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return completed_;
}

size_t CheckpointManager::checkpoints_failed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return failed_;
}

std::string CheckpointManager::last_error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_error_;
}

Result<RecoveryReport> recover(WalEngine& wal, BufferPool& pool) {
    RecoveryReport rep;

    // 恢复期间拒绝一切写入 / 截断 / 回收。理由见 wal_engine.h 的
    // begin_recovery()：本函数在下面按 `end = next_lsn()` 判定「崩溃瞬间
    // 仍活跃的事务」，而那个判定在有并发写入时是**错的** —— 一个此刻提交的
    // 事务会被本函数随后 Undo 掉，而它的 commit() 已经返回了 OK。
    //
    // 用 RAII 退出：中途任何 `return Err(...)` 都不会把引擎永久卡在恢复模式。
    const Status mode = wal.begin_recovery();
    if (!mode.ok()) return Result<RecoveryReport>::Err("recover: " + mode.error());
    struct RecoveryModeGuard {
        WalEngine& w;
        ~RecoveryModeGuard() { w.end_recovery(); }
    } mode_guard{wal};

    const Lsn end = wal.next_lsn();
    bool has_ckpt = false;
    const Result<CheckpointData> ck = find_last_checkpoint(wal, end, &has_ckpt);
    if (!ck.ok()) {
        // 损坏的检查点：不能用「退回到从头扫」来掩盖，那会让调用方以为
        // 恢复是干净的。
        return Result<RecoveryReport>::Err(ck.error());
    }

    std::map<uint64_t, TxnState> seed_att;
    DirtyPageTable seed_dpt;
    Lsn start = 1;

    if (has_ckpt) {
        rep.used_checkpoint = true;
        seed_att = ck.value().att;
        seed_dpt = ck.value().dpt;
        // Analysis 从 CHECKPOINT_BEGIN 之后开始：检查点已经快照了 ATT/DPT，
        // 不需要重扫它自己。
        start = ck.value().begin_lsn + 1;
    }

    rep.analysis_start = start;
    rep.active_at_start = seed_att.size();
    rep.dpt_pages_at_start = seed_dpt.size();

    // Analysis：从检查点的 ATT 种子出发，叠加 [start, end) 的增量。
    //
    // 种子必须喂给 analyze_seeded，而不是扫完再合并——否则检查点时正在运行的
    // 事务（其 BEGIN 早于扫描起点）会被判成「BEGIN 不在区间内」→ broken_chains，
    // 于是**每次在有活跃事务时做的检查点都会让恢复失败**。
    const AnalysisResult an = analyze_seeded(wal, seed_att, start, end);
    if (!an.scan_error.empty()) {
        // 增量扫描失败：ATT 残缺（只有种子）。绝不能拿着它继续 Undo——
        // 检查点之后才提交的事务会被一并回滚，已提交数据被静默改回去。
        return Result<RecoveryReport>::Err("recover analysis scan: " +
                                           an.scan_error);
    }
    if (an.broken_chains != 0) {
        // 链断裂意味着日志不完整。此时继续恢复 = 在猜测状态：
        // 比如事务的 BEGIN 已被 truncate 清除，我们不知道该从哪条记录
        // 开始回滚，Undo 会漏掉或错回滚。宁可拒绝，让调用方决定
        // （放宽起点重试、或走日志修复流程）。
        return Result<RecoveryReport>::Err(
            "recover: log chains broken at " + std::to_string(an.broken_chains) +
            " place(s) within [" + std::to_string(start) + ", " +
            std::to_string(end) +
            ") — refusing to recover on a possibly incomplete log");
    }

    // analyze_seeded 已经完成了「种子 ∪ 增量」的合并：种子里的事务 last_lsn
    // 被增量推进，区间内新 BEGIN 的事务被加入，区间内已 COMMIT/ABORT 的被移除。
    // 直接用它，不要再合并一遍——第二遍合并会把「种子里有、区间内没提到」的
    // 事务误当成需要保留（恰好正确），但对「种子里有、区间内已提交」的就会
    // 因为种子副本还在而把它复活成活跃事务，于是 Undo 一个已提交事务。
    std::map<uint64_t, TxnState> att;
    for (const auto& kv : an.active_txns) att[kv.first] = kv.second;

    // DPT = 检查点快照（增量里的 flush_dirty 结果不在这里：只有随检查点
    // 落盘的 DPT 才能作为恢复起点依据），所以只能用检查点的 DPT。
    // redo 起点因此是保守的（可能偏小，多重放）。
    // redo 起点必须**以检查点本身的 LSN 为下界**：
    //
    //     redo_start = min(DPT 中所有 recLSN, CHECKPOINT_BEGIN 的 LSN)
    //
    // 只有 min(DPT) 是不够的：DPT 为空时它得到 kNullLsn，redo 便什么都不做，
    // 于是「检查点之后提交、页未刷盘」的事务被**静默丢弃**——已提交数据丢失。
    // 加上下界后，空 DPT 也能从检查点起重放。
    //
    // 没有任何检查点时无法确定 redo 起点。此时返回 kNullLsn 让 redo 变成
    // no-op 是错的（同样丢数据），而从 1 开始全量重放会把已刷盘的页重复应用
    // （幂等、正确，但 redo 范围退化为整份日志）。选择**显式失败**，让调用方
    // 决定是先建检查点还是显式从 1 重放——而不是替它猜。
    if (!rep.used_checkpoint) {
        return Result<RecoveryReport>::Err(
            "recover: no checkpoint found — redo start point cannot be "
            "determined safely (an empty DPT would make redo a no-op and "
            "silently drop committed data). Create a checkpoint first, or "
            "replay from LSN 1 explicitly.");
    }
    const Lsn dpt_min = compute_redo_start(seed_dpt);
    // 注意 kNullLsn == 0 是最小值，直接 std::min(begin_lsn, dpt_min) 在
    // DPT 为空时会得到 0 → redo 仍是 no-op。所以空 DPT 必须**单独**取
    // 检查点自身的 LSN。
    const Lsn redo_start = (dpt_min == kNullLsn) ? ck.value().begin_lsn
                                                 : std::min(ck.value().begin_lsn, dpt_min);

    AnalysisResult merged;
    // AnalysisResult::active_txns 是 unordered_map（查找按哈希），而这里
    // 汇总是按 txn_id 有序的 map —— 逐条拷过去即可。
    for (const auto& kv : att) merged.active_txns[kv.first] = kv.second;
    merged.max_lsn = kNullLsn;
    for (const auto& kv : att) {
        if (!kv.second.finished() && kv.second.last_lsn != kNullLsn) {
            merged.max_lsn = (merged.max_lsn == kNullLsn)
                                 ? kv.second.last_lsn
                                 : std::max(merged.max_lsn, kv.second.last_lsn);
        }
    }

    const Result<RedoResult> rr = redo(wal, pool, redo_start, end);
    if (!rr.ok()) return Result<RecoveryReport>::Err("recover redo: " + rr.error());
    rep.redo = rr.value();

        // Undo 要写 CLR 与 ABORT —— 恢复自身必须被放行，否则守卫会把恢复自己的
    // 日志也挡掉。作用域是线程局部的，所以同一时刻别的线程依然被拒。
    WalEngine::RecoveryWriterScope undo_writer{wal};
    const Result<UndoResult> ur = undo(wal, pool, merged);
    if (!ur.ok()) return Result<RecoveryReport>::Err("recover undo: " + ur.error());
    rep.undo = ur.value();

    // **必须把已回滚的事务从活跃事务表里清掉。**
    //
    // 恢复期回滚走的是 `undo()`，它用**裸 `wal.append()`** 写 ABORT 记录，并不
    // 经过 `Transaction::abort()`，所以注册表（`TxnRegistry`）里那些事务仍然是
    // active。后果不是「多扫一点日志」：
    //
    //   · 紧接着的检查点会把已 abort 的事务**记成活跃**，下一次恢复又去回滚它
    //     （回滚本身幂等，不损坏数据，但纯属白做，而且报告里的 txns_aborted
    //     会莫名非零）。
    //   · 保留策略拿 ATT 里未完成事务的 `first_lsn` 当回收下界，一个幽灵事务
    //     会**永久钉住 WAL 回收** —— 磁盘一天天涨，而且没有任何报错指认元凶。
    //
    // 正常的崩溃重启换一个进程，注册表自然是空的，所以这个不一致只在
    // 「恢复与登记同进程」时可见 —— 恰恰是管理工具、测试与在线恢复的用法。
    //
    // `att` 里正是崩溃瞬间未提交、因而刚刚被写上 ABORT 的那批事务。
    for (const auto& kv : att) {
        wal.txn_registry().remove(kv.first);
    }

    return Result<RecoveryReport>::Ok(std::move(rep));
}

Result<Lsn> compute_truncate_lsn(WalEngine& wal,
                                 const CheckpointData* last_ckpt) {
    const Lsn end = wal.next_lsn();
    bool has_ckpt = (last_ckpt != nullptr);
    Result<CheckpointData> ck =
        last_ckpt ? Result<CheckpointData>::Ok(*last_ckpt)
                  : find_last_checkpoint(wal, end, &has_ckpt);

    Lsn limit = kNullLsn;
    auto relax = [&limit](Lsn v) {
        if (v != kNullLsn) {
            limit = (limit == kNullLsn) ? v : std::min(limit, v);
        }
    };

    if (ck.ok() && has_ckpt) {
        // 检查点 redo 起点：截断掉它之前的日志，重启时仍可从检查点恢复
        relax(compute_redo_start(ck.value().dpt));
        // 活跃事务的最早 first_lsn：它们要沿 prev_lsn 链回滚
        for (const auto& kv : ck.value().att) {
            if (!kv.second.finished()) relax(kv.second.first_lsn);
        }
    }

    // **有意的不完整**：复制侧（shipper）与备份侧的截断水位未知，
    // 这里只保证「不截断掉本进程仍需要的日志」。复制与备份未实现前，
    // 任何隐式回收都是数据丢失。调用方必须知道这一点。
    return Result<Lsn>::Ok(limit);
}

}  // namespace wal