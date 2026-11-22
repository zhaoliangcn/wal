// shipper_test.cpp —— WAL 复制消费者（shipper）
//
// 关注点是三条**正确性**语义，不是功能：
//   1. 只发已持久化的记录（durable_lsn 是上界，不是 next_lsn）
//   2. 水位只在下游确认之后推进，且永远连续 —— 跳过一条就是从库永久空洞
//   3. shipper 的水位真的能解开保留策略的阻塞（否则这个组件没有意义）
//
// 注意：本文件不在用例内部调用 remove_all —— 引擎还活着时删目录在 Windows 上
// 会抛 filesystem_error（无人接管 → terminate → 0xC0000409）。统一由 main 在
// 全部用例跑完、引擎都析构之后再清理。
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "wal/buffer_pool.h"
#include "wal/checkpoint.h"
#include "wal/retention.h"
#include "wal/wal_shipper.h"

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
                         __FILE__, __LINE__, #cond,               \
                         std::string(msg).c_str());               \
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

// S1: 只发已持久化的记录
//
// 若上界用 `next_lsn()` 而不是 `durable_lsn()`，未 flush 的记录会被发出去并
// 推进水位；随后本地崩溃，那些「从库已确认」的数据就没了 —— 复制协议里最不能
// 容忍的静默不一致。
void test_ships_only_durable_records(const std::string& base) {
    const std::string dir = base + "/ship_durable";

    {
        WalEngine wal({dir});
        CHECK(wal.open().ok());
        RetentionRegistry reg;

        std::vector<Lsn> seen;
        WalShipper::Options o;
        o.max_batch = 1000;
        WalShipper ship(
            wal, reg,
            [&](const WalRecord& r) {
                seen.push_back(r.header.lsn);
                return Status::Ok();
            },
            o);
        CHECK(ship.start().ok());

        Lsn prev = kNullLsn;
        auto b = wal.append(RecordType::UPDATE, 1, prev, sbytes("one"));
        CHECK(b.ok());
        prev = b.value();
        CHECK(wal.flush(prev).ok());
        const Lsn durable_after_first = wal.durable_lsn();

        // 再写一条但**不 flush**
        auto u = wal.append(RecordType::UPDATE, 1, prev, sbytes("two"));
        CHECK(u.ok());
        const Lsn unflushed = u.value();
        CHECK_MSG(wal.durable_lsn() < unflushed,
                  "前提：这条确实还没落盘（否则本用例无意义）");

        const Result<Lsn> r1 = ship.pump();
        CHECK(r1.ok());
        CHECK_MSG(r1.ok() && r1.value() == durable_after_first,
                  "只能发到 durable_lsn 为止");
        CHECK_MSG(std::find(seen.begin(), seen.end(), unflushed) == seen.end(),
                  "未 flush 的记录绝不能发给下游 —— 本地崩溃会让"
                  "「从库已确认」的数据消失");
        CHECK(ship.confirmed_lsn() == durable_after_first);
        CHECK_MSG(reg.get(WalConsumer::kReplication).required ==
                      durable_after_first,
                  "注册表水位必须与 shipper 一致");

        // 现在把它落盘，才能发
        CHECK(wal.flush(unflushed).ok());
        const Result<Lsn> r2 = ship.pump();
        CHECK(r2.ok());
        CHECK_MSG(r2.ok() && r2.value() == unflushed, "落盘之后就能发出去了");
        CHECK_MSG(ship.records_shipped() == 2, ("shipped=" + std::to_string(ship.records_shipped()) + " confirmed=" + std::to_string(ship.confirmed_lsn()) + " durable=" + std::to_string(wal.durable_lsn())).c_str());
    }
}

// S2: sink 拒绝某条时水位停在前一条，且重试不跳过
//
// 跳过任何一条都会让从库出现**永久空洞**，而空洞在从库上与正常数据无法区分 ——
// 这是复制协议里最难发现的一类损坏。
void test_sink_failure_holds_watermark(const std::string& base) {
    const std::string dir = base + "/ship_fail";

    {
        WalEngine wal({dir});
        CHECK(wal.open().ok());
        RetentionRegistry reg;

        std::vector<Lsn> seen;
        Lsn reject_at = kNullLsn;
        WalShipper::Options o;
        o.max_batch = 1000;
        WalShipper ship(
            wal, reg,
            [&](const WalRecord& r) {
                if (r.header.lsn == reject_at) {
                    return Status::Err("sink: downstream unavailable");
                }
                seen.push_back(r.header.lsn);
                return Status::Ok();
            },
            o);
        CHECK(ship.start().ok());

        std::vector<Lsn> lsns;
        Lsn prev = kNullLsn;
        for (int i = 0; i < 6; ++i) {
            auto r = wal.append(RecordType::UPDATE, 1, prev,
                                sbytes("rec" + std::to_string(i)));
            CHECK(r.ok());
            if (!r.ok()) break;
            prev = r.value();
            lsns.push_back(prev);
        }
        CHECK(wal.flush(prev).ok());
        CHECK_MSG(lsns.size() == 6, "本用例需要 6 条记录");

        reject_at = lsns[3];
        const Result<Lsn> r1 = ship.pump();
        CHECK(r1.ok());
        CHECK_MSG(r1.ok() && r1.value() == lsns[2],
                  ("水位必须停在失败那条的前一条（" + std::to_string(lsns[2]) +
                   "），实际 " + std::to_string(r1.ok() ? r1.value() : 0))
                      .c_str());
        CHECK_MSG(ship.stalled(), "应记录为卡住");
        CHECK(ship.confirmed_lsn() == lsns[2]);
        CHECK_MSG(std::find(seen.begin(), seen.end(), reject_at) == seen.end(),
                  "失败的那条不能算已送达");
        CHECK_MSG(seen.size() == 3, "只应送达前 3 条");

        // 水位也必须同步反映在保留策略里，否则保留策略会以为下游已确认
        const RetentionRegistry::Entry e = reg.get(WalConsumer::kReplication);
        CHECK_MSG(e.required == lsns[2],
                  "注册表里的水位必须与 shipper 一致，否则保留策略会误判");

        // 下游恢复后重试：从失败那条继续，不重发也不跳过
        reject_at = kNullLsn;
        const Result<Lsn> r2 = ship.pump();
        CHECK(r2.ok());
        CHECK_MSG(r2.ok() && r2.value() == lsns[5], "应补发剩余 3 条");
        CHECK_MSG(seen.size() == 6, "最终 6 条全部送达");
        for (size_t i = 0; i < seen.size() && i < lsns.size(); ++i) {
            CHECK_MSG(seen[i] == lsns[i],
                      "送达顺序必须与日志顺序完全一致（跳过或重发都是损坏）");
        }
    }
}

// S3: 重启后从上次确认处接续，不重发也不跳过
//
// 从库最怕「重复」与「遗漏」同时存在。这里验证 shipper 重建后按 confirmed 续传。
void test_resume_after_restart(const std::string& base) {
    const std::string dir = base + "/ship_resume";

    std::vector<Lsn> lsns;
    {
        WalEngine wal({dir});
        CHECK(wal.open().ok());
        RetentionRegistry reg;

        Lsn reject_at = kNullLsn;
        WalShipper::Options o;
        o.max_batch = 1000;
        WalShipper ship(
            wal, reg,
            [&](const WalRecord& r) {
                if (r.header.lsn == reject_at) {
                    return Status::Err("sink: transient");
                }
                return Status::Ok();
            },
            o);
        CHECK(ship.start().ok());

        Lsn prev = kNullLsn;
        for (int i = 0; i < 8; ++i) {
            auto r = wal.append(RecordType::UPDATE, 1, prev,
                                sbytes("rec" + std::to_string(i)));
            CHECK(r.ok());
            if (!r.ok()) break;
            prev = r.value();
            lsns.push_back(prev);
        }
        CHECK(wal.flush(prev).ok());
        CHECK_MSG(lsns.size() == 8, "本用例需要 8 条记录");
        reject_at = lsns[5];
        (void)ship.pump();
        CHECK_MSG(ship.confirmed_lsn() == lsns[4], "应停在第 5 条之前");
    }

    {
        WalEngine wal({dir});
        CHECK(wal.open().ok());
        RetentionRegistry reg;

        std::vector<Lsn> got;
        WalShipper::Options o;
        o.max_batch = 1000;
        o.start_after = lsns[4];      // 模拟「我上次确认到这里」
        WalShipper ship(
            wal, reg,
            [&](const WalRecord& r) {
                got.push_back(r.header.lsn);
                return Status::Ok();
            },
            o);
        CHECK(ship.start().ok());
        const Result<Lsn> r = ship.pump();
        CHECK(r.ok());
        CHECK_MSG(r.ok() && r.value() == lsns[7], "应补发到日志末尾");
        CHECK_MSG(got.size() == 3, "只应补发未确认的 3 条");
        CHECK_MSG(!got.empty() && got[0] == lsns[5],
                  "必须从第一条未确认的记录开始");
    }
}

// 最小内存页存储：S4 需要一个真实的 BufferPool 才能建检查点
class MemStore : public PageStore {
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
    std::map<PageId, std::vector<std::byte>> pages;
    std::map<PageId, std::vector<std::byte>> pending;
};

// S4: shipper 的水位能解开保留策略的阻塞
//
// 这是整个组件存在的理由：没有真实消费者，「复制水位」这一维度永远是未知，
// WAL 只能无限增长。判据是**同一个注册表**在 shipper 推进前后给出不同的回收
// 结论 —— 只测 shipper 自己的水位，测不出「它有没有真的解开保留策略」。
void test_shipper_unblocks_reclaim(const std::string& base) {
    const std::string dir = base + "/ship_reclaim";

    {
        auto* store = new MemStore();
        BufferPool pool(std::unique_ptr<PageStore>(store),
                        BufferPoolOptions{32});

        WalOptions wo;
        wo.dir = dir;
        wo.segment_capacity = 4 * 1024;   // 小段，保证能滚出多段
        WalEngine wal(wo);
        CHECK(wal.open().ok());

        // 检查点必须放在**数据中间**：回收只能删「检查点所在段之前」的段，
        // 若检查点在最开头，前面什么都没有，回收必然删不掉任何段 ——
        // 那样测的就不是「水位解开阻塞」，而是「本来就没东西可删」。
        Lsn prev = kNullLsn;
        for (int i = 0; i < 400; ++i) {
            auto r = wal.append(RecordType::UPDATE, 1, prev,
                                sbytes("before" + std::to_string(i) +
                                       std::string(60, 'x')));
            CHECK(r.ok());
            if (!r.ok()) break;
            prev = r.value();
        }
        CHECK(wal.flush(prev).ok());

        const Result<Lsn> ck = create_checkpoint(wal, pool);
        CHECK_MSG(ck.ok(), ck.ok() ? "" : ck.error().c_str());

        // 检查点之后再写更多段
        for (int i = 0; i < 400; ++i) {
            auto r = wal.append(RecordType::UPDATE, 1, prev,
                                sbytes("after" + std::to_string(i) +
                                       std::string(60, 'x')));
            CHECK(r.ok());
            if (!r.ok()) break;
            prev = r.value();
        }
        CHECK(wal.flush(prev).ok());
        const Lsn durable = wal.durable_lsn();
        const size_t segs_before = wal.segment_list().size();
        CHECK_MSG(segs_before >= 4,
                  "需要至少 4 段才能验证头部回收，实际 " +
                      std::to_string(segs_before));

        RetentionRegistry reg;
        WalShipper::Options so;
        so.max_batch = 1000;
        WalShipper ship(wal, reg, [](const WalRecord&) { return Status::Ok(); },
                        so);
        CHECK(ship.start().ok());

        ReclaimOptions ro;
        ro.min_segments = 1;
        ro.min_bytes = 4 * 1024;

        // ---- shipper 注册了但还没发过任何东西 ⇒ 水位「未知」⇒ 必须拒绝回收
        const Result<ReclaimReport> blocked = reclaim_segments(wal, reg, ro);
        CHECK(blocked.ok());
        CHECK_MSG(blocked.ok() && blocked.value().segments_deleted == 0,
                  "已注册但未报水位时必须拒绝回收（未知 ≠ 无需求）");
        CHECK_MSG(blocked.ok() && blocked.value().blocked,
                  "报告里应明确标出是被水位阻塞，而不是「无事可做」");

        // ---- 发完，水位推进 ⇒ 回收可以进行了
        const Status shipped = ship.pump_until(durable, 20000);
        CHECK_MSG(shipped.ok(), shipped.error().c_str());
        CHECK(ship.confirmed_lsn() == durable);
        CHECK(reg.get(WalConsumer::kReplication).advanced);

        const Result<ReclaimReport> after = reclaim_segments(wal, reg, ro);
        CHECK(after.ok());
        CHECK_MSG(after.ok() && after.value().segments_deleted > 0,
                  "水位追平之后应当能回收若干头部段，实际删了 " +
                      std::to_string(after.ok()
                                         ? after.value().segments_deleted
                                         : 0) +
                      " 段");
        CHECK_MSG(wal.segment_list().size() < segs_before,
                  "回收后段数应减少");

        // 停掉 shipper ⇒ 该维度回到「未知」⇒ 又必须拒绝回收
        CHECK(ship.stop().ok());
        CHECK_MSG(!reg.has(WalConsumer::kReplication), "stop() 应注销消费者");
        const Result<ReclaimReport> again = reclaim_segments(wal, reg, ro);
        CHECK(again.ok());
        CHECK_MSG(again.ok() && again.value().segments_deleted == 0,
                  "停掉消费者后该维度变回未知，必须再次拒绝回收 —— "
                  "我们已经不再保证那些日志被下游保有");
    }
}

}  // namespace

int main(int argc, char** argv) {
    const std::string base = (argc > 1) ? argv[1] : std::string("ship_data");
    std::filesystem::create_directories(base);

    test_ships_only_durable_records(base);
    test_sink_failure_holds_watermark(base);
    test_resume_after_restart(base);
    test_shipper_unblocks_reclaim(base);

    // 所有用例的引擎都已析构，这时删目录才安全
    std::error_code ec;
    clean_dir(base);

    if (failures == 0) {
        std::printf("SHIPPER TESTS OK\n");
        return 0;
    }
    std::printf("SHIPPER TESTS FAILED: %d checks\n", failures);
    return 1;
}