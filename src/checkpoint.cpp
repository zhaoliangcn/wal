// checkpoint.cpp —— 检查点与 DPT 落盘
#include "wal/checkpoint.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <shared_mutex>

namespace wal {

namespace {

// 检查点分段耗时诊断（WAL_DIAG_CKPT=1）。
//
// 为什么需要它：长稳压测里「检查点变慢」有四种完全不同的病因，从外面只看
// 总耗时无法区分——等独占闸门（写线程hold住共享闸门）、append+快照、
// flush(CHECKPOINT_END)、刷脏页。四者对应四种不同的修法，猜错方向会去优化
// 完全无辜的阶段。构造时读一次环境变量：运行期翻转没有意义。
bool diag_ckpt_timing() {
    static const bool on = std::getenv("WAL_DIAG_CKPT") != nullptr;
    return on;
}

long long ms_since(std::chrono::steady_clock::time_point t0) {
    return static_cast<long long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count());
}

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
    b.reserve(kCheckpointHeaderSize +
              d.att.size() * kCheckpointAttEntrySize +
              d.dpt.size() * kCheckpointDptEntrySize);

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
        // 约束：只有快照时仍未结束的事务才能以 kActive 身份进入 ATT。
        // kActive 却带 commit_lsn 是自相矛盾的（有 COMMIT 记录就不该活跃），
        // 一旦写出，恢复会拿这个条目去 Undo 一个可能已提交的事务——把已
        // 提交数据改回去，且没人会再撤销这次回滚。宁可让检查点写失败。
        if (st.status == TxnStatus::kActive && st.commit_lsn != kNullLsn) {
            return Result<std::vector<std::byte>>::Err(
                "checkpoint ATT txn " + std::to_string(t) +
                " is active but carries commit_lsn " +
                std::to_string(st.commit_lsn));
        }
        put64(b, t);
        put64(b, st.first_lsn);
        put64(b, st.last_lsn);
        put64(b, st.commit_lsn);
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
    if (body.size() < kCheckpointHeaderSize) {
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

    // 提前校验总长，避免逐条读时越界才发现截断。
    // **条目长度必须与此处、编码端、以及本文件顶部的字段顺序三者一致。**
    // ATT 从 25 → 33 字节后，这里若仍按 25 算，n_txn 条目的真实长度会比
    // 校验值大：body.size() != need 会先报「长度不符」；但若 n_txn 恰好被
    // 篡改成更小的值、且 DPT 为 0，则 body 尾部会剩下未消费的字节而校验
    // 通过——这正是「旧 25 字节 ATT 被当成新格式」的入口，必须靠版本 +
    // 精确长度的双重校验堵住。
    const size_t need = off + static_cast<size_t>(n_txn) *
                                  kCheckpointAttEntrySize +
                        static_cast<size_t>(n_pages) *
                                  kCheckpointDptEntrySize;
    if (body.size() != need) {
        return Result<CheckpointData>::Err(
            "checkpoint length mismatch: have " + std::to_string(body.size()) +
            ", need " + std::to_string(need) + " (" + std::to_string(n_txn) +
            " ATT x " + std::to_string(kCheckpointAttEntrySize) + "B + " +
            std::to_string(n_pages) + " DPT x " +
            std::to_string(kCheckpointDptEntrySize) + "B)");
    }

    for (uint32_t i = 0; i < n_txn; ++i) {
        TxnState st;
        const uint64_t tid = get64(body, off);
        st.first_lsn = get64(body, off);
        st.last_lsn = get64(body, off);
        st.commit_lsn = get64(body, off);
        const uint8_t s = get8(body, off);
        if (s > static_cast<uint8_t>(TxnStatus::kAborted)) {
            return Result<CheckpointData>::Err(
                "checkpoint bad txn status " + std::to_string(s) +
                " for txn " + std::to_string(tid));
        }
        st.status = static_cast<TxnStatus>(s);
        // 与编码端同一条约束：active 却带 commit_lsn 的条目自相矛盾。
        if (st.status == TxnStatus::kActive && st.commit_lsn != kNullLsn) {
            return Result<CheckpointData>::Err(
                "checkpoint ATT txn " + std::to_string(tid) +
                " is active but carries commit_lsn " +
                std::to_string(st.commit_lsn));
        }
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

    // 1+2. **CHECKPOINT_BEGIN 的 append、ATT 采集、DPT 采集三者必须在同一次
    //        append_gate 独占区内完成。**
    //
    //    旧顺序是「先 append BEGIN，再取独占闸门采 ATT/DPT」。这留下一个
    //    致命窗口：K = CHECKPOINT_BEGIN 之后、独占闸门真正拿到之前，事务仍可
    //    继续 append UPDATE。分析从 ADV 的种子 last_lsn 继续，而扫描区间是
    //    [K+1, end)——那些「LSN > K 且已被计入种子 last_lsn」的 UPDATE 会被
    //    再扫一遍；种子的 expected_prev 等于这条记录自己的 LSN，于是
    //    `prev_lsn != expected_prev` → **broken_chains**，恢复直接拒绝，
    //    或更糟：被误判后去 Undo。并发检查点用例正是死在这里（[430,485)）。
    //
    //    把 BEGIN 也放进临界区后，快照时刻与 K 严格重合：
    //      · LSN <= K 的改动：已在 ATT/DPT 里，扫描区间 [K+1,end) 看不到它们；
    //      · LSN > K 的改动：不在快照里，由增量 Analysis 覆盖。
    //    两者不再重叠，链校验的 expected_prev 才能成立。
    //
    //    锁序 gate → pool（collect_dpt）→ coordinator（append 内部）。
    //    与 update 的 gate → maintenance/pool、truncate 的 gate → maintenance
    //    一致，无逆序。
    CheckpointData d;
    Lsn begin_lsn = kNullLsn;
    const auto t_start = std::chrono::steady_clock::now();
    const auto t_gate_wait = std::chrono::steady_clock::now();
    {
        std::unique_lock<std::shared_mutex> gate(
            wal.txn_registry().append_gate());
        const Result<Lsn> begin =
            wal.append(RecordType::CHECKPOINT_BEGIN, 0, kNullLsn, {});
        if (!begin.ok()) return Result<Lsn>::Err(begin.error());
        begin_lsn = begin.value();

        // DPT 必须在**任何刷盘之前**采集。flush_dirty 会清掉已上报的
        // rec_lsn，之后再采就只剩还没刷的页，恢复时会漏掉已刷的那部分。
        d.att = att_provider(wal);
        d.dpt = collect_dpt(pool);
    }
    d.begin_lsn = begin_lsn;
    const long long ms_gate = ms_since(t_gate_wait);

    // 3. append CHECKPOINT_END（body 里要带上 begin_lsn）
    const Result<std::vector<std::byte>> body = encode_checkpoint(d);
    if (!body.ok()) return Result<Lsn>::Err(body.error());

    const Result<Lsn> end =
        wal.append(RecordType::CHECKPOINT_END, 0, kNullLsn, body.value());
    if (!end.ok()) return Result<Lsn>::Err(end.error());
    const long long ms_append_end = ms_since(t_gate_wait) - ms_gate;

    // CHECKPOINT_END 必须**先**持久化，然后才允许刷页。
    //
    // 顺序不能反。若先刷页后写 END（或 END 未持久化就刷页），崩溃后 END
    // 里的 DPT 描述的是刷盘**之后**的状态，而页已经写完了——redo 起点算错。
    const Status st = wal.flush(end.value());
    if (!st.ok()) return Result<Lsn>::Err("create_checkpoint: " + st.error());
    const long long ms_flush_end = ms_since(t_gate_wait) - ms_gate - ms_append_end;

    // 现在刷脏页。恢复时可以从这条检查点开始，无需重扫全量日志。
    //
    // 注意：这一步会清掉页上的 rec_lsn（已被 FlushResult 上报）。检查点
    // body 里已经记下了刷盘**前**的 DPT，所以不受影响——这正是「先采集、
    // 后刷盘」顺序的意义所在。
    const Result<FlushResult> fr = pool.flush_dirty(wal);
    if (!fr.ok()) return Result<Lsn>::Err(fr.error());

    if (diag_ckpt_timing()) {
        // 四段耗时，逐段对应一种病因（见 diag_ckpt_timing 的说明）。
        std::fprintf(stderr,
                     "[ckpt] total=%lldms gate=%lldms append_end=%lldms "
                     "flush_end=%lldms flush_dirty=%lldms pages=%zu\n",
                     ms_since(t_start), ms_gate, ms_append_end, ms_flush_end,
                     ms_since(t_gate_wait) - ms_gate - ms_append_end -
                         ms_flush_end,
                     fr.value().pages_written);
        std::fflush(stderr);
    }

    return Result<Lsn>::Ok(end.value());
}

Result<Lsn> create_checkpoint(WalEngine& wal, BufferPool& pool) {
    return create_checkpoint(
        wal, pool,
        // 调用时 create_checkpoint 已持有 append_gate 独占锁，不能再走
        // snapshot()（同一线程对 std::shared_mutex 重复加锁会死锁）。
        [](WalEngine& w) { return w.txn_registry().snapshot_locked(); });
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

    // 流式扫描：本函数面对的是 [1, end)——可能覆盖整份日志。全量物化所有
    // 记录只为挑出检查点，是 O(日志长度) 的内存峰值；这里只保留最后一条
    // 完整检查点的解码结果。
    CheckpointData last;
    bool found = false;
    // 损坏的检查点不能直接让「更早的完整检查点」失效。按 LSN 升序扫描时，
    // 一条损坏的 CHECKPOINT_END 之后若又出现完整的检查点，后者仍是最新可用
    // 状态；若一直没出现，则早于损坏点的完整检查点仍是合法候选——它的
    // ATT/DPT 是自包含的，从它起重放只是多重放一段，不会丢数据。
    //
    // 只有「有损坏且从头到尾没有一条完整检查点」时才报错，避免把损坏
    // 伪装成「从未有过检查点」（那会让调用方从 1 开始或误判为空库）。
    std::string first_decode_error;
    const Result<size_t> n = wal.scan_stream(
        1, end_lsn,
        [&](const WalRecord& r) -> Status {
            if (static_cast<RecordType>(r.header.type) !=
                RecordType::CHECKPOINT_END) {
                return Status::Ok();
            }
            const Result<CheckpointData> d = decode_checkpoint(r.body);
            if (!d.ok()) {
                if (first_decode_error.empty()) {
                    first_decode_error =
                        "checkpoint at lsn " + std::to_string(r.header.lsn) +
                        " is corrupt: " + d.error();
                }
                return Status::Ok();   // 保留此前（或之后）发现的完整检查点
            }
            last = d.value();
            found = true;
            return Status::Ok();
        });
    if (!n.ok()) return Result<CheckpointData>::Err(n.error());

    if (!found && !first_decode_error.empty()) {
        return Result<CheckpointData>::Err(first_decode_error);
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

    // begin_recovery 只挡**新**的 append（含裸 append：恢复模式下任何线程的
    // append 都被拒），但挡不住已经越过检查、正在「append → apply」途中的
    // 事务。所以还要持 append_gate **独占**：等所有在途 update/commit/abort
    // 走完（它们持共享闸门），此后到恢复结束前不可能有任何事务性写入。
    //
    // Undo 写 CLR 走的是裸 wal.append()，它不取 append_gate（只取
    // maintenance 共享），因此在独占闸门内调用不会自死锁。锁序
    // gate → pool/coordinator 与 update/commit/truncate 一致，无逆序。
    //
    // 注意与低层 WalEngine::recover() 的分工：那边持的是 append_gate +
    // maintenance 双独占（因为它要停写线程、重开段文件、重置分配器）；
    // 本函数不停写线程——恢复恰恰需要写线程把 CLR 组提交刷盘——所以只持
    // append_gate 独占。
    std::unique_lock<std::shared_mutex> txn_gate(wal.txn_registry().append_gate());

    // 在取 end 快照**之前**把 ring 里已 push 的记录全部刷到段文件。
    // Analysis 的 scan 读的是磁盘：一条已 append、未落盘的记录会被判成
    // 「record missing」，链校验失败 → 恢复拒绝。先排空再快照，磁盘可见性
    // 与 end 严格一致。
    {
        const Lsn pending = wal.next_lsn();
        if (pending > 1) {
            const Status drained = wal.flush(pending - 1);
            if (!drained.ok()) {
                return Result<RecoveryReport>::Err(
                    "recover: cannot make in-flight records durable: " +
                    drained.error());
            }
        }
    }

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

Status truncate_wal(WalEngine& wal, BufferPool& pool, Lsn lsn) {
    // kNullLsn 会被 WalEngine::truncate 拒绝，这里提前一步给出更直接的错误。
    if (lsn == kNullLsn) {
        return Status::Err(
            "truncate_wal: refusing kNullLsn/0 — it would erase the entire "
            "WAL (including the checkpoint)");
    }

    // 1. 先把所有脏页落盘。此刻 WAL 完整：任何脏页的 page_lsn 都能被刷到
    //    对应的 durable 位置。截断之后这条前提消失（引用的记录可能已删）。
    const Result<FlushResult> fr = pool.flush_dirty(wal);
    if (!fr.ok()) {
        return Status::Err("truncate_wal: flush before truncate failed: " +
                           fr.error());
    }

    // 2. 截断（内部持 append_gate 独占 + 维护窗口，跨 stop→truncate→reset→start）
    const Status st = wal.truncate(lsn);
    if (!st.ok()) return Status::Err("truncate_wal: " + st.error());

    // 3. 回绕页缓存元数据。理论上第 1 步之后没有脏页；但 flush 与 truncate
    //    取闸门之间存在窄缝，并发 update 可能在缝里弄脏页。先重试一次
    //    flush + rewind；仍失败则显式报错——带着旧纪元 page_lsn 的脏页
    //    既不能刷（WAL-before-page 的水位语义已失效）也不能清（等于无日志
    //    写页），只能让调用方决定。
    Status rw = pool.handle_lsn_rewind();
    if (!rw.ok()) {
        const Result<FlushResult> fr2 = pool.flush_dirty(wal);
        if (!fr2.ok()) {
            return Status::Err("truncate_wal: post-truncate flush failed: " +
                               fr2.error());
        }
        rw = pool.handle_lsn_rewind();
    }
    if (!rw.ok()) return Status::Err("truncate_wal: " + rw.error());
    return Status::Ok();
}

Result<Lsn> compute_truncate_lsn(WalEngine& wal,
                                 const CheckpointData* last_ckpt) {
    const Lsn end = wal.next_lsn();
    bool has_ckpt = (last_ckpt != nullptr);
    Result<CheckpointData> ck =
        last_ckpt ? Result<CheckpointData>::Ok(*last_ckpt)
                  : find_last_checkpoint(wal, end, &has_ckpt);

    // **不能把「读检查点失败」当成「没有检查点」。** 后者会静默返回 0，
    // 调用方随后 truncate(0) 就把整份 WAL（含唯一可用的检查点）删光。
    if (!ck.ok()) {
        return Result<Lsn>::Err("compute_truncate_lsn: " + ck.error());
    }

    // 真的没有检查点：返回 kNullLsn 表示「无水位，不截断任何东西」。
    // 与 C8 的接口语义一致；SegmentManager::truncate 会显式拒绝 kNullLsn。
    if (!has_ckpt) return Result<Lsn>::Ok(kNullLsn);

    Lsn limit = kNullLsn;
    auto relax = [&limit](Lsn v) {
        if (v != kNullLsn) {
            limit = (limit == kNullLsn) ? v : std::min(limit, v);
        }
    };

    // 检查点 redo 起点：截断掉它之前的日志，重启时仍可从检查点恢复。
    //
    // **DPT 为空时必须退到检查点自身的 LSN**，理由与 recover() 完全相同
    //（见 checkpoint.cpp 里 redo_start 的推导）：DPT 为空时
    // compute_redo_start 返回 kNullLsn，若照原样忽略，limit 会保持 0，
    // 调用方一 truncate(0) 就清空整份 WAL。这是一条已运行证实的清库路径。
    relax(compute_redo_start(ck.value().dpt));
    if (limit == kNullLsn && ck.value().begin_lsn != kNullLsn) {
        relax(ck.value().begin_lsn);
    }
    // 活跃事务的最早 first_lsn：它们要沿 prev_lsn 链回滚
    for (const auto& kv : ck.value().att) {
        if (!kv.second.finished()) relax(kv.second.first_lsn);
    }

    // 有检查点却推导不出任何水位（例如手工构造的 CheckpointData 里
    // begin_lsn 也是 kNullLsn）：显式失败，绝不返回 0 让调用方误截断。
    if (limit == kNullLsn) {
        return Result<Lsn>::Err(
            "compute_truncate_lsn: checkpoint has empty DPT and no begin_lsn; "
            "safe truncate watermark cannot be determined (refusing to "
            "return 0, which would erase the whole WAL)");
    }

    // **有意的不完整**：复制侧（shipper）与备份侧的截断水位未知，
    // 这里只保证「不截断掉本进程仍需要的日志」。复制与备份未实现前，
    // 任何隐式回收都是数据丢失。调用方必须知道这一点。
    return Result<Lsn>::Ok(limit);
}

}  // namespace wal