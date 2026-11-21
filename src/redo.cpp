// redo.cpp —— ARIES Redo 与 Undo
#include "wal/redo.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

namespace wal {

namespace {

// 环境变量读取。Windows 上 std::getenv 会触发 MSVC 的弃用告警，走 getenv_s；
// 与 buffer_pool.cpp 的 env_set 同一套做法，但这里需要值而不只是「是否设置」。
std::string env_str(const char* name) {
#ifdef _WIN32
    char buf[64] = {0};
    size_t sz = 0;
    if (getenv_s(&sz, buf, sizeof(buf), name) == 0 && sz > 0) return buf;
    return {};
#else
    const char* v = std::getenv(name);
    return (v != nullptr) ? std::string(v) : std::string();
#endif
}

UndoVerify parse_policy(const std::string& v) {
    if (v == "off" || v == "0") return UndoVerify::kOff;
    if (v == "warn") return UndoVerify::kWarn;
    // 认不出来的值一律按 strict 处理：这是「更强」的方向，误配不会放松防线。
    return UndoVerify::kStrict;
}

// 进程内累计的不符次数（观测用：测试断言「确实抓到了」）。
std::atomic<size_t> g_mismatches{0};

// 只把前 16 字节打进错误信息：完整的 4KB 差异没有诊断价值，反而淹没现场。
std::string hex_head(const std::vector<std::byte>& v) {
    static const char* kHex = "0123456789abcdef";
    std::string s;
    const size_t n = std::min<size_t>(v.size(), 16);
    for (size_t i = 0; i < n; ++i) {
        const unsigned b = static_cast<unsigned>(v[i]);
        s.push_back(kHex[b >> 4]);
        s.push_back(kHex[b & 0xF]);
    }
    if (v.size() > n) s += "...";
    return s;
}

// Undo 链遍历的窗口预读（roadmap 2.3）。
//
// 旧实现每走一步就 `wal.scan(cur, cur+1)`：一次 open + 两次 pread + 一次
// close。链是**反向随机跳转**（cur = prev_lsn），所以 I/O 天然碎；一个改了
// 一万行的事务回滚就要几万次系统调用。
//
// 这里改成按**窗口**读：一次 read_range_stream 覆盖 [cur-W+1, cur] 的全部
// 记录，在内存里按 LSN 查表；链 LSN 严格递减，所以窗口只需向后开。窗口内会
// 含别的事务的记录（同一 LSN 区间内交错）——这是有意的代价，用一点内存换掉
// 每步一次的随机 I/O。内存上界是一个窗口的字节数，**与链长无关**，不像
// 「整段物化」那样把日志长度变成内存峰值。
//
// 正确性不受影响：窗口只是取数的粒度，链的判定（CLR 跳过、BEGIN 无动作、
// 缺失即报错）逐条照旧。
constexpr size_t kUndoWindow = 256;

class ChainReader {
public:
    ChainReader(const WalEngine& wal, uint64_t txn_id)
        : wal_(wal), txn_id_(txn_id) {}

    // 返回 lsn 处的记录。指针在下一次 at() 之前有效（窗口重填会清表）。
    // 记录不存在（日志被截断 / 链断裂）返回错误——绝不返回 nullptr 让
    // 调用方「跳过」，那会把回滚不完整伪装成成功。
    Result<const WalRecord*> at(Lsn lsn) {
        if (lsn >= lo_ && lsn < hi_) {
            const auto it = win_.find(lsn);
            if (it != win_.end()) return Result<const WalRecord*>::Ok(&it->second);
            return Result<const WalRecord*>::Err(missing(lsn));
        }
        const Status st = fill(lsn);
        if (!st.ok()) return Result<const WalRecord*>::Err(st.error());
        const auto it = win_.find(lsn);
        if (it == win_.end()) return Result<const WalRecord*>::Err(missing(lsn));
        return Result<const WalRecord*>::Ok(&it->second);
    }

private:
    std::string missing(Lsn lsn) const {
        return "undo: record missing at lsn " + std::to_string(lsn) +
               " (txn " + std::to_string(txn_id_) + ")";
    }

    Status fill(Lsn lsn) {
        // LSN 0 是 kNullLsn（「无记录」），记录从 1 开始。
        const Lsn hi = lsn + 1;
        const Lsn lo =
            (hi > static_cast<Lsn>(kUndoWindow)) ? (hi - kUndoWindow) : 1;
        win_.clear();
        lo_ = lo;
        hi_ = hi;
        const Result<size_t> n = wal_.scan_stream(
            lo, hi, [this](const WalRecord& r) {
                win_.emplace(r.header.lsn, r);
                return Status::Ok();
            });
        if (!n.ok()) return Status::Err(n.error());
        return Status::Ok();
    }

    const WalEngine& wal_;
    uint64_t txn_id_;
    std::unordered_map<Lsn, WalRecord> win_;
    // 当前窗口覆盖的 LSN 半开区间 [lo_, hi_)。初始为空区间。
    Lsn lo_{1};
    Lsn hi_{1};
};

// 刷脏的触发条件：**本次调用自己改脏**的页达到池容量。
//
// 旧实现按「处理了多少条记录」计数（阈值 = capacity），于是同一个页上改
// 1000 次会刷 60 多次盘——doublewrite 之后每次刷盘是 3 次 fsync（roadmap
// 1.3 的代价，2.3 要还回去的就是这部分）。真正会导致 `buffer pool
// exhausted` 的条件只有一个：脏页占满了全部帧（evict_one_locked 只能驱逐
// 干净页，见 buffer_pool.cpp）。按脏页数触发既保住安全边界，也不再为
// 「同一页的重复修改」付无谓的 fsync。
//
// `applied_since_flush` 不能省。池里的脏页不一定是我们弄脏的：recLSN 路径
// 与测试会把页预先标脏，而这些页的 page_lsn 可以高于 WAL 末尾（人工构造的
// 场景）。此时 flush_dirty 会为一个永不出现的位置等 durable——旧实现的
// `since_flush == 0` 提前返回恰好绕开了它，2.3 去掉计数器时不能连这条语义
// 一起丢。只刷自己改脏的页，语义也更准确：本次调用不负责别人的脏页。
bool need_flush(const BufferPool& pool, size_t applied_since_flush) {
    return applied_since_flush != 0 &&
           pool.dirty_count() >= pool.capacity();
}

}  // namespace

UndoVerify undo_verify_policy() noexcept {
    // 只解析一次：策略是进程级常量，逐条日志解析环境变量不值得。
    static const UndoVerify policy = parse_policy(env_str("WAL_UNDO_VERIFY"));
    return policy;
}

size_t undo_verify_mismatches() noexcept { return g_mismatches.load(); }

Result<Lsn> undo_change(BufferPool& pool, WalEngine& wal, uint64_t txn_id,
                        Lsn prev_lsn, const DataChange& c,
                        const std::vector<std::byte>& rec_body) {
    const UndoVerify policy = undo_verify_policy();

    // ---- 1) 校验（必须在写 CLR 之前，理由见 redo.h）----
    // after-image 为空（DELETE 形态）时没有「应该还在」的值可比，
    // 详见 redo.h 的边界说明：跳过校验，行为与旧实现一致。
    if (policy != UndoVerify::kOff && !c.new_value.empty()) {
        const Result<std::vector<std::byte>> cur =
            pool.peek_bytes(c.page_id, c.offset_in_page, c.new_value.size());
        if (!cur.ok()) return Result<Lsn>::Err(cur.error());

        if (cur.value() != c.new_value) {
            ++g_mismatches;
            std::string msg =
                "undo: 页 " + std::to_string(c.page_id) + " 偏移 " +
                std::to_string(c.offset_in_page) + " 长度 " +
                std::to_string(c.new_value.size()) + " 的当前值 " +
                hex_head(cur.value()) + " 不等于待回滚记录的 after-image " +
                hex_head(c.new_value) + "（txn " + std::to_string(txn_id) +
                "）。这段字节在 loser 之后被别的写碰过——无锁事务与已提交"
                "事务写了同一区间，或日志里的 before-image 本身就是陈旧读。"
                "继续回滚会覆盖掉不属于该事务的值，因此不写 CLR、不改页。";
            if (policy == UndoVerify::kStrict) return Result<Lsn>::Err(msg);
            std::fprintf(stderr, "WARN %s\n", msg.c_str());
            std::fflush(stderr);
        }
    }

    // ---- 2) 写 CLR ----
    const Result<Lsn> clr =
        wal.append(RecordType::CLR, txn_id, prev_lsn, rec_body);
    if (!clr.ok()) return Result<Lsn>::Err(clr.error());

    // ---- 3) 应用 before-image（page_lsn 取 CLR 的 LSN）----
    const Status st = apply_change(pool, c, clr.value(), /*undo_action=*/true);
    if (!st.ok()) return Result<Lsn>::Err(st.error());
    return clr;
}

Lsn compute_redo_start(const DirtyPageTable& dpt) {
    Lsn start = kNullLsn;
    for (const auto& kv : dpt) {
        if (kv.second != kNullLsn) {
            start = (start == kNullLsn) ? kv.second : std::min(start, kv.second);
        }
    }
    return start;
}

Status apply_change(BufferPool& pool, const DataChange& c, Lsn lsn,
                    bool undo_action) {
    const auto& img = undo_action ? c.old_value : c.new_value;
    if (img.empty() && !undo_action) {
        // DELETE 的 after-image 为空：整段被删。此处不做截断——
        // 完整的行级删除语义需上层定义，见 design 7.9。
        return pool.mark_dirty(c.page_id, lsn);
    }
    if (img.empty()) return Status::Ok();   // undo 无可恢复字节：原为 no-op

    // 页内容的变更必须走 apply_bytes：「取页 → memcpy → 标脏」在同一次
    // 池锁临界区内完成。原先这里是 fetch → 锁外 memcpy → mark_dirty，
    // 与 flush_dirty 锁内的整页读并发，会把撕裂页写进磁盘。
    return pool.apply_bytes(c.page_id, c.offset_in_page, img.data(),
                            img.size(), lsn);
}

Result<RedoResult> redo(WalEngine& wal, BufferPool& pool, Lsn start_lsn,
                        Lsn end_lsn) {
    RedoResult res;
    if (start_lsn == kNullLsn || start_lsn >= end_lsn) {
        return Result<RedoResult>::Ok(std::move(res));
    }

    // **工作集可能大于池容量。** 旧实现在整段 redo 期间从不刷页；一旦脏页
    // 数达到 capacity，acquire_locked 会因为「所有帧都被 pin 或脏」而返回
    // buffer pool exhausted，恢复直接失败（已运行证实 T3：capacity=4、
    // 10 个不同页的 UPDATE）。这里按脏页数分批刷（见 need_flush）：flush_dirty
    // 之后页变干净，后续 acquire 可以驱逐它们。
    //
    // 恢复期中途刷页是正确的：这些记录本来就是从磁盘 scan 出来的，
    // flush_dirty 仍会保证 WAL-before-page；崩溃只会让 redo 从头再重放
    //（重放幂等），不会出现「页比日志新」。
    // 本函数自己改脏的页数（上次刷脏之后）。见 need_flush 的说明：池里的
    // 脏页未必是我们弄脏的，收尾刷盘只负责自己那一份。
    size_t applied_since_flush = 0;
    auto flush_batch = [&](std::string* err) -> bool {
        // 没改脏就没有要落的页：这一次调用不负责清理别人留下的脏页
        // （它们可以带高于 WAL 末尾的 page_lsn，见 need_flush 的说明）。
        if (applied_since_flush == 0) return true;
        const Result<FlushResult> fr = pool.flush_dirty(wal);
        if (!fr.ok()) {
            *err = fr.error();
            return false;
        }
        applied_since_flush = 0;
        return true;
    };

    // 流式重放：恢复面对的可能是整份日志，全量物化是 O(日志长度) 的内存
    // 峰值。逐条交给本 lambda，分批刷脏由脏页数控制（need_flush）。
    const Result<size_t> n = wal.scan_stream(
        start_lsn, end_lsn,
        [&](const WalRecord& rec) -> Status {
            const auto type = static_cast<RecordType>(rec.header.type);
            const bool is_clr = (type == RecordType::CLR);
            if (type != RecordType::UPDATE && type != RecordType::INSERT &&
                type != RecordType::DELETE && !is_clr) {
                return Status::Ok();
            }
            ++res.scanned;
            if (is_clr) ++res.clr_seen;

            const Result<DataChange> c = decode_data_change(rec.body);
            if (!c.ok()) return Status::Err(c.error());
            // 非 CLR 的记录必须是等长更新，否则 undo 会留下残留字节
            if (!is_clr) {
                const Status v = validate_update_lengths(c.value());
                if (!v.ok()) return v;
            }

            // 幂等判据。必须先看 page_lsn 再决定是否应用。
            // 用只读访问器而不是 fetch + 锁外裸读：后者与 apply_bytes 锁内写
            // page_lsn 构成 data race（撕裂读），fetch 还有一次无谓的载入
            // 副作用。未缓存页得到 kNullLsn → 重放：这是正确的——page_lsn
            // 不持久化（PageTrailer 的说明：LSN 回绕后盘上旧值会让判据撒谎），
            // 而redo 从 redo_start 升序盲重放本身就是幂等的。
            const Result<Lsn> probe = pool.page_lsn(c.value().page_id);
            if (!probe.ok()) return Status::Err(probe.error());

            if (probe.value() >= rec.header.lsn) {
                ++res.skipped;
                return Status::Ok();
            }

            // CLR 重放 before-image：它记录的是已完成的回滚动作
            //
            // 先判刷脏再应用：apply_change 自己要向池申请帧，等它返回再刷
            // 就晚了（此刻已 exhausted）。脏页达到容量时才刷，见 need_flush。
            if (need_flush(pool, applied_since_flush)) {
                std::string err;
                if (!flush_batch(&err)) return Status::Err(err);
            }
            const Status st =
                apply_change(pool, c.value(), rec.header.lsn, is_clr);
            if (!st.ok()) return st;
            ++applied_since_flush;
            ++res.applied;
            if (is_clr) ++res.clr_applied;
            return Status::Ok();
        });
    if (!n.ok()) return Result<RedoResult>::Err(n.error());

    // 收尾刷盘：这次 redo 改过的页必须已落盘（没改过就无事可做——
    // flush_batch 自己会跳过，见上面的 applied_since_flush 说明）。
    std::string err;
    if (!flush_batch(&err)) return Result<RedoResult>::Err(err);
    return Result<RedoResult>::Ok(std::move(res));
}

Result<size_t> undo_transaction(WalEngine& wal, BufferPool& pool,
                                uint64_t txn_id, Lsn last_lsn,
                                size_t* clrs_written, Lsn* last_written,
                                bool skip_past_clr) {
    Lsn cur = last_lsn;
    Lsn undo_next = kNullLsn;
    size_t undone = 0;
    size_t clrs = 0;
    // Undo 的工作集同样可能超过池容量（一个事务改过的页数 > 帧数）。
    // 与 redo 一样按**脏页数**分批刷（need_flush），而不是按处理条数——
    // 否则同一个页上回滚 1000 条就要刷 60 多次，每次 3 个 fsync。
    // 该事务最后一条「已写入」的记录。ABORT 的 prev_lsn 要指向它，
    // 而不是回滚前的 last_lsn——因为回滚期间已经追加了若干 CLR。
    Lsn tail = last_lsn;

    // 本函数自己改脏的页数（上次刷脏之后）。见 need_flush。
    size_t applied_since_flush = 0;

    // 链遍历走窗口预读（roadmap 2.3）：旧实现每步一次 scan(cur, cur+1)，
    // 一次 open + 两次 pread + 一次 close，回滚一个大事务就是几万次系统调用。
    ChainReader reader(wal, txn_id);

    while (cur != kNullLsn) {
        const Result<const WalRecord*> found = reader.at(cur);
        if (!found.ok()) return Result<size_t>::Err(found.error());
        const WalRecord& rec = *found.value();
        const auto type = static_cast<RecordType>(rec.header.type);

        if (type == RecordType::CLR) {
            // CLR 的 prev_lsn 即 undo_next_lsn。
            // skip_past_clr=false（运行时 abort）时**到此为止**：链上更早的
            // 部分已被本次运行内的回滚处理过，再往前会把正确旧值覆盖成
            // 更旧的旧值。
            if (!skip_past_clr) break;
            undo_next = rec.header.prev_lsn;
            cur = undo_next;
            continue;
        }
        if (type == RecordType::COMMIT || type == RecordType::ABORT) {
            return Result<size_t>::Err(
                "undo: txn " + std::to_string(txn_id) +
                " reached COMMIT/ABORT at lsn " + std::to_string(cur));
        }
        if (type == RecordType::BEGIN ||
            type == RecordType::CHECKPOINT_BEGIN ||
            type == RecordType::CHECKPOINT_END) {
            // BEGIN 在 prev_lsn 链上且 body 为空，无可回滚的动作。
            // 直接按它的 prev_lsn 继续——**不能**拿去 decode_data_change，
            // 那会把「正常记录」误判成「损坏记录」而报错。
            undo_next = rec.header.prev_lsn;
            cur = undo_next;
            continue;
        }

        const Result<DataChange> c = decode_data_change(rec.body);
        if (!c.ok()) return Result<size_t>::Err(c.error());
        const Status v = validate_update_lengths(c.value());
        if (!v.ok()) return Result<size_t>::Err(v.error());

        undo_next = rec.header.prev_lsn;

        // 一条语句完成「校验 → 写 CLR → 应用页」。三步的顺序是不变量，
        // 因此不在这里展开（见 redo.h 的 undo_change 说明）。
        //
        // CLR 先于页写：page_lsn = CLR 的 LSN，flush_dirty 会把 WAL 刷到
        // CLR 的位置才写页——CLR 的持久化由 WAL-before-page 自动保证。
        if (need_flush(pool, applied_since_flush)) {
            const Result<FlushResult> fr = pool.flush_dirty(wal);
            if (!fr.ok()) return Result<size_t>::Err(fr.error());
            applied_since_flush = 0;
        }
        const Result<Lsn> clr =
            undo_change(pool, wal, txn_id, undo_next, c.value(), rec.body);
        if (!clr.ok()) return Result<size_t>::Err(clr.error());
        ++applied_since_flush;
        ++clrs;
        tail = clr.value();
        // 每写一条 CLR 就刷新输出参数：回滚可能**中途失败**（页读不出、
        // 链断裂）。调用方（Transaction::abort）要把这个位置写回 ATT 的
        // last_lsn，否则回滚期间拍的检查点会记下过时的起点，恢复时重复
        // 回滚已经回滚过的记录。只在函数末尾赋值会让错误路径拿不到它。
        if (last_written != nullptr) *last_written = tail;
        ++undone;

        cur = undo_next;
    }

    if (clrs_written != nullptr) *clrs_written = clrs;
    if (last_written != nullptr) *last_written = tail;
    return Result<size_t>::Ok(undone);
}

namespace {

// Undo 队列的一项：一条**待回滚**的原始数据记录。
// body 保留原样——CLR 会带上同一个 body（重放时解出 before-image）。
struct UndoItem {
    Lsn lsn;          // 原记录的 LSN（全局排序键）
    uint64_t txn_id;
    Lsn prev_lsn;     // 原记录的 prev_lsn（= CLR 的 undo_next_lsn）
    std::vector<std::byte> body;
};

// 沿单个事务的 prev_lsn 链收集全部待回滚记录（不应用、不写 CLR）。
// 与 undo_transaction(skip_past_clr=true) 的遍历规则一致：
//   · CLR → 跳到它的 undo_next_lsn（prev_lsn 复用）
//   · BEGIN / 检查点 → 空动作，按 prev_lsn 继续
//   · COMMIT / ABORT / 记录缺失 → 报错
Result<std::vector<UndoItem>> collect_undo_chain(WalEngine& wal,
                                                 uint64_t txn_id,
                                                 Lsn last_lsn) {
    std::vector<UndoItem> items;
    Lsn cur = last_lsn;
    ChainReader reader(wal, txn_id);
    while (cur != kNullLsn) {
        const Result<const WalRecord*> found = reader.at(cur);
        if (!found.ok()) return Result<std::vector<UndoItem>>::Err(found.error());
        const WalRecord& rec = *found.value();
        const auto type = static_cast<RecordType>(rec.header.type);
        if (type == RecordType::CLR) {
            cur = rec.header.prev_lsn;   // undo_next_lsn
            continue;
        }
        if (type == RecordType::COMMIT || type == RecordType::ABORT) {
            return Result<std::vector<UndoItem>>::Err(
                "undo: txn " + std::to_string(txn_id) +
                " reached COMMIT/ABORT at lsn " + std::to_string(cur));
        }
        if (type == RecordType::BEGIN ||
            type == RecordType::CHECKPOINT_BEGIN ||
            type == RecordType::CHECKPOINT_END) {
            cur = rec.header.prev_lsn;
            continue;
        }
        UndoItem it;
        it.lsn = rec.header.lsn;
        it.txn_id = txn_id;
        it.prev_lsn = rec.header.prev_lsn;
        it.body = rec.body;
        items.push_back(std::move(it));
        cur = rec.header.prev_lsn;
    }
    return Result<std::vector<UndoItem>>::Ok(std::move(items));
}

}  // namespace

Result<UndoResult> undo(WalEngine& wal, BufferPool& pool,
                        const AnalysisResult& analysis) {
    UndoResult res;

    // **所有loser的回滚动作按全局 LSN 降序交错执行**（ARIES 标准 Undo 顺序），
    // 不再「逐个事务完整回滚」。原因（M7）：两个未提交事务写过同一字节时，
    // 逐个回滚会把时序压扁——T1 的记录 (10, X→Y) 与 T2 的记录 (20, Y→Z)、
    // T1 的 (30, Z→W) 若按「T1 整链、再 T2」回滚，最终值是 T2 的
    // before-image Y；按全局降序回滚则得到 X——即最早那条 loser 更新之前
    // 的状态，与「把 loser 的改动从历史里减掉」的语义一致。
    //
    // 残余约束（无法由实现消除）：无锁事务（构造时不传 LockManager）与
    // **已提交**事务写过同一字节时，loser 的 before-image 仍会覆盖 winner
    // 的值——严格 2PL 下不存在这种交错，全局排序救不了「读到的就是脏值」。
    // 见 transaction.h：无锁模式仅供单线程 / 区间不相交场景。
    //
    // 但这不再是**静默**损坏：每条回滚都过 undo_change，它在写 CLR 之前
    // 校验页上仍是该记录的 after-image，不符即报错且**不写 CLR**（UndoVerify）。
    // 校验若放在写 CLR 之后，一条永远无法应用的 CLR 会留在日志里，下一次
    // 恢复的 redo 会无条件重放它，把被拒绝的覆盖换个时间点补上。
    std::vector<UndoItem> queue;
    for (const auto& kv : analysis.active_txns) {
        if (kv.second.finished() || kv.second.last_lsn == kNullLsn) continue;
        const Result<std::vector<UndoItem>> chain =
            collect_undo_chain(wal, kv.first, kv.second.last_lsn);
        if (!chain.ok()) return Result<UndoResult>::Err(chain.error());
        queue.insert(queue.end(), chain.value().begin(), chain.value().end());
    }
    std::sort(queue.begin(), queue.end(),
              [](const UndoItem& a, const UndoItem& b) { return a.lsn > b.lsn; });

    // 每个事务「最后一条 CLR」的 LSN（ABORT 的 prev_lsn 依据，见下）。
    std::unordered_map<uint64_t, Lsn> tail_by_txn;

    // 本函数自己改脏的页数（上次刷脏之后）。见 need_flush。
    size_t applied_since_flush = 0;

    // 全局降序逐条：每条都走 undo_change（校验 → 写 CLR → 应用 before-image；
    // WAL-before-page 由「page_lsn = CLR 的 LSN 」+ flush_dirty 保证）。
    for (const UndoItem& item : queue) {
        const Result<DataChange> c = decode_data_change(item.body);
        if (!c.ok()) return Result<UndoResult>::Err(c.error());
        const Status v = validate_update_lengths(c.value());
        if (!v.ok()) return Result<UndoResult>::Err(v.error());

        // 与运行时 abort 共用 undo_change：校验 → 写 CLR → 应用页。
        // 两步回滚路径共用同一次校验，检测能力才不会随调用路径而异。
        // 刷脏按脏页数触发（need_flush），与运行时 abort 同一口径。
        if (need_flush(pool, applied_since_flush)) {
            const Result<FlushResult> fr = pool.flush_dirty(wal);
            if (!fr.ok()) return Result<UndoResult>::Err(fr.error());
            applied_since_flush = 0;
        }
        const Result<Lsn> clr = undo_change(pool, wal, item.txn_id,
                                           item.prev_lsn, c.value(), item.body);
        if (!clr.ok()) return Result<UndoResult>::Err(clr.error());
        ++applied_since_flush;
        ++res.clrs_written;
        ++res.records_undone;

        // tail_by_txn 语义见下方 ABORT 注释：该事务「最后一条 CLR」的 LSN。
        // 全局交错下它不一定是刚写的这条，取 max 才是对的。
        Lsn& tail = tail_by_txn[item.txn_id];
        if (tail == kNullLsn || clr.value() > tail) tail = clr.value();
    }

    // ABORT 的 prev_lsn 必须指向该事务**自己的**最后一条日志（最后一条
    // CLR；没有 CLR 则为原 last_lsn），否则链校验会把这次正常回滚误报成
    // 「链断裂」。
    for (const auto& kv : analysis.active_txns) {
        if (kv.second.finished()) continue;
        const auto it = tail_by_txn.find(kv.first);
        const Lsn prev = (it == tail_by_txn.end() || it->second == kNullLsn)
                             ? kv.second.last_lsn
                             : it->second;
        const Result<Lsn> ab = wal.append(RecordType::ABORT, kv.first, prev, {});
        if (!ab.ok()) return Result<UndoResult>::Err(ab.error());
        res.abort_lsns.push_back(ab.value());
        ++res.txns_aborted;
    }

    // 回滚改了页 → 必须刷盘才生效。flush_dirty 内部先把 WAL 刷到覆盖所有
    // CLR/ABORT 的位置（页的 page_lsn 已是各 CLR 的 LSN），再写页。
    // ABORT 追加在所有 CLR 之后，LSN 比任何 CLR 都大。flush_dirty 只保证
    // WAL 刷到 max page_lsn（即最后一条 CLR 的 LSN），**不会**覆盖 ABORT。
    // 必须显式 flush，否则「回滚完成」是未兑现的承诺：此刻崩溃，恢复期
    // Analysis 会认为该事务仍活跃并重做一遍回滚（幂等，不损坏数据，
    // 但状态判断是错的）。
    for (Lsn ab_lsn : res.abort_lsns) {
        const Status st = wal.flush(ab_lsn);
        if (!st.ok()) return Result<UndoResult>::Err(st.error());
    }

    const Result<FlushResult> fr = pool.flush_dirty(wal);
    if (!fr.ok()) return Result<UndoResult>::Err(fr.error());

    return Result<UndoResult>::Ok(std::move(res));
}

}  // namespace wal