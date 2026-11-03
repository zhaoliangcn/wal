// retention_test.cpp —— WAL 保留策略测试
//
// 重点是三条**静默数据丢失**的防线：
//   1. 未注册外部消费者 ⇒ 什么都不能删（「未知 ≠ 无需求」）
//   2. 水位倒退必须被拒绝（否则截断水位提前，删掉消费者仍需要的日志）
//   3. 不能删掉最后一条检查点所在的段（否则 recover 找不到检查点直接失败）
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "wal/buffer_pool.h"
#include "wal/checkpoint.h"
#include "wal/redo.h"
#include "wal/retention.h"
#include "wal/transaction.h"
#include "wal/wal_engine.h"

using namespace wal;

namespace {

int failures = 0;
#define CHECK(cond)                                              \
    do {                                                         \
        if (!(cond)) {                                           \
            std::fprintf(stderr, "CHECK failed at %s:%d: %s\n",  \
                         __FILE__, __LINE__, #cond);             \
            ++failures;                                          \
        }                                                        \
    } while (0)

#define CHECK_MSG(cond, msg)                                     \
    do {                                                         \
        if (!(cond)) {                                           \
            std::fprintf(stderr, "CHECK failed at %s:%d: %s (%s)\n", \
                         __FILE__, __LINE__, #cond, msg);        \
            ++failures;                                          \
        }                                                        \
    } while (0)
// 清测试目录，并且**要求真的删掉了**。
//
// 原来是 `remove_all(dir, ec)` 之后不看 `ec`，于是「根本没删干净」在输出里完全
// 不可见。测试目录是在用例**开头**清的，所以一次静默失败意味着这次用例跑在一个
// 带上一轮残留的目录上 —— 可能读到陈旧数据而假通过，也可能以一个莫名其妙的原因
// 失败，而病因在上一轮进程里。
//
// 开头清理失败不是「时序抖动」，它是事实：此时目录里要么有残留，要么有句柄没释放。
// 所以这里单次尝试 + 硬断言，不重试 —— 重试只会把事实变成偶发。
static void clean_dir(const std::string& dir) {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    CHECK_MSG(!ec, ("无法清理测试目录 " + dir + "：可能有上一轮残留或句柄未释放").c_str());
}

std::vector<std::byte> sbytes(const std::string& s) {
    std::vector<std::byte> b(s.size());
    if (!s.empty()) std::memcpy(b.data(), s.data(), s.size());
    return b;
}

// 跨「引擎重启」仍保留内容的内存页存储。
//
// 用内存而不是文件是刻意的：本用例要验证的是**保留策略与 ARIES 恢复的
// 交互**，页的持久化不是被测对象。内存存储让「重启」只重建 WalEngine 与
// BufferPool，页数据原样保留，故障点集中在一个维度上。
class SharedMemStore : public PageStore {
public:
    Status read(PageId id, std::vector<std::byte>& out) override {
        out = std::vector<std::byte>(kPageSize, std::byte{0});
        const auto it = pages.find(id);
        if (it != pages.end()) out = it->second;
        return Status::Ok();
    }
    Status write(PageId id, const std::vector<std::byte>& data) override {
        pending[id] = data;
        return Status::Ok();
    }
    Status sync() override {
        for (const auto& kv : pending) pages[kv.first] = kv.second;
        pending.clear();
        return Status::Ok();
    }
    std::string text(PageId id, size_t off, size_t n) const {
        std::vector<std::byte> tmp(kPageSize, std::byte{0});
        const auto it = pages.find(id);
        const std::vector<std::byte>& d = (it != pages.end()) ? it->second : tmp;
        return std::string(reinterpret_cast<const char*>(d.data()) + off, n);
    }
    std::map<PageId, std::vector<std::byte>> pages;
    std::map<PageId, std::vector<std::byte>> pending;
};

// 非拥有的转发代理。
//
// `BufferPool` 只接受**独占所有权**的 `std::unique_ptr<PageStore>`，而本用例
// 需要两个作用域共用同一个存储（第二次是「重启后」）。直接把栈对象塞进
// `unique_ptr` 会在池析构时对它 delete —— 对栈对象 delete，堆直接损坏。
// 让池拥有一个无害的壳，真实存储留在栈上活到整个用例结束。
class StoreProxy : public PageStore {
public:
    explicit StoreProxy(SharedMemStore* target) : t_(target) {}
    Status read(PageId id, std::vector<std::byte>& out) override {
        return t_->read(id, out);
    }
    Status write(PageId id, const std::vector<std::byte>& d) override {
        return t_->write(id, d);
    }
    Status sync() override { return t_->sync(); }

private:
    SharedMemStore* t_;
};

// R1: 未注册外部消费者时，什么都不能删
//
// 这是最危险的一条：消费者「未注册」的真实水位是**未知**，不是 0。
// 若当成 0，截断水位就只由检查点决定 —— 复制刚接上、还没确认任何 LSN 的
// 窗口里日志会被删掉，从库永久缺日志，且没有任何报错。
void test_unregistered_blocks_reclaim(const std::string& base) {
    const std::string dir = base + "/ret_unreg";
    std::error_code ec;
    clean_dir(dir);
    WalEngine wal({dir});
    CHECK(wal.open().ok());

    Lsn prev = kNullLsn;
    for (int i = 0; i < 50; ++i) {
        auto r = wal.append(RecordType::UPDATE, 1, prev,
                            sbytes("payload-" + std::to_string(i) +
                                   std::string(60, 'x')));
        CHECK(r.ok());
        prev = r.value();
    }
CHECK(wal.flush(prev).ok());

    // **必须先建一个检查点**，否则水位会因为「没有检查点」而自然是
    // kNullLsn —— 那样即使删掉「未注册消费者」这条守卫，本用例也照样通过。
    // 这个用例要证明的是：*有了*可用检查点、但*没注册*消费者时仍不许删。
    const auto cb = wal.append(RecordType::CHECKPOINT_BEGIN, 0, kNullLsn, {});
    CHECK(cb.ok());
    CheckpointData d;
    d.begin_lsn = cb.value();
    const auto enc = encode_checkpoint(d);
    CHECK(enc.ok());
    const auto ce = wal.append(RecordType::CHECKPOINT_END, 0, kNullLsn,
                               enc.value());
    CHECK(ce.ok());
    CHECK(wal.flush(ce.value()).ok());

    bool found = false;
    const Result<CheckpointData> back =
        find_last_checkpoint(wal, wal.next_lsn(), &found);
    CHECK(found);
    CHECK_MSG(found && back.ok(),
              "本用例的前提：有可用的检查点（否则守卫测不到）");

    RetentionRegistry reg;   // 默认 allow_unregistered_reclaim == false
    const Result<Lsn> t = compute_reclaim_lsn(wal, reg);
    CHECK(t.ok());
    CHECK_MSG(t.value() == kNullLsn,
              "没有任何检查点 + 未注册消费者时，必须返回 kNullLsn（什么都别删）");

    const ReclaimReport rep = reclaim_segments(wal, reg, ReclaimOptions{}).value();
    CHECK_MSG(rep.blocked, "未注册消费者时回收应被阻止");
    CHECK_MSG(rep.truncate_to == kNullLsn, "被阻止时不得给出截断水位");
    CHECK_MSG(wal.segment_list().size() >= 1, "不得删除任何段");
}

// R2: 显式声明「本部署无复制/备份」后才允许回收
void test_explicit_allow_unregistered(const std::string& base) {
const std::string dir = base + "/ret_allow";
    std::error_code ec;
    clean_dir(dir);
    WalEngine wal({dir});
    CHECK(wal.open().ok());

    Lsn prev = kNullLsn;
    for (int i = 0; i < 50; ++i) {
        auto r = wal.append(RecordType::UPDATE, 1, prev, sbytes("x"));
        CHECK(r.ok());
        prev = r.value();
    }
    CHECK(wal.flush(prev).ok());

    const auto cb = wal.append(RecordType::CHECKPOINT_BEGIN, 0, kNullLsn, {});
    CHECK(cb.ok());
    CheckpointData d;
    d.begin_lsn = cb.value();
    const auto enc = encode_checkpoint(d);
    CHECK(enc.ok());
    const auto ce = wal.append(RecordType::CHECKPOINT_END, 0, kNullLsn,
                               enc.value());
    CHECK(ce.ok());
    CHECK(wal.flush(ce.value()).ok());

    RetentionRegistry reg;
    CHECK(!reg.allow_unregistered_reclaim());
    reg.set_allow_unregistered_reclaim(true);
    CHECK(reg.allow_unregistered_reclaim());

// 允许回收，但仍需要检查点提供 redo 起点
    const Result<Lsn> t = compute_reclaim_lsn(wal, reg);
    CHECK(t.ok());
    CHECK_MSG(t.value() != kNullLsn,
              "允许回收 + 有检查点时应给出水位（否则回收永远无法进行）");
    CHECK_MSG(t.value() >= d.begin_lsn,
              "水位不得早于检查点自身的 LSN");
}

// R3: 水位倒退必须被拒绝
//
// 若静默接受倒退，截断水位会跟着回退，从而删掉消费者仍然需要的日志。
void test_watermark_cannot_go_backwards(const std::string& base) {
    RetentionRegistry reg;
    CHECK(reg.register_consumer(WalConsumer::kReplication, "shipper-1").ok());
    CHECK(reg.advance(WalConsumer::kReplication, 1000).ok());
    CHECK(reg.get(WalConsumer::kReplication).required == 1000);

    const Status back = reg.advance(WalConsumer::kReplication, 500);
    CHECK_MSG(!back.ok(), "水位倒退必须被拒绝");
    CHECK_MSG(back.error().find("backwards") != std::string::npos,
              "错误信息应说明是倒退");
    CHECK_MSG(reg.get(WalConsumer::kReplication).required == 1000,
              "被拒绝后水位必须保持不变");

    // 同值不算倒退
    CHECK(reg.advance(WalConsumer::kReplication, 1000).ok());
    // 前进可以
    CHECK(reg.advance(WalConsumer::kReplication, 2000).ok());
    CHECK(reg.get(WalConsumer::kReplication).required == 2000);

    // 未注册就 advance → 报错
    RetentionRegistry reg2;
    CHECK(!reg2.advance(WalConsumer::kBackup, 1).ok());
    // 重复注册会清空水位（重启的消费者尚未确认任何 LSN）
    CHECK(reg.register_consumer(WalConsumer::kReplication, "shipper-1").ok());
    CHECK_MSG(!reg.get(WalConsumer::kReplication).advanced,
              "重新注册不得继承旧水位（否则看起来已追上，允许提前删）");
}

// R4: 复制水位是硬下界 —— 四个维度取最小
void test_replication_watermark_is_a_bound(const std::string& base) {
    const std::string dir = base + "/ret_rep";
    std::error_code ec;
    clean_dir(dir);
    WalEngine wal({dir});
    CHECK(wal.open().ok());

    Lsn prev = kNullLsn;
    for (int i = 0; i < 40; ++i) {
        auto r = wal.append(RecordType::UPDATE, 1, prev, sbytes("y"));
        CHECK(r.ok());
        prev = r.value();
    }
    CHECK(wal.flush(prev).ok());
    const Lsn file_end = prev;

    // 建一个检查点（无脏页 ⇒ redo 起点 = CHECKPOINT_BEGIN，靠前）
    const Result<Lsn> ck_begin =
        wal.append(RecordType::CHECKPOINT_BEGIN, 0, kNullLsn, {});
    CHECK(ck_begin.ok());
    const Result<std::vector<std::byte>> body =
        encode_checkpoint(CheckpointData{});
    CHECK(body.ok());
    const Result<Lsn> ck_end =
        wal.append(RecordType::CHECKPOINT_END, 0, kNullLsn, body.value());
    CHECK(ck_end.ok());
    CHECK(wal.flush(ck_end.value()).ok());

    // 关键：把复制水位放在比 redo 起点**更早**的位置，才能看出它确实是硬下界。
// （若把复制放在更后面，取最小后结果由 redo 起点决定，看不出复制的影响。）
    RetentionRegistry reg;
    CHECK(reg.register_consumer(WalConsumer::kReplication, "shipper").ok());
    CHECK(reg.advance(WalConsumer::kReplication, 20).ok());

    const Result<Lsn> t = compute_reclaim_lsn(wal, reg);
    CHECK(t.ok());
    CHECK_MSG(t.value() != kNullLsn, "有检查点且复制已报水位时应给出水位");
    CHECK_MSG(t.value() == 20,
              "复制水位(20) 比 redo 起点(≈41) 更早 ⇒ 应取 20，实际 " +
                  std::to_string(t.value()));

    // 把复制水位推后 → 水位跟着 redo 起点走（此时由检查点决定）
    CHECK(reg.advance(WalConsumer::kReplication, file_end).ok());
    const Result<Lsn> t2 = compute_reclaim_lsn(wal, reg);
    CHECK(t2.ok());
    CHECK_MSG(t2.value() > 20, "复制推后后，水位应由检查点 redo 起点决定");
    CHECK_MSG(t2.value() <= file_end, "水位不得超过文件末尾");

    // 倒退被拒 ⇒ 水位不变
    const Status back = reg.advance(WalConsumer::kReplication, 20);
    CHECK_MSG(!back.ok(), "复制水位倒退应被拒绝");
    const Result<Lsn> t3 = compute_reclaim_lsn(wal, reg);
    CHECK(t3.ok());
    CHECK_MSG(t3.value() == t2.value(),
              "倒退被拒后，截断水位必须与拒绝前一致");
}

// R5: 已注册但未报水位 ⇒ 同样不能删
//
// 这是最容易出事的窗口：复制刚接上、还没确认任何 LSN。若把「没报过」
// 当成 0，就会在这个窗口删日志。
void test_registered_but_no_watermark_blocks(const std::string& base) {
    const std::string dir = base + "/ret_nowm";
    std::error_code ec;
    clean_dir(dir);
    WalEngine wal({dir});
    CHECK(wal.open().ok());
    auto r = wal.append(RecordType::UPDATE, 1, kNullLsn, sbytes("z"));
    CHECK(r.ok());
    CHECK(wal.flush(r.value()).ok());

    // 建检查点，使「只有消费者水位」可能成为约束。
    // 注意 body 必须是**合法编码**：空的 body 会被 decode 拒绝，
    // 于是 find_last_checkpoint 报错，而不是「没有检查点」——
    // 这正是设计要求的三态区分（见 checkpoint.h）。
    const auto b = wal.append(RecordType::CHECKPOINT_BEGIN, 0, kNullLsn, {});
    CHECK(b.ok());
    const auto enc = encode_checkpoint(CheckpointData{});
    CHECK(enc.ok());
    const auto e2 = wal.append(RecordType::CHECKPOINT_END, 0, kNullLsn,
                               enc.value());
    CHECK(e2.ok());
    CHECK(wal.flush(e2.value()).ok());

    RetentionRegistry reg;
    CHECK(reg.register_consumer(WalConsumer::kReplication, "shipper").ok());
    CHECK_MSG(!reg.get(WalConsumer::kReplication).advanced, "尚未报水位");

    const Result<Lsn> t = compute_reclaim_lsn(wal, reg);
    CHECK(t.ok());
    CHECK_MSG(t.value() == kNullLsn,
              "已注册但未报水位时必须返回 kNullLsn（不得当作 0）");
}

// R6: 活跃事务 first_lsn 是硬下界
void test_active_txn_first_lsn_is_a_bound(const std::string& base) {
    const std::string dir = base + "/ret_att";
    std::error_code ec;
    clean_dir(dir);
    WalEngine wal({dir});
    CHECK(wal.open().ok());

    Lsn prev = kNullLsn;
    for (int i = 0; i < 30; ++i) {
        auto r = wal.append(RecordType::UPDATE, 1, prev, sbytes("q"));
        CHECK(r.ok());
        prev = r.value();
    }
    CHECK(wal.flush(prev).ok());

    // 检查点里带一个很早开始、尚未结束的事务
    CheckpointData d;
    d.begin_lsn = prev;
    d.att[42].first_lsn = 5;      // 事务 42 从 LSN 5 开始，仍活跃
    d.att[42].last_lsn = prev;
    d.att[42].status = TxnStatus::kActive;

    RetentionRegistry reg;
    reg.set_allow_unregistered_reclaim(true);

    const Result<Lsn> p = reclaim_protect_lsn(wal, reg, &d);
    CHECK(p.ok());
    CHECK_MSG(p.value() <= 5,
              "活跃事务的 first_lsn(5) 应把水位拉到它或更早，实际 " +
                  std::to_string(p.value()));
}

// R7: 不能删掉最后一条检查点所在的段
//
// 直观上「redo 起点之前的都能删」，但检查点记录本身就在 WAL 里。删掉它
// recover() 会直接失败（"no checkpoint found"）。所以它的 LSN 是独立于
// redo 起点的硬下界。
void test_checkpoint_record_is_protected(const std::string& base) {
    const std::string dir = base + "/ret_ckpt_rec";
    std::error_code ec;
    clean_dir(dir);
    WalEngine wal({dir});
    CHECK(wal.open().ok());

    Lsn prev = kNullLsn;
    for (int i = 0; i < 20; ++i) {
        auto r = wal.append(RecordType::UPDATE, 1, prev, sbytes("w"));
        CHECK(r.ok());
        prev = r.value();
    }
    CHECK(wal.flush(prev).ok());

    // 一个「很靠后」的检查点，但 redo 起点更早（DPT 有老 recLSN）
    const auto b = wal.append(RecordType::CHECKPOINT_BEGIN, 0, kNullLsn, {});
    CHECK(b.ok());
    CheckpointData d;
    d.begin_lsn = b.value();
    d.dpt[1] = 3;      // recLSN 很靠前
    const auto enc = encode_checkpoint(d);
    CHECK(enc.ok());
    const auto e2 = wal.append(RecordType::CHECKPOINT_END, 0, kNullLsn,
                               enc.value());
    CHECK(e2.ok());
    CHECK(wal.flush(e2.value()).ok());

    RetentionRegistry reg;
    reg.set_allow_unregistered_reclaim(true);

    const Result<Lsn> protect = reclaim_protect_lsn(wal, reg, &d);
    CHECK(protect.ok());
    CHECK_MSG(protect.value() <= d.begin_lsn,
              "保护水位必须 ≤ CHECKPOINT_BEGIN 的 LSN(" +
                  std::to_string(d.begin_lsn) + ")，实际 " +
                  std::to_string(protect.value()));

    // 不含 checkpoint_record 的那个函数允许更早 —— 二者的差正是这条规则
    const Result<Lsn> plain = compute_reclaim_lsn(wal, reg);
    CHECK(plain.ok());
    CHECK_MSG(plain.value() <= protect.value(),
              "不含检查点记录的水位不应晚于含它的水位");
}

// R8: 回收不得减少到低于保留窗口
void test_min_segments_window(const std::string& base) {
    const std::string dir = base + "/ret_window";
    std::error_code ec;
    clean_dir(dir);

    WalOptions o;
    o.dir = dir;
    o.segment_capacity = 16 * 1024;   // 逼出多段
    WalEngine wal(o);
    CHECK(wal.open().ok());

    // 先写足够多数据**填满若干整段**，再写检查点，然后继续写。
    //
    // 保留是**段粒度**的：只有 last_lsn < 水位的整段才能删。所以检查点必须
    // 落在后面的段里，前面的整段才可回收。若检查点紧跟在头部，检查点所在段
    // 之前的那一段里仍有水位之后的记录——那段就**不能**删（本用例早期版本
    // 就踩到了这一点：段 0 一直不可回收）。
    Lsn prev = kNullLsn;
    for (int i = 0; i < 700; ++i) {
        auto r = wal.append(RecordType::UPDATE, 1, prev,
                            sbytes("h" + std::to_string(i) +
                                   std::string(60, 'h')));
        CHECK(r.ok());
        prev = r.value();
    }
    const auto cb = wal.append(RecordType::CHECKPOINT_BEGIN, 0, kNullLsn, {});
    CHECK(cb.ok());
    CheckpointData d;
    d.begin_lsn = cb.value();
    const auto enc = encode_checkpoint(d);
    CHECK(enc.ok());
    const auto ce = wal.append(RecordType::CHECKPOINT_END, 0, kNullLsn,
                               enc.value());
    CHECK(ce.ok());
    prev = ce.value();

    for (int i = 0; i < 300; ++i) {
        auto r = wal.append(RecordType::UPDATE, 1, prev,
                            sbytes("t" + std::to_string(i) +
                                   std::string(60, 'v')));
        CHECK(r.ok());
        prev = r.value();
    }
    CHECK(wal.flush(prev).ok());
    const size_t nseg_before = wal.segment_list().size();
    CHECK_MSG(nseg_before >= 4, "应滚动出多段，实际 " +
                                    std::to_string(nseg_before));

    RetentionRegistry reg;
    reg.set_allow_unregistered_reclaim(true);

    ReclaimOptions opts;
    opts.min_segments = 3;
    // 默认 min_bytes 是 64MB（生产合理），而本用例只写了约 100KB，
    // 不调小的话窗口会把所有段都保护住、一个都删不掉 —— 这正是
    // 「窗口必须生效」的表现，只是测试规模不匹配。
    opts.min_bytes = 16 * 1024;
    const Result<ReclaimReport> rep = reclaim_segments(wal, reg, opts);
    CHECK(rep.ok());
    if (!rep.ok()) {
        std::fprintf(stderr, "reclaim error: %s\n", rep.error().c_str());
    } else {
CHECK_MSG(!rep.value().blocked,
                  "本用例应有可回收的水位: " + rep.value().blocked_reason);
        CHECK_MSG(rep.value().segments_deleted > 0,
                  "应至少删掉一段（否则窗口把所有段都保护住了）");
    }
    const size_t nseg_after = wal.segment_list().size();
    CHECK_MSG(nseg_after >= 3,
              "回收后必须仍保留 min_segments(3) 段，实际 " +
                  std::to_string(nseg_after));
    CHECK_MSG(nseg_after < nseg_before,
              "应确实回收了一些段（" + std::to_string(nseg_before) + " -> " +
                  std::to_string(nseg_after) + "）");

    // 回收后 WAL 仍可正常使用
    auto r = wal.append(RecordType::UPDATE, 1, prev, sbytes("after"));
    CHECK(r.ok());
    CHECK(wal.flush(r.value()).ok());
}

// R9: 回收后重启必须仍能打开 —— 段号不再从 0 开始
//
// 丢掉头部段之后，段号是**不连续**的（起点不再是 0）。`open()` 原本要求
// 段号连续，若不修，回收过一次之后 WAL 就再也打不开了 —— 这正是「保留策略
// 跑一次就把库搞坏」的典型形状。
void test_reopen_after_reclaim(const std::string& base) {
    const std::string dir = base + "/ret_reopen";
    std::error_code ec;
    clean_dir(dir);

    uint64_t first_seg_after = 0;
    Lsn file_end = 0;

    {
        WalOptions o;
        o.dir = dir;
        o.segment_capacity = 16 * 1024;
        WalEngine wal(o);
        CHECK(wal.open().ok());

        Lsn prev = kNullLsn;
        for (int i = 0; i < 700; ++i) {
            auto r = wal.append(RecordType::UPDATE, 1, prev,
                                sbytes("a" + std::to_string(i) +
                                       std::string(60, 'a')));
            CHECK(r.ok());
            prev = r.value();
        }
        const auto cb = wal.append(RecordType::CHECKPOINT_BEGIN, 0, kNullLsn, {});
        CHECK(cb.ok());
        CheckpointData d;
        d.begin_lsn = cb.value();
        const auto enc = encode_checkpoint(d);
        CHECK(enc.ok());
        const auto ce = wal.append(RecordType::CHECKPOINT_END, 0, kNullLsn,
                                   enc.value());
        CHECK(ce.ok());
        prev = ce.value();
        for (int i = 0; i < 200; ++i) {
            auto r = wal.append(RecordType::UPDATE, 1, prev,
                                sbytes("b" + std::to_string(i) +
                                       std::string(60, 'b')));
            CHECK(r.ok());
            prev = r.value();
        }
        CHECK(wal.flush(prev).ok());
        file_end = prev;

        RetentionRegistry reg;
        reg.set_allow_unregistered_reclaim(true);
        ReclaimOptions opts;
        opts.min_segments = 2;
        opts.min_bytes = 16 * 1024;
        const Result<ReclaimReport> rep = reclaim_segments(wal, reg, opts);
        CHECK(rep.ok());
        CHECK_MSG(rep.value().segments_deleted > 0, "应删除了若干段");
        first_seg_after = wal.segment_list().front().seg_no;
        CHECK_MSG(first_seg_after > 0,
                  "回收后最老段的段号应 > 0（头部的段已被丢弃），实际 " +
                      std::to_string(first_seg_after));
    }

    // 重启：必须能打开，且末尾 LSN 不倒退
    {
        WalOptions o;
        o.dir = dir;
        o.segment_capacity = 16 * 1024;
        WalEngine wal2(o);
        CHECK_MSG(wal2.open().ok(), "回收后重启必须仍能打开");
        CHECK_MSG(wal2.segment_list().front().seg_no == first_seg_after,
                  "重启后段目录起点应与回收后一致");
        CHECK_MSG(wal2.segment_list().back().last_lsn == file_end,
                  "重启后末尾 LSN 不应改变");

        // 还能继续写，且 LSN 接续
        auto r = wal2.append(RecordType::UPDATE, 1, kNullLsn, sbytes("post"));
        CHECK(r.ok());
        CHECK_MSG(r.value() > file_end, "新记录 LSN 应接在回收后的末尾之后");
        CHECK(wal2.flush(r.value()).ok());
    }
}

// R10: 回收头部段之后，必须仍能完整地 ARIES 恢复
//
// `test_reopen_after_reclaim` 只验证「回收后能重开、能继续追加」，**没有**跑
// ARIES 恢复。而恢复才是保留策略最危险的交互面：
//
//   · `find_last_checkpoint` 从 LSN 1 扫，头部段没了会怎样？
//   · Analysis 的起点 `begin_lsn + 1` 会不会落进已被回收的段？
//   · redo 起点 `min(min(recLSN), begin_lsn)` 会不会指向不存在的段？
//   · 崩溃时仍未提交的事务，它的日志还在不在？不在的话 Undo 就静默失败，
//     **未提交数据留在页上**，而恢复报告一切正常。
//
// 任何一条出问题，后果都是「回收之后数据库起不来」或「未提交数据泄漏」——
// 后者没有任何错误信号。
void test_reclaim_then_aries_recovery(const std::string& base) {
    const std::string dir = base + "/ret_recover";
    std::error_code ec;
    clean_dir(dir);

    SharedMemStore store;

    // ---- 第一次运行：提交一个事务，再让一个事务悬着
    {
        WalOptions o;
        o.dir = dir;
        o.segment_capacity = 16 * 1024;   // 小段，保证能滚出多段可回收
        WalEngine wal(o);
        CHECK(wal.open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(new StoreProxy(&store)),
                        BufferPoolOptions{32});
        LockManager lm;

        // 事务 1：提交，page 1 → GOOD
        {
            Transaction t(wal, pool, 1, lm);
            CHECK(t.begin().ok());
            CHECK(t.update(1, 0, "orig", 4, "GOOD").ok());
            CHECK(t.commit().ok());
        }
        CHECK(pool.flush_dirty(wal).ok());

        // 造出足够多的历史，让头部段可以被回收
        Lsn prev = kNullLsn;
        for (int i = 0; i < 400; ++i) {
            auto r = wal.append(RecordType::UPDATE, 2, prev,
                                sbytes("filler-" + std::to_string(i) +
                                       std::string(60, 'x')));
            CHECK(r.ok());
            prev = r.value();
        }
        CHECK(wal.flush(prev).ok());

        // 检查点：ATT 为空（此刻没有活跃事务）
        const auto ck = create_checkpoint(wal, pool);
        CHECK(ck.ok());
        CHECK_MSG(ck.ok() && ck.value() > 0, "检查点必须成功");

        // ---- 事务 2：只 begin + update，故意不提交（模拟崩溃时仍在运行）
        auto* leak = new Transaction(wal, pool, 2, lm);
        CHECK(leak->begin().ok());
        CHECK(leak->update(2, 0, "keep", 4, "LOST").ok());
        CHECK(pool.flush_dirty(wal).ok());
        (void)leak;   // 故意泄漏

        // ---- 回收头部段
        RetentionRegistry reg;
        reg.set_allow_unregistered_reclaim(true);
        ReclaimOptions opts;
        opts.min_segments = 2;
        opts.min_bytes = 8 * 1024;
        const Result<ReclaimReport> rep = reclaim_segments(wal, reg, opts);
        CHECK(rep.ok());
        CHECK_MSG(rep.ok() && rep.value().segments_deleted > 0,
                  "应删掉若干头部段");
        CHECK_MSG(wal.segment_list().front().seg_no > 0,
                  "头部段应已被回收，首段段号 > 0");
    }

    // ---- 重启后跑完整 ARIES 恢复
    {
        WalOptions o;
        o.dir = dir;
        o.segment_capacity = 16 * 1024;
        WalEngine wal(o);
        CHECK_MSG(wal.open().ok(), "回收后必须能重开");
        BufferPool pool(std::unique_ptr<PageStore>(new StoreProxy(&store)),
                        BufferPoolOptions{32});

        const Result<RecoveryReport> rep = recover(wal, pool);
        CHECK_MSG(rep.ok(),
                  rep.ok() ? "" : ("回收后恢复失败: " + rep.error()).c_str());
        if (rep.ok()) {
            CHECK_MSG(rep.value().used_checkpoint,
                      "回收后仍应能用检查点（否则 redo 起点无从确定）");
            CHECK_MSG(rep.value().undo.txns_aborted == 1,
                      "崩溃时活跃的事务必须被回滚，实际回滚 " +
                          std::to_string(rep.value().undo.txns_aborted) + " 个");
        }
        CHECK_MSG(store.text(1, 0, 4) == "GOOD", "已提交数据必须保留");
        CHECK_MSG(store.text(2, 0, 4) == "keep",
                  "未提交事务的改动必须被撤销 —— 若日志随头部段一起被回收，"
                  "Undo 会静默什么都不做，未提交数据就留在页上");
    }
    std::filesystem::remove_all(dir, ec);
}

}  // namespace

int main(int argc, char** argv) {
    const std::string base = (argc > 1) ? argv[1] : std::string("ret_data");

    struct Case {
        const char* name;
        void (*fn)(const std::string&);
    };
    const Case cases[] = {
        {"unregistered_blocks_reclaim", test_unregistered_blocks_reclaim},
        {"explicit_allow_unregistered", test_explicit_allow_unregistered},
        {"watermark_cannot_go_backwards", test_watermark_cannot_go_backwards},
        {"replication_watermark_is_a_bound",
         test_replication_watermark_is_a_bound},
        {"registered_but_no_watermark_blocks",
         test_registered_but_no_watermark_blocks},
        {"active_txn_first_lsn_is_a_bound",
         test_active_txn_first_lsn_is_a_bound},
        {"checkpoint_record_is_protected", test_checkpoint_record_is_protected},
        {"min_segments_window", test_min_segments_window},
        {"reopen_after_reclaim", test_reopen_after_reclaim},
        {"reclaim_then_aries_recovery", test_reclaim_then_aries_recovery},
    };

    for (const Case& c : cases) {
        const int before = failures;
        c.fn(base);
        std::printf("  %-34s %s\n", c.name,
                    failures == before ? "ok" : "FAILED");
        std::fflush(stdout);
    }

    if (failures != 0) {
        std::fprintf(stderr, "RETENTION TESTS FAILED: %d checks\n", failures);
        return 1;
    }
    std::printf("RETENTION TESTS OK\n");
    return 0;
}