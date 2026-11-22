// analysis_test.cpp —— ARIES Analysis 阶段测试
//
// 重点覆盖「日志不完整」的场景：Analysis 的正确性不取决于正常路径，
// 而取决于 BEGIN 被 truncate 清除、prev_lsn 断裂时是否**拒绝臆造**状态。
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "wal/analysis.h"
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
                         __FILE__, __LINE__, #cond,               \
                         std::string(msg).c_str());               \
            ++failures;                                          \
        }                                                        \
    } while (0)

std::vector<std::byte> body_of(const std::string& s) {
    std::vector<std::byte> b(s.size());
    if (!s.empty()) std::memcpy(b.data(), s.data(), s.size());
    return b;
}

// 写一个事务：BEGIN → n 次 UPDATE → COMMIT/ABORT，返回 COMMIT/ABORT 的 LSN
Lsn write_txn(WalEngine& e, uint64_t id, int updates, bool commit) {
    auto b = e.append(RecordType::BEGIN, id, kNullLsn, {});
    if (!b.ok()) return kNullLsn;
    Lsn prev = b.value();
    for (int i = 0; i < updates; ++i) {
        auto u = e.append(RecordType::UPDATE, id, prev,
                          body_of("u" + std::to_string(i)));
        if (!u.ok()) return kNullLsn;
        prev = u.value();
    }
    const auto end = e.append(commit ? RecordType::COMMIT
                                     : RecordType::ABORT,
                              id, prev, {});
    if (!end.ok()) return kNullLsn;
    e.flush(end.value());
    return end.value();
}

// BEGIN + n 条 UPDATE，**不写** COMMIT/ABORT：模拟「崩溃瞬间仍在运行」。
// 返回 BEGIN 的 LSN 与链尾的 LSN。
struct PartialTxn {
    Lsn begin{kNullLsn};
    Lsn last{kNullLsn};
};

PartialTxn write_txn_partial(WalEngine& e, uint64_t id, int updates) {
    auto b = e.append(RecordType::BEGIN, id, kNullLsn, {});
    if (!b.ok()) return PartialTxn{};
    Lsn prev = b.value();
    for (int i = 0; i < updates; ++i) {
        auto u = e.append(RecordType::UPDATE, id, prev,
                          body_of("u" + std::to_string(i)));
        if (!u.ok()) return PartialTxn{};
        prev = u.value();
    }
    e.flush(prev);
    return PartialTxn{b.value(), prev};
}

// A1: 全部已提交 → ATT 为空，commit_lsns 完整
void test_all_committed(const std::string& dir) {
    std::filesystem::remove_all(dir);
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        for (uint64_t id = 1; id <= 5; ++id) {
            CHECK(write_txn(e, id, 3, true) != kNullLsn);
        }
    }
    WalEngine e({dir});
    CHECK(e.open().ok());
    const AnalysisResult r = analyze(e, 1, kMaxLsn);
    CHECK_MSG(r.active_txns.empty(),
              ("全部已提交时 ATT 应为空，实际 " +
               std::to_string(r.active_txns.size()) + " 项").c_str());
    CHECK_MSG(r.commit_lsns.size() == 5, "应记录 5 个 COMMIT");
    CHECK_MSG(r.broken_chains == 0, "日志完整，不应有断链");
    CHECK_MSG(r.n_begin == 5 && r.n_commit == 5 && r.n_update == 15,
              "记录类型计数不正确");
    CHECK_MSG(r.max_lsn == kNullLsn, "无活跃事务时 Undo 起点应为 kNullLsn");

    // 链校验必须通过
    CHECK(verify_txn_chains(e, 1, kMaxLsn).ok());
}

// A2: 崩溃留下未提交事务 → 留在 ATT，max_lsn 为其 last_lsn
void test_uncommitted_in_att(const std::string& dir) {
    std::filesystem::remove_all(dir);
    Lsn active_last = kNullLsn;
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        CHECK(write_txn(e, 1, 2, true) != kNullLsn);
        // 事务 2 只写 BEGIN + UPDATE，不提交 —— 模拟崩溃
        auto b = e.append(RecordType::BEGIN, 2, kNullLsn, {});
        CHECK(b.ok());
        auto u = e.append(RecordType::UPDATE, 2, b.value(), body_of("x"));
        CHECK(u.ok());
        active_last = u.value();
        CHECK(e.flush(active_last).ok());
    }
    WalEngine e({dir});
    CHECK(e.open().ok());
    const AnalysisResult r = analyze(e, 1, kMaxLsn);
    CHECK_MSG(r.active_txns.size() == 1, "应有 1 个活跃事务");
    if (r.active_txns.count(2)) {
        const TxnState& st = r.active_txns.at(2);
        CHECK_MSG(st.status == TxnStatus::kActive, "状态应为 ACTIVE");
        CHECK_MSG(!st.finished(), "未提交事务不应被视为 finished");
        CHECK_MSG(st.last_lsn == active_last,
                  ("last_lsn 应为最后一条 UPDATE 的 LSN " +
                   std::to_string(active_last) + "，实际 " +
                   std::to_string(st.last_lsn)).c_str());
        CHECK_MSG(st.first_lsn < st.last_lsn, "first_lsn 应小于 last_lsn");
    }
    CHECK_MSG(r.max_lsn == active_last,
              ("Undo 起点应为活跃事务的 last_lsn，实际 " +
               std::to_string(r.max_lsn)).c_str());
    CHECK_MSG(r.broken_chains == 0, "日志完整，不应有断链");
}

// A3: ABORT 的事务不算活跃（已回滚完毕）
void test_aborted_not_active(const std::string& dir) {
    std::filesystem::remove_all(dir);
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        CHECK(write_txn(e, 1, 2, true) != kNullLsn);
        CHECK(write_txn(e, 2, 2, false) != kNullLsn);   // ABORT
    }
    WalEngine e({dir});
    CHECK(e.open().ok());
    const AnalysisResult r = analyze(e, 1, kMaxLsn);
    CHECK_MSG(r.active_txns.empty(), "ABORT 的事务不应留在 ATT");
    CHECK_MSG(r.n_abort == 1, "应识别 1 个 ABORT");
    CHECK_MSG(r.commit_lsns.size() == 1, "只有 COMMIT 进 commit_lsns");
}

// A4: BEGIN 被 truncate 清除 —— 绝不能臆造 first_lsn = 0 的事务
//
// 这是 Analysis 最容易写错的地方：用 active_txns[txn_id] 凭空造条目，
// Undo 就会从 kNullLsn 起步，等于什么都不回滚 —— 静默丢失未提交数据。
void test_missing_begin_not_fabricated(const std::string& dir) {
    std::filesystem::remove_all(dir);
    Lsn update_lsn = kNullLsn;
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        auto b = e.append(RecordType::BEGIN, 1, kNullLsn, {});
        CHECK(b.ok());
        auto u = e.append(RecordType::UPDATE, 1, b.value(), body_of("y"));
        CHECK(u.ok());
        update_lsn = u.value();
        CHECK(e.flush(update_lsn).ok());
    }
    // 场景不是「删除 BEGIN」而是「扫描区间不含 BEGIN」——
    // truncate 只能删尾部，删不掉日志头部的 BEGIN。真实成因是
    // Analysis 从检查点 LSN 起扫，而事务的 BEGIN 早于该点。
    // 效果等价：事务的第一条可见记录不是 BEGIN。
    const Lsn begin_lsn = 1;
    CHECK_MSG(begin_lsn < update_lsn, "BEGIN 应早于 UPDATE");

    WalEngine e({dir});
    CHECK(e.open().ok());
    const auto recs = e.scan(begin_lsn + 1, kMaxLsn);
    CHECK(recs.ok());
    CHECK_MSG(recs.value().size() == 1, "扫描区间应只剩 UPDATE 一条");

    const AnalysisResult r = analyze(e, begin_lsn + 1, kMaxLsn);
    // 关键：绝不能出现 first_lsn == kNullLsn 的条目
    for (const auto& kv : r.active_txns) {
        CHECK_MSG(kv.second.first_lsn != kNullLsn,
                  ("事务 " + std::to_string(kv.first) +
                   " 被臆造出来且 first_lsn 为 kNullLsn —— " +
                   "Undo 会从 0 起步，等于什么都不回滚").c_str());
    }
    CHECK_MSG(r.broken_chains > 0,
              "BEGIN 缺失必须被计入 broken_chains，让调用方知道日志不完整");

    // 链校验在**同一区间**上也必须报错。注意必须用 begin_lsn + 1：
    // BEGIN 记录本身还在文件里，若从 LSN 1 起扫它是可见的，链自然完整——
    // 这正是「Analysis 从检查点 LSN 起扫」与「从头扫」的差别。
    const Status st = verify_txn_chains(e, begin_lsn + 1, kMaxLsn);
    CHECK_MSG(!st.ok(), "BEGIN 不在扫描区间内时链校验必须报错");
    // 反向确认：从 LSN 1 扫则链完整，BEGIN 存在时不该报错
    CHECK_MSG(verify_txn_chains(e, 1, kMaxLsn).ok(),
              "BEGIN 在区间内时链校验应通过");
}

// A5: prev_lsn 断裂必须被检出
void test_broken_prev_lsn_detected(const std::string& dir) {
    std::filesystem::remove_all(dir);
    Lsn target = kNullLsn;
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        // 故意写一条 prev_lsn 指向不存在位置的 UPDATE
        auto b = e.append(RecordType::BEGIN, 1, kNullLsn, {});
        CHECK(b.ok());
        auto u1 = e.append(RecordType::UPDATE, 1, b.value(), body_of("a"));
        CHECK(u1.ok());
        auto u2 = e.append(RecordType::UPDATE, 1, 999999, body_of("b"));
        CHECK(u2.ok());
        auto c = e.append(RecordType::COMMIT, 1, u2.value(), {});
        CHECK(c.ok());
        target = c.value();
        CHECK(e.flush(target).ok());
    }
    WalEngine e({dir});
    CHECK(e.open().ok());
    const AnalysisResult r = analyze(e, 1, kMaxLsn);
    CHECK_MSG(r.broken_chains > 0, "prev_lsn 断裂必须被检出");
    const Status st = verify_txn_chains(e, 1, kMaxLsn);
    CHECK_MSG(!st.ok(), "链校验必须报错");
    CHECK_MSG(!st.ok() &&
                  st.error().find("chain broken") != std::string::npos,
              ("错误信息应指明 chain broken: " +
               (st.ok() ? std::string("(无错误)") : st.error())).c_str());
}

// A6: CLR 视为事务最后一条日志；Undo 起点取所有活跃事务的最大值
void test_clr_and_max_rec_lsn(const std::string& dir) {
    std::filesystem::remove_all(dir);
    Lsn clr_lsn = kNullLsn;
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        // 事务 1：活跃，last_lsn = 10 左右
        auto b1 = e.append(RecordType::BEGIN, 1, kNullLsn, {});
        CHECK(b1.ok());
        auto u1 = e.append(RecordType::UPDATE, 1, b1.value(), body_of("a"));
        CHECK(u1.ok());
        // 事务 2：活跃，last_lsn = CLR，更大
        auto b2 = e.append(RecordType::BEGIN, 2, kNullLsn, {});
        CHECK(b2.ok());
        auto u2 = e.append(RecordType::UPDATE, 2, b2.value(), body_of("b"));
        CHECK(u2.ok());
        // CLR：Undo 过程中写的补偿日志，prev_lsn 重载为 undo_next_lsn
        auto clr = e.append(RecordType::CLR, 2, kNullLsn, body_of("undo"));
        CHECK(clr.ok());
        clr_lsn = clr.value();
        CHECK(e.flush(clr_lsn).ok());
    }
    WalEngine e({dir});
    CHECK(e.open().ok());
    const AnalysisResult r = analyze(e, 1, kMaxLsn);
    CHECK_MSG(r.active_txns.size() == 2, "两个事务都应活跃");
    CHECK_MSG(r.n_clr == 1, "应识别 1 条 CLR");
    CHECK_MSG(r.max_lsn == clr_lsn,
              ("Undo 起点应为最大的 last_lsn（CLR）" +
               std::to_string(clr_lsn) + "，实际 " +
               std::to_string(r.max_lsn)).c_str());
    if (r.active_txns.count(2)) {
        CHECK_MSG(r.active_txns.at(2).last_lsn == clr_lsn,
                  "事务 2 的 last_lsn 应为 CLR 的 LSN");
    }
}

// A7: 多个活跃事务时，Undo 起点取最大而非最小（ARIES 的 max-recLSN）
void test_max_rec_lsn_across_txns(const std::string& dir) {
    std::filesystem::remove_all(dir);
    Lsn latest = kNullLsn;
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        for (uint64_t id = 1; id <= 4; ++id) {
            auto b = e.append(RecordType::BEGIN, id, kNullLsn, {});
            CHECK(b.ok());
            auto u = e.append(RecordType::UPDATE, id, b.value(),
                              body_of("t" + std::to_string(id)));
            CHECK(u.ok());
            if (id == 4) latest = u.value();
        }
        CHECK(e.flush(latest).ok());
    }
    WalEngine e({dir});
    CHECK(e.open().ok());
    const AnalysisResult r = analyze(e, 1, kMaxLsn);
    CHECK_MSG(r.active_txns.size() == 4, "4 个事务都应活跃");
    CHECK_MSG(r.max_lsn == latest,
              ("Undo 起点应为各活跃事务 last_lsn 的最大值 " +
               std::to_string(latest) + "，实际 " +
               std::to_string(r.max_lsn)).c_str());
}

// A8: analyze_seeded 必须让「BEGIN 早于扫描起点」的事务不再算链断裂
//
// 这是恢复路径的前提。检查点经常在有事务正在运行时产生，那些事务的 BEGIN
// 落在扫描区间之前。没有种子时它们会被判成「BEGIN 不在区间内」→
// broken_chains++ → recover() 直接拒绝 —— 于是「在有活跃事务时做检查点」
// 变成一件会让下次恢复彻底失败的事。
void test_seeded_analysis_survives_begin_before_range(
    const std::string& dir) {
    std::filesystem::remove_all(dir);
    {
        WalEngine e({dir});
        CHECK(e.open().ok());

    // 事务 7：BEGIN + 一条 UPDATE，然后停在这里（模拟「检查点时刻仍在运行」）
    const PartialTxn t7 = write_txn_partial(e, 7, 1);
    CHECK(t7.begin != kNullLsn);

    // 假装检查点写在这个 LSN 上（Analysis 从它之后开始扫）
    const Lsn ckpt_lsn = e.next_lsn();

    // 检查点之后，事务 7 又写了一条
    const auto u2 = e.append(RecordType::UPDATE, 7, t7.last,
                             body_of("after-ckpt"));
    CHECK(u2.ok());
    e.flush(u2.value());

    // 检查点的 ATT 快照：事务 7 活跃，last_lsn = 检查点时刻的末条
    std::map<uint64_t, TxnState> seed;
    TxnState st;
    st.first_lsn = t7.begin;
    st.last_lsn = t7.last;
    st.status = TxnStatus::kActive;
    seed[7] = st;

    const AnalysisResult an = analyze_seeded(e, seed, ckpt_lsn, e.next_lsn());
    CHECK_MSG(an.broken_chains == 0,
              "有种子时不应有链断裂，实际 " + std::to_string(an.broken_chains));
    CHECK_MSG(an.active_txns.count(7) == 1, "事务 7 应在增量之后仍活跃");
    const auto it7 = an.active_txns.find(7);
    if (it7 != an.active_txns.end()) {
        CHECK_MSG(it7->second.last_lsn == u2.value(),
                  "种子的 last_lsn 必须被增量推进到最后一条");
        CHECK_MSG(it7->second.first_lsn == t7.begin,
                  "first_lsn 必须来自种子，不能被增量覆盖成检查点后的 LSN");
    }

    // 同一份日志不给种子：同样的记录必然被判成链断裂 —— 证明种子是必需的，
    // 也就是为什么 recover() 必须用 analyze_seeded 而不能调 analyze。
    const AnalysisResult bare = analyze(e, ckpt_lsn, e.next_lsn());
    CHECK_MSG(bare.broken_chains != 0,
              "没有种子时同一条记录必然判为「BEGIN 不在区间内」");

    // 种子里已 COMMIT 的事务不该被留在 ATT。
    //
    // 这个状态真实可达：commit() 先 append COMMIT，再从注册表摘除；检查点若
    // 正好插在两步之间，快照里就是「已提交但仍在表里」。若不剔除，
    // recover() 会去 Undo 一个已提交事务，把已提交数据改回去。
    std::map<uint64_t, TxnState> done_seed;
    TxnState done;
    done.first_lsn = t7.begin;
    done.last_lsn = u2.value();
    done.commit_lsn = u2.value();
    done.status = TxnStatus::kCommitted;
    done_seed[7] = done;
    const AnalysisResult merged = analyze_seeded(e, done_seed, e.next_lsn(),
                                                 e.next_lsn());
    CHECK_MSG(merged.active_txns.count(7) == 0,
              "种子里已提交的事务不得留在 ATT（否则 Undo 会回滚它）");

    // ABORT 同理：运行期 abort 已写完 CLR 与 ABORT，恢复不该再回滚一遍
    std::map<uint64_t, TxnState> abort_seed;
    TxnState ab;
    ab.first_lsn = t7.begin;
    ab.last_lsn = u2.value();
    ab.commit_lsn = u2.value();
    ab.status = TxnStatus::kAborted;
    abort_seed[7] = ab;
    const AnalysisResult aborted = analyze_seeded(e, abort_seed, e.next_lsn(),
                                                  e.next_lsn());
    CHECK_MSG(aborted.active_txns.count(7) == 0, "种子里已 abort 的事务不应留在 ATT");
    }   // 先关掉引擎（段文件仍被打开），再删目录

    std::filesystem::remove_all(dir);
}

}  // namespace


// A9: 流式扫描与全量物化结果一致（跨段）
//
// 恢复路径已全部改用 scan_stream——它的正确性基准就是旧的 read_range：
// 两者的记录集合、顺序、内容必须逐条一致，尤其在跨段 + 历史段索引参与
// 定位的场景下。
void test_stream_scan_matches_read_range(const std::string& dir) {
    std::filesystem::remove_all(dir);
    {
        WalEngine e({dir, 8192});   // 小段容量，强制多次滚动
        CHECK(e.open().ok());
        for (uint64_t id = 1; id <= 8; ++id) {
            CHECK(write_txn(e, id, 6, true) != kNullLsn);
        }
        // 再加一个未提交事务，制造段尾活跃内容
        CHECK(write_txn(e, 99, 2, false) != kNullLsn);
    }
    WalEngine e({dir, 8192});
    CHECK(e.open().ok());

    const auto full = e.scan(1, e.next_lsn());
    CHECK_MSG(full.ok(), "全量 scan 应成功");

    std::vector<WalRecord> streamed;
    size_t delivered = 0;
    const Result<size_t> n = e.scan_stream(
        1, e.next_lsn(),
        [&](const WalRecord& r) {
            streamed.push_back(r);
            return Status::Ok();
        });
    CHECK_MSG(n.ok(), "流式 scan 应成功");
    CHECK_MSG(n.ok() && n.value() == streamed.size(),
              "交付计数应等于收集到的记录数");
    CHECK_MSG(streamed.size() == full.value().size(),
              ("流式与全量记录数不一致: " + std::to_string(streamed.size()) +
               " vs " + std::to_string(full.value().size())).c_str());
    for (size_t i = 0; i < streamed.size() && i < full.value().size(); ++i) {
        CHECK_MSG(streamed[i].header.lsn == full.value()[i].header.lsn &&
                      streamed[i].header.type == full.value()[i].header.type &&
                      streamed[i].header.prev_lsn ==
                          full.value()[i].header.prev_lsn &&
                      streamed[i].body == full.value()[i].body,
                  "记录逐条不一致（含 body）");
    }
    CHECK_MSG(verify_txn_chains(e, 1, e.next_lsn()).ok(), "日志链应完整");

    // sink 报错应中止迭代并向上传播
    int seen = 0;
    const Result<size_t> fail =
        e.scan_stream(1, e.next_lsn(), [&](const WalRecord&) {
            ++seen;
            return Status::Err("stop now");
        });
    CHECK_MSG(!fail.ok(), "sink 返回错误时 scan_stream 应向上传播");
    CHECK_MSG(seen == 1, "sink 报错后不得继续交付后续记录");
}

int main() {
    const std::string base = "analysis_data";
    std::filesystem::create_directories(base);

    test_all_committed(base + "/committed");
    test_uncommitted_in_att(base + "/uncommitted");
    test_aborted_not_active(base + "/aborted");
    test_missing_begin_not_fabricated(base + "/missing_begin");
    test_broken_prev_lsn_detected(base + "/broken_chain");
    test_clr_and_max_rec_lsn(base + "/clr");
    test_max_rec_lsn_across_txns(base + "/maxlsn");
    test_seeded_analysis_survives_begin_before_range(base + "/seeded");
    test_stream_scan_matches_read_range(base + "/stream_scan");

    std::filesystem::remove_all(base);

    if (failures == 0) {
        std::printf("ANALYSIS TESTS OK\n");
        return 0;
    }
    std::printf("ANALYSIS TESTS FAILED: %d checks\n", failures);
    return 1;
}
