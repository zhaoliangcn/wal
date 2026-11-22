// redo_test.cpp —— ARIES Redo / Undo 测试
//
// 重点是三条容易搞反的语义：
//   1. Redo 的幂等判据是 page_lsn >= rec.lsn 跳过
//   2. CLR 重放必须用 before-image（回滚动作本身）
//   3. Undo 时 page_lsn 必须是 CLR 的 LSN，不是原记录的 LSN
//
// 第 2、3 条若搞错，undo 会被静默反转——回滚看起来成功了，数据却是错的。
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "wal/analysis.h"
#include "wal/buffer_pool.h"
#include "wal/data_record.h"
#include "wal/redo.h"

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

// 内存 PageStore：write 之后必须 sync 才算持久化。
// 单独记录 persisted/dirty 两份视图，才能断言「sync 失败时页未被标干净」。
class MemStore : public PageStore {
public:
    Status read(PageId id, std::vector<std::byte>& out) override {
        auto it = pages.find(id);
        out = std::vector<std::byte>(kPageSize, std::byte{0});
        if (it != pages.end()) out = it->second;
        return Status::Ok();
    }
    Status write(PageId id, const std::vector<std::byte>& data) override {
        pending[id] = data;
        ++writes;
        return Status::Ok();
    }
    Status sync() override {
        ++syncs;
        if (fail_sync) return Status::Err("injected sync failure");
        for (auto& kv : pending) pages[kv.first] = kv.second;
        pending.clear();
        return Status::Ok();
    }

    std::string text(PageId id, size_t off, size_t n) const {
        auto it = pages.find(id);
        const std::vector<std::byte>* d;
        std::vector<std::byte> tmp;
        if (it != pages.end()) {
            d = &it->second;
        } else {
            tmp.assign(kPageSize, std::byte{0});
            d = &tmp;
        }
        return std::string(reinterpret_cast<const char*>(d->data()) + off, n);
    }

    std::map<PageId, std::vector<std::byte>> pages;
    std::map<PageId, std::vector<std::byte>> pending;
    bool fail_sync{false};
    int writes = 0, syncs = 0;
};

std::vector<std::byte> sbytes(const std::string& s) {
    std::vector<std::byte> b(s.size());
    if (!s.empty()) std::memcpy(b.data(), s.data(), s.size());
    return b;
}

// 构造一条「把 page 的 [off, off+len) 改成 new_val」的 UPDATE 记录。
// old_val / new_val 必须**等长**：undo 是字节区间拷贝，无法缩短区间
// （见 data_record.h）。
std::vector<std::byte> update_body(PageId page, size_t off,
                                   const std::string& old_val,
                                   const std::string& new_val) {
    CHECK_MSG(old_val.size() == new_val.size(),
              "测试里的 update 必须等长：undo 无法缩短字节区间");
    DataChange c;
    c.page_id = page;
    c.offset_in_page = static_cast<uint32_t>(off);
    c.old_value = sbytes(old_val);
    c.new_value = sbytes(new_val);
    return encode_data_change(c);
}

// 页内容变更走 apply_bytes（池锁内 memcpy + 标脏），与生产代码同一条锁纪律。
void set_text(BufferPool& pool, PageId id, size_t off, const std::string& s,
              Lsn lsn) {
    const Status st = pool.apply_bytes(id, static_cast<uint32_t>(off),
                                      reinterpret_cast<const std::byte*>(s.data()),
                                      s.size(), lsn);
    CHECK_MSG(st.ok(), ("set_text: " + st.error()).c_str());
}

std::string get_text(BufferPool& pool, PageId id, size_t off, size_t n) {
    Result<Page*> p = pool.fetch_page(id);
    CHECK(p.ok());
    if (!p.ok()) return std::string();
    std::string s(reinterpret_cast<const char*>(p.value()->data.data()) + off, n);
    CHECK(pool.unpin_page(id).ok());
    return s;
}

// R1: DataChange 编解码往返
void test_data_record_roundtrip(const std::string& base) {
    DataChange c;
    c.page_id = 12345;
    c.offset_in_page = 64;
    c.old_value = sbytes("old-value");
    c.new_value = sbytes("new-value");

    const std::vector<std::byte> enc = encode_data_change(c);
    CHECK_MSG(enc.size() == kDataRecordHeaderSize + 9 + 9, "编码长度应为头 + 9 + 9");

    const Result<DataChange> dec = decode_data_change(enc);
    CHECK(dec.ok());
    CHECK(dec.value().page_id == c.page_id);
    CHECK(dec.value().offset_in_page == c.offset_in_page);
    CHECK(dec.value().old_value == c.old_value);
    CHECK(dec.value().new_value == c.new_value);

    // 截断的 body 必须报错，不能读出越界
    std::vector<std::byte> trunc(enc.begin(), enc.begin() + 10);
    CHECK_MSG(!decode_data_change(trunc).ok(), "截断的 body 必须报错");
    // 空 body 不是数据记录
    CHECK_MSG(!is_data_change({}), "空 body 不应是数据记录");
    CHECK(is_data_change(enc));
}

// R2: redo 起点 = DPT 中 recLSN 的最小值
void test_compute_redo_start(const std::string& base) {
    DirtyPageTable dpt;
    CHECK_MSG(compute_redo_start(dpt) == kNullLsn, "空 DPT 无页需 redo");

    dpt[10] = 100;
    dpt[20] = 50;
    dpt[30] = 900;
    CHECK_MSG(compute_redo_start(dpt) == 50, "redo 起点应是 recLSN 的最小值");

    // recLSN 为 kNullLsn 的条目不参与（不应出现在真实 DPT 里，但别炸）
    dpt[40] = kNullLsn;
    CHECK_MSG(compute_redo_start(dpt) == 50, "kNullLsn 的 recLSN 应被忽略");
}

// R3: redo 重放正向更新，且幂等
void test_redo_applies_and_is_idempotent(const std::string& base) {
    const std::string wal_dir = base + "/redo_idem";
    std::filesystem::remove_all(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto store = std::unique_ptr<MemStore>(new MemStore());
    BufferPool pool(std::move(store), BufferPoolOptions{16});

    // 已提交事务：写 2 条 UPDATE，但页尚未刷盘
    Lsn prev = kNullLsn;
    auto b1 = wal.append(RecordType::BEGIN, 7, kNullLsn, {});
    CHECK(b1.ok());
    prev = b1.value();
    auto u1 = wal.append(RecordType::UPDATE, 7, prev,
                         update_body(1, 0, "aaaa", "bbbb"));
    CHECK(u1.ok());
    prev = u1.value();
    auto u2 = wal.append(RecordType::UPDATE, 7, prev,
                         update_body(1, 100, "cccc", "dddd"));
    CHECK(u2.ok());
    prev = u2.value();
    auto cm = wal.append(RecordType::COMMIT, 7, prev, {});
    CHECK(cm.ok());
    CHECK(wal.flush(cm.value()).ok());

    // 第一次 redo：应全部应用
    auto r1 = redo(wal, pool, 1, cm.value() + 1);
    CHECK_MSG(r1.ok(), "redo 应成功");
    CHECK_MSG(r1.value().applied == 2, "两条 UPDATE 都应被应用");
    CHECK_MSG(get_text(pool, 1, 0, 4) == "bbbb", "页应含新值 bbbb");
    CHECK_MSG(get_text(pool, 1, 100, 4) == "dddd", "页应含新值 dddd");

    // 第二次 redo：应全部跳过（幂等）
    auto r2 = redo(wal, pool, 1, cm.value() + 1);
    CHECK(r2.ok());
    CHECK_MSG(r2.value().applied == 0, "重复 redo 不应再改页");
    CHECK_MSG(r2.value().skipped == 2, "重复 redo 应全部跳过");
    CHECK_MSG(get_text(pool, 1, 0, 4) == "bbbb", "页内容不应改变");
}

// R4: page_lsn 高于记录 LSN 时跳过（已刷盘的页）
void test_redo_skips_when_page_lsn_ahead(const std::string& base) {
    const std::string wal_dir = base + "/redo_ahead";
    std::filesystem::remove_all(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto store = std::unique_ptr<MemStore>(new MemStore());
    BufferPool pool(std::move(store), BufferPoolOptions{16});

    auto u = wal.append(RecordType::UPDATE, 1, kNullLsn,
                        update_body(2, 0, "1111", "2222"));
    CHECK(u.ok());
    CHECK(wal.flush(u.value()).ok());

    // 页已被别的、LSN 更大的记录更新过 —— 旧记录不该覆盖它
    set_text(pool, 2, 0, "9999", u.value() + 50);

    auto r = redo(wal, pool, 1, u.value() + 1);
    CHECK(r.ok());
    CHECK_MSG(r.value().applied == 0, "page_lsn 更大的页应跳过旧记录");
    CHECK_MSG(r.value().skipped == 1, "应记为 skipped");
    CHECK_MSG(get_text(pool, 2, 0, 4) == "9999", "页内容不应被旧记录覆盖");
}

// R5: CLR 重放必须用 before-image —— 本文件最关键的一条
//
// CLR 的 body 与原记录相同（记录同一处修改），但重放它意味着「执行那个
// 已完成的回滚」，所以要写回 before-image。若按 after-image 重放，已撤销的
// 修改会被重新应用回去。
void test_redo_clr_uses_before_image(const std::string& base) {
    const std::string wal_dir = base + "/redo_clr";
    std::filesystem::remove_all(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto store = std::unique_ptr<MemStore>(new MemStore());
    BufferPool pool(std::move(store), BufferPoolOptions{16});

    // 日志：BEGIN, UPDATE("aaaa"->"bbbb"), CLR(同 body, prev=undo_next),
    //       ABORT
    auto b = wal.append(RecordType::BEGIN, 3, kNullLsn, {});
    CHECK(b.ok());
    const auto body = update_body(5, 0, "aaaa", "bbbb");
    auto u = wal.append(RecordType::UPDATE, 3, b.value(), body);
    CHECK(u.ok());
    auto clr = wal.append(RecordType::CLR, 3, kNullLsn, body);
    CHECK(clr.ok());
    auto ab = wal.append(RecordType::ABORT, 3, clr.value(), {});
    CHECK(ab.ok());
    CHECK(wal.flush(ab.value()).ok());

    auto r = redo(wal, pool, 1, ab.value() + 1);
    CHECK(r.ok());
    CHECK_MSG(r.value().clr_seen == 1, "应遇到 1 条 CLR");
    CHECK_MSG(r.value().clr_applied == 1, "CLR 应被应用");
    CHECK_MSG(get_text(pool, 5, 0, 4) == "aaaa",
              "CLR 必须重放 before-image（aaaa），不是 after-image（bbbb）");
}

// R6: undo 恢复 before-image，并为每条记录写 CLR、每个事务写 ABORT
void test_undo_restores_before_image(const std::string& base) {
    const std::string wal_dir = base + "/undo_basic";
    std::filesystem::remove_all(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto store = std::unique_ptr<MemStore>(new MemStore());
    MemStore* raw = store.get();
    BufferPool pool(std::move(store), BufferPoolOptions{16});

    // 事务 1：BEGIN, UPDATE(page1 "aaaa"->"bbbb"), 未提交
    Lsn p1 = kNullLsn;
    auto b1 = wal.append(RecordType::BEGIN, 1, kNullLsn, {});
    CHECK(b1.ok());
    p1 = b1.value();
    auto u1 = wal.append(RecordType::UPDATE, 1, p1,
                         update_body(1, 0, "aaaa", "bbbb"));
    CHECK(u1.ok());
    p1 = u1.value();

    // 事务 2：BEGIN, UPDATE(page2 "cccc"->"dddd"), 已提交
    Lsn p2 = kNullLsn;
    auto b2 = wal.append(RecordType::BEGIN, 2, kNullLsn, {});
    CHECK(b2.ok());
    p2 = b2.value();
    auto u2 = wal.append(RecordType::UPDATE, 2, p2,
                         update_body(2, 0, "cccc", "dddd"));
    CHECK(u2.ok());
    p2 = u2.value();
    auto cm2 = wal.append(RecordType::COMMIT, 2, p2, {});
    CHECK(cm2.ok());
    CHECK(wal.flush(cm2.value()).ok());

    // 把两个页的改动都应用到内存页（模拟崩溃时页已改未刷）
    set_text(pool, 1, 0, "bbbb", u1.value());
    set_text(pool, 2, 0, "dddd", u2.value());

    const AnalysisResult an = analyze(wal, 1, cm2.value() + 1);
    CHECK_MSG(an.active_txns.size() == 1, "只有事务 1 仍活跃");
    CHECK_MSG(an.active_txns.count(1) == 1, "事务 1 应在 ATT 中");
    CHECK_MSG(an.active_txns.count(2) == 0, "已提交事务不应留在 ATT");

    auto ur = undo(wal, pool, an);
    CHECK_MSG(ur.ok(), "undo 应成功");
    CHECK_MSG(ur.value().records_undone == 1, "只应回滚事务 1 的 1 条记录");
    CHECK_MSG(ur.value().clrs_written == 1, "每条回滚应写 1 条 CLR");
    CHECK_MSG(ur.value().txns_aborted == 1, "事务 1 应写 ABORT");

    // 事务 1 的页回到 before-image；事务 2 的页不动
    CHECK_MSG(get_text(pool, 1, 0, 4) == "aaaa", "事务 1 的页应被回滚为 aaaa");
    CHECK_MSG(get_text(pool, 2, 0, 4) == "dddd", "已提交事务 2 的页不应被回滚");

    // 回滚必须已落盘（flush_dirty → sync）
    CHECK_MSG(raw->text(1, 0, 4) == "aaaa", "回滚结果必须已持久化到 page store");
}

// R7: undo 时 page_lsn 必须是 CLR 的 LSN，不是原记录的 LSN
//
// 若设成原记录 LSN，后续 Redo 重放到那条 CLR 时因 page_lsn < clr.lsn 而
// 把刚撤销的改动又应用一遍——undo 被静默反转。
void test_undo_sets_page_lsn_to_clr(const std::string& base) {
    const std::string wal_dir = base + "/undo_clr_lsn";
    std::filesystem::remove_all(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto store = std::unique_ptr<MemStore>(new MemStore());
    BufferPool pool(std::move(store), BufferPoolOptions{16});

    auto b = wal.append(RecordType::BEGIN, 9, kNullLsn, {});
    CHECK(b.ok());
    const auto body = update_body(6, 0, "old1", "new1");
    auto u = wal.append(RecordType::UPDATE, 9, b.value(), body);
    CHECK(u.ok());
    CHECK(wal.flush(u.value()).ok());

    set_text(pool, 6, 0, "new1", u.value());

    const AnalysisResult an = analyze(wal, 1, u.value() + 1);
    CHECK(an.active_txns.size() == 1);

    auto ur = undo(wal, pool, an);
    CHECK(ur.ok());
    CHECK_MSG(ur.value().clrs_written == 1, "应写 1 条 CLR");

    // CLR 的 LSN 比原记录大；页的 page_lsn 必须等于 CLR 的 LSN
    const auto all = wal.scan(1, wal.next_lsn());
    CHECK(all.ok());
    Lsn clr_lsn_real = kNullLsn;
    for (const WalRecord& r : all.value()) {
        if (static_cast<RecordType>(r.header.type) == RecordType::CLR) {
            clr_lsn_real = r.header.lsn;
        }
    }
    CHECK_MSG(clr_lsn_real != kNullLsn, "应能在日志里找到 CLR");

    Result<Page*> pg = pool.fetch_page(6);
    CHECK(pg.ok());
    if (pg.ok()) {
        CHECK_MSG(pg.value()->page_lsn == clr_lsn_real,
                  "page_lsn 必须等于 CLR 的 LSN，而非原记录的 LSN");
        CHECK(pool.unpin_page(6).ok());
    }

    // 再跑一遍 redo + undo：应完全不再改动页（幂等）
    auto r = redo(wal, pool, 1, wal.next_lsn());
    CHECK(r.ok());
    CHECK_MSG(r.value().applied == 0,
              "重放时 CLR 应被跳过（page_lsn == clr.lsn），不应重新应用");
    CHECK_MSG(get_text(pool, 6, 0, 4) == "old1",
              "重放后页必须仍是 before-image，undo 未被反转");
}

// R8: 崩溃式 undo —— 上次 undo 写到一半，本次应接着回滚，且不重复回滚
void test_undo_resumes_after_clr(const std::string& base) {
    const std::string wal_dir = base + "/undo_resume";
    std::filesystem::remove_all(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto store = std::unique_ptr<MemStore>(new MemStore());
    BufferPool pool(std::move(store), BufferPoolOptions{16});

    // 一个事务 3 条更新
    Lsn prev = kNullLsn;
    auto b = wal.append(RecordType::BEGIN, 4, kNullLsn, {});
    CHECK(b.ok());
    prev = b.value();
    auto u1 = wal.append(RecordType::UPDATE, 4, prev,
                         update_body(10, 0, "v1o", "v1n"));
    CHECK(u1.ok());
    prev = u1.value();
    auto u2 = wal.append(RecordType::UPDATE, 4, prev,
                         update_body(20, 0, "v2o", "v2n"));
    CHECK(u2.ok());
    prev = u2.value();
    auto u3 = wal.append(RecordType::UPDATE, 4, prev,
                         update_body(30, 0, "v3o", "v3n"));
    CHECK(u3.ok());
    CHECK(wal.flush(u3.value()).ok());

    set_text(pool, 10, 0, "v1n", u1.value());
    set_text(pool, 20, 0, "v2n", u2.value());
    set_text(pool, 30, 0, "v3n", u3.value());

    // 模拟「上次 undo 只回滚了最后一条就崩溃」：手工写一条 CLR，链指向
    // u2（即 u3 已被回滚）
    const auto body3 = update_body(30, 0, "v3o", "v3n");
    auto clr = wal.append(RecordType::CLR, 4, u2.value(), body3);
    CHECK(clr.ok());
    CHECK(wal.flush(clr.value()).ok());
    set_text(pool, 30, 0, "v3o", clr.value());   // 该条已回滚

    const AnalysisResult an = analyze(wal, 1, wal.next_lsn());
    CHECK_MSG(an.active_txns.size() == 1, "事务 4 仍活跃（无 COMMIT/ABORT）");

    auto ur = undo(wal, pool, an);
    CHECK(ur.ok());
    CHECK_MSG(ur.value().records_undone == 2,
              "应只回滚 u1、u2 两条；u3 已有 CLR，不重复回滚");

    CHECK_MSG(get_text(pool, 10, 0, 3) == "v1o", "u1 应被回滚");
    CHECK_MSG(get_text(pool, 20, 0, 3) == "v2o", "u2 应被回滚");
    CHECK_MSG(get_text(pool, 30, 0, 3) == "v3o", "u3 保持已回滚状态");
}

// R9: 完整恢复流程 —— DPT 接入：只 redo 脏页区间，再 undo 未提交事务
void test_full_recovery_with_dpt(const std::string& base) {
    const std::string wal_dir = base + "/full_recovery";
    std::filesystem::remove_all(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto store = std::unique_ptr<MemStore>(new MemStore());
    MemStore* raw = store.get();
    BufferPool pool(std::move(store), BufferPoolOptions{32});

    // ---- 阶段 1：事务 1（已提交）改了 page 100，页已刷盘
    Lsn p1 = kNullLsn;
    auto b1 = wal.append(RecordType::BEGIN, 1, kNullLsn, {});
    CHECK(b1.ok());
    p1 = b1.value();
    auto u1 = wal.append(RecordType::UPDATE, 1, p1,
                         update_body(100, 0, "orig", "cmtd"));
    CHECK(u1.ok());
    p1 = u1.value();
    auto cm1 = wal.append(RecordType::COMMIT, 1, p1, {});
    CHECK(cm1.ok());
    CHECK(wal.flush(cm1.value()).ok());
    set_text(pool, 100, 0, "cmtd", u1.value());
    // 事务 1 的页已刷盘 → rec_lsn 上报后进入 DPT
    auto fr1 = pool.flush_dirty(wal);
    CHECK(fr1.ok());
    CHECK_MSG(fr1.value().rec_lsns.count(100) == 1, "刷盘后应上报 page 100 的 recLSN");

    // ---- 阶段 2：事务 2（未提交）改了 page 200，页未刷盘（模拟崩溃）
    Lsn p2 = kNullLsn;
    auto b2 = wal.append(RecordType::BEGIN, 2, kNullLsn, {});
    CHECK(b2.ok());
    p2 = b2.value();
    auto u2 = wal.append(RecordType::UPDATE, 2, p2,
                         update_body(200, 0, "KEEP0", "DIRTY"));
    CHECK(u2.ok());
    p2 = u2.value();
    CHECK(wal.flush(p2).ok());
    set_text(pool, 200, 0, "DIRTY", p2);
    // 故意不 flush_dirty → page 200 的改动只存在于内存

    // 重建页缓存模拟重启：只有已刷盘的 page 100 在存储里
    {
        auto store2 = std::unique_ptr<MemStore>(new MemStore(*raw));
        MemStore* fresh_store = store2.get();
        BufferPool fresh(std::move(store2), BufferPoolOptions{32});
        // fresh 里 page 100 = "cmtd"（已刷盘），page 200 = 零页（未刷盘）
        CHECK_MSG(fresh_store->text(100, 0, 4) == "cmtd", "重启后已刷盘的页应存在");
        CHECK_MSG(fresh_store->text(200, 0, 5) != "DIRTY",
                  "重启后未刷盘的页不应含内存中的改动");

        // DPT 由 flush_dirty 上报：这里直接用 rec_lsns 构造
        DirtyPageTable dpt;
        for (const auto& kv : fr1.value().rec_lsns) dpt[kv.first] = kv.second;
        const Lsn redo_start = compute_redo_start(dpt);
        CHECK_MSG(redo_start != kNullLsn, "DPT 非空，应有 redo 起点");

        // Redo：重放 [redo_start, end)
        const Lsn end = wal.next_lsn();
        auto rr = redo(wal, fresh, redo_start, end);
        CHECK_MSG(rr.ok(), "redo 应成功");
        // 已提交事务的改动应被 redo（幂等地 reaffirm），未提交事务的改动
        // 此刻也被 redo 出来了——ARIES 就是这样：Redo 是 history 重放，
        // 未提交事务由随后的 Undo 撤销。
        CHECK_MSG(get_text(fresh, 100, 0, 4) == "cmtd", "page 100 应为已提交的值");
        CHECK_MSG(get_text(fresh, 200, 0, 5) == "DIRTY", "Redo 后 page 200 反映了改动");

        // Analysis → Undo
        const AnalysisResult an = analyze(wal, redo_start, end);
        CHECK_MSG(an.active_txns.size() == 1, "只有事务 2 仍活跃");
        auto ur = undo(wal, fresh, an);
        CHECK(ur.ok());
        CHECK_MSG(ur.value().txns_aborted == 1, "事务 2 应被回滚");
// 注意：fresh 用的是 raw 的**副本**，故最终断言必须查 raw 之外的那份。
        // 这里改为让 fresh 直接接管 raw，断言才落在同一个 store 上。
        CHECK_MSG(get_text(fresh, 200, 0, 5) == "KEEP0",
                  "未提交事务的改动必须被撤销为原值 KEEP0");

        // undo() 内部已调用 flush_dirty，回滚此时**已经落盘**——所以这里
        // pages_written 必为 0。断言写成「undo 后无脏页残留」才是对的。
        CHECK_MSG(fresh.dirty_count() == 0, "undo 返回后不应有脏页残留");
        auto fr2 = fresh.flush_dirty(wal);
        CHECK_MSG(fr2.ok(), "重复 flush 应成功且无操作");
        CHECK_MSG(fr2.value().pages_written == 0, "重复 flush 不应重复写页");
        // 断言落在 fresh_store 上：fresh 接管的是 raw 的副本，不是 raw 本身
        CHECK_MSG(fresh_store->text(100, 0, 4) == "cmtd", "已提交数据应持久化");
        CHECK_MSG(fresh_store->text(200, 0, 5) == "KEEP0",
                  "回滚结果必须已持久化到 page store");
    }
}

// R10: 损坏的 data record body 在 redo 时必须报错，不能静默跳过

// R8: redo 的工作集超过池容量——恢复不得失败（S7 回归）
//
// 旧实现整段 redo 期间从不刷页：capacity=4、10 个不同页必报
// "buffer pool exhausted"。现在按容量分批刷脏，页变干净后可驱逐。
void test_redo_workload_exceeds_capacity(const std::string& base) {
    const std::string wal_dir = base + "/redo_over_capacity";
    std::filesystem::remove_all(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto store = std::unique_ptr<MemStore>(new MemStore());
    MemStore* raw = store.get();
    BufferPool pool(std::move(store), BufferPoolOptions{4});   // 刻意很小

    // 10 个不同页的 UPDATE（同一事务，简化场景：redo 不依赖 BEGIN/COMMIT）
    Lsn prev = kNullLsn;
    for (int p = 1; p <= 10; ++p) {
        auto u = wal.append(RecordType::UPDATE, 1,
                            prev, update_body(static_cast<PageId>(p), 0,
                                              "old0", "new0"));
        CHECK(u.ok());
        prev = u.value();
    }
    CHECK(wal.flush(prev).ok());

    // 页缓存是空的：全部改动都要在 redo 中应用
    const auto rr = redo(wal, pool, 1, wal.next_lsn());
    CHECK_MSG(rr.ok(), ("redo 应成功: " + (rr.ok() ? std::string() : rr.error())).c_str());
    CHECK_MSG(rr.ok() && rr.value().applied == 10, "10 条记录都应被应用");
    // 分批刷脏必须已发生：所有页最终都已持久化
    for (int p = 1; p <= 10; ++p) {
        CHECK_MSG(raw->text(static_cast<PageId>(p), 0, 4) == "new0",
                  "每个页的内容都应已落盘");
    }
}

// R9: 恢复期 Undo 按**全局 LSN 降序**交错回滚（M7 回归）
//
// 两个未提交事务交错写同一字节：T1: u1(X→Y)、u3(Z→W)；T2: u2(Y→Z)。
// 逐个事务回滚会得到 Y（T2 的 before-image，把时序压扁了）；
// 全局降序回滚必须得到 X——最早那条 loser 更新之前的状态。
void test_undo_global_lsn_order(const std::string& base) {
    const std::string wal_dir = base + "/undo_global_order";
    std::filesystem::remove_all(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto store = std::unique_ptr<MemStore>(new MemStore());
    BufferPool pool(std::move(store), BufferPoolOptions{16});

    // T1: BEGIN(1) u1(2: X→Y) ... u3(6: Z→W)   T2: BEGIN(3) u2(4: Y→Z)
    auto b1 = wal.append(RecordType::BEGIN, 1, kNullLsn, {});
    CHECK(b1.ok());
    auto u1 = wal.append(RecordType::UPDATE, 1, b1.value(),
                         update_body(1, 0, "XXXX", "YYYY"));
    CHECK(u1.ok());
    auto b2 = wal.append(RecordType::BEGIN, 2, kNullLsn, {});
    CHECK(b2.ok());
    auto u2 = wal.append(RecordType::UPDATE, 2, b2.value(),
                         update_body(1, 0, "YYYY", "ZZZZ"));
    CHECK(u2.ok());
    auto u3 = wal.append(RecordType::UPDATE, 1, u1.value(),
                         update_body(1, 0, "ZZZZ", "WWWW"));
    CHECK(u3.ok());
    CHECK(wal.flush(u3.value()).ok());

    // 崩溃时页上是 T1 最后写的 W
    set_text(pool, 1, 0, "WWWW", u3.value());

    const AnalysisResult an = analyze(wal, 1, wal.next_lsn());
    CHECK_MSG(an.broken_chains == 0, "构造的日志链应完整");
    CHECK_MSG(an.active_txns.size() == 2, "两个事务都应活跃");

    auto ur = undo(wal, pool, an);
    CHECK_MSG(ur.ok(), ("undo 应成功: " + (ur.ok() ? std::string() : ur.error())).c_str());
    CHECK_MSG(ur.ok() && ur.value().records_undone == 3, "3 条 loser 记录都应回滚");
    CHECK_MSG(ur.ok() && ur.value().txns_aborted == 2, "两个事务都应写 ABORT");

    // 全局降序：undo u3 → Z, undo u2 → Y, undo u1 → X。最终值是 X。
    CHECK_MSG(get_text(pool, 1, 0, 4) == "XXXX",
              "全局 LSN 序回滚后应回到最早 loser 更新之前的状态 XXXX");

    // 回滚写出的 CLR/ABORT 必须保持每个事务的链完整（下一次恢复能解析）
    CHECK_MSG(verify_txn_chains(wal, 1, wal.next_lsn()).ok(),
              "交错 CLR 之后的日志链必须完整");
}

// R10: 恢复期 Undo 的前置校验 —— loser 与 winner 写同一字节（roadmap 1.4a）
//
// 这种交错只在「无锁事务」下出现，而且**不能**靠回滚顺序救：loser 的
// before-image 记录的是它自己读到的旧值，winner 之后的写与它无干。旧实现
// 照样把 before-image 写回，已提交数据静默消失。
//
//   T1(loser): "XXXX"→"YYYY"（未提交）
//   T2(winner): "YYYY"→"ZZZZ"（已提交）
//   崩溃时页上是 ZZZZ
//
// 现在 undo() 在写 CLR 前校验「页当前值 == 待回滚记录的 after-image」，
// 不符即失败：**不写 CLR、不改页**，把「数据错但不报错」变成「明确报错」。
void test_undo_rejects_winner_clobber(const std::string& base) {
    const std::string wal_dir = base + "/undo_guard";
    std::filesystem::remove_all(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto store = std::unique_ptr<MemStore>(new MemStore());
    BufferPool pool(std::move(store), BufferPoolOptions{16});

    auto b1 = wal.append(RecordType::BEGIN, 1, kNullLsn, {});
    CHECK(b1.ok());
    auto u1 = wal.append(RecordType::UPDATE, 1, b1.value(),
                         update_body(1, 0, "XXXX", "YYYY"));
    CHECK(u1.ok());
    auto b2 = wal.append(RecordType::BEGIN, 2, kNullLsn, {});
    CHECK(b2.ok());
    auto u2 = wal.append(RecordType::UPDATE, 2, b2.value(),
                         update_body(1, 0, "YYYY", "ZZZZ"));
    CHECK(u2.ok());
    auto cm2 = wal.append(RecordType::COMMIT, 2, u2.value(), {});
    CHECK(cm2.ok());
    CHECK(wal.flush(cm2.value()).ok());

    // 崩溃时页上是 winner 的 ZZZZ（redo 之后的状态）
    set_text(pool, 1, 0, "ZZZZ", u2.value());

    const AnalysisResult an = analyze(wal, 1, cm2.value() + 1);
    CHECK_MSG(an.active_txns.size() == 1, "只有事务 1 仍活跃");
    CHECK_MSG(an.active_txns.count(1) == 1, "事务 1 应在 ATT 中");

    const Lsn lsn_before_undo = wal.next_lsn();
    const size_t mismatches_before = undo_verify_mismatches();
    const auto ur = undo(wal, pool, an);

    if (undo_verify_policy() == UndoVerify::kStrict) {
        CHECK_MSG(!ur.ok(), "loser 的回滚会覆盖 winner，必须显式失败");
        CHECK_MSG(ur.ok() || ur.error().find("after-image") != std::string::npos,
                  "错误信息应指明当前值不等于 after-image");
        CHECK_MSG(get_text(pool, 1, 0, 4) == "ZZZZ",
                  "被拒绝的回滚不得改页：已提交的 ZZZZ 必须还在");
        CHECK_MSG(wal.next_lsn() == lsn_before_undo,
                  "拒绝前不得写 CLR（否则下次 redo 会重放被拒绝的覆盖）");
        CHECK_MSG(undo_verify_mismatches() == mismatches_before + 1,
                  "不符计数应 +1");
    } else {
        // A/B 取证路径：off 精确复现旧行为（静默销毁已提交数据）。
        CHECK_MSG(ur.ok(), "WAL_UNDO_VERIFY=off 时应按旧行为放行");
        CHECK_MSG(get_text(pool, 1, 0, 4) == "XXXX",
                  "旧行为：winner 的 ZZZZ 被 loser 的 before-image 覆盖");
    }
}

// R13: Undo 链遍历与顺序扫描的 I/O 合并（roadmap 2.3）
//
// 判据不用「快了多少」（机器相关），用两个可数的东西：
//   · 顺序扫描时每次 pread 搬了多少条记录。旧路径是「每条记录两次 pread」
//     （头 + 体）＝ 0.5 条/次；顺序缓冲后是每 32 KiB 一次，几百条/次；
//   · 回滚一条 N 条记录的链需要几次 read_range_stream。旧路径每步一次
//     `scan(cur, cur+1)`＝ N 次；窗口预读后是 N/256 量级。
//
// A/B 照 1.4 的做法：WAL_READ_UNBUFFERED=1 关掉顺序缓冲（构造时读取），
// 同一用例反过来断言旧行为（pread ≥ 记录数）——改进是跑出来的，不是算出来的。
// 窗口预读没有开关（旧路径已删除），因此它用**绝对上界**断言：
// 旧实现必然等于 N，新实现必须 ≤ N/16。
namespace {

void set_env(const char* key, const char* value) {
#ifdef _WIN32
    _putenv_s(key, value);   // 空串 = 删除该变量
#else
    if (value == nullptr || *value == '\0') {
        unsetenv(key);
    } else {
        setenv(key, value, 1);
    }
#endif
}

struct IoNumbers {
    bool buffered{true};
    uint64_t scan_records{0};
    uint64_t scan_preads{0};
    uint64_t undo_calls{0};
    uint64_t undo_preads{0};
    size_t undone{0};
    int page_flushes{0};   // 回滚期间 PageStore::sync 的次数（= 刷盘批次）
};

// 建一份「单事务 N 条 UPDATE，崩溃时未提交」的日志，依次测量顺序扫描与
// 回滚的 I/O 计数。buffered 决定是否关掉顺序读缓冲（A/B 的另一半）。
//
// distinct_pages 决定链上的更新铺到几个页上：1 = 全部落在同一页（测「刷盘
// 次数」——按条数计数会刷 N/16 次，按脏页计数只刷到容量满为止）；取大于
// 池容量（16）的值则测「批量化没有把池撑爆」（旧实现自己就踩过 exhausted）。
IoNumbers measure_undo_io(const std::string& dir, size_t n, bool buffered,
                          size_t distinct_pages) {
    set_env("WAL_READ_UNBUFFERED", buffered ? "" : "1");
    std::filesystem::remove_all(dir);

    IoNumbers out;
    out.buffered = buffered;

    WalEngine wal({dir});   // 构造时读取 WAL_READ_UNBUFFERED
    CHECK(wal.open().ok());
    auto store_owner = std::unique_ptr<MemStore>(new MemStore());
    MemStore* store = store_owner.get();
    BufferPool pool(std::move(store_owner), BufferPoolOptions{16});

    // 每个页上「最后一条更新写下的值 + 它的 LSN」，用来摆出崩溃瞬间的现场：
    // 页上留着该页最新一次更新的 after-image（undo 的前置校验按它判）。
    std::vector<std::string> page_val(distinct_pages, "0000");
    std::vector<Lsn> page_lsn(distinct_pages, kNullLsn);

    const auto b = wal.append(RecordType::BEGIN, 7, kNullLsn, {});
    CHECK(b.ok());
    Lsn prev = b.value();
    for (size_t i = 1; i <= n; ++i) {
        const size_t slot = (i - 1) % distinct_pages;
        const PageId page = static_cast<PageId>(1 + slot);
        char nv[8];
        std::snprintf(nv, sizeof(nv), "%04zu", i % 10000);
        const std::string next_val(nv, 4);
        const auto u = wal.append(RecordType::UPDATE, 7, prev,
                                  update_body(page, 0, page_val[slot], next_val));
        CHECK(u.ok());
        prev = u.value();
        page_val[slot] = next_val;
        page_lsn[slot] = u.value();
    }
    CHECK(wal.flush(prev).ok());
    for (size_t slot = 0; slot < distinct_pages; ++slot) {
        if (page_lsn[slot] == kNullLsn) continue;   // 该页没被写过
        // 摆现场本身也会把池撑满（40 页 > 16 帧），中途刷一次。
        // 这些页的 page_lsn 都是真实 LSN（< WAL 末尾），刷盘安全；
        // page_flushes 从 syncs_before 起算，这里的刷盘不计入测量。
        if (pool.dirty_count() >= 8) {
            CHECK(pool.flush_dirty(wal).ok());
        }
        set_text(pool, static_cast<PageId>(1 + slot), 0, page_val[slot],
                 page_lsn[slot]);
    }

    // 1) 顺序扫描整份日志
    const auto s0 = wal.read_stats();
    size_t scanned = 0;
    const auto sc = wal.scan_stream(1, wal.next_lsn(), [&](const WalRecord&) {
        ++scanned;
        return Status::Ok();
    });
    CHECK(sc.ok());
    const auto s1 = wal.read_stats();
    out.scan_records = s1.records - s0.records;
    out.scan_preads = s1.preads - s0.preads;

    // 2) 回滚这条链（降序走完 n 步）
    const AnalysisResult an = analyze(wal, 1, wal.next_lsn());
    const auto u0 = wal.read_stats();
    const int syncs_before = store->syncs;
    const auto ur = undo(wal, pool, an);
    const auto u1 = wal.read_stats();
    out.undo_calls = u1.range_calls - u0.range_calls;
    out.undo_preads = u1.preads - u0.preads;
    out.undone = ur.ok() ? ur.value().records_undone : 0;
    out.page_flushes = store->syncs - syncs_before;
    CHECK_MSG(ur.ok(), ("undo 应成功: " + (ur.ok() ? std::string() : ur.error())).c_str());

    set_env("WAL_READ_UNBUFFERED", "");   // 还原，别影响后续用例
    return out;
}

}  // namespace

void test_undo_io_coalescing(const std::string& base) {
    const size_t kN = 1024;

    const IoNumbers buf = measure_undo_io(base + "/io_buffered", kN, true, 1);
    const IoNumbers old =
        measure_undo_io(base + "/io_unbuffered", kN, false, 1);
    // 40 个页 > 池容量 16：批量化必须既不撑爆池，也不按条数刷盘
    const IoNumbers wide = measure_undo_io(base + "/io_wide", kN, true, 40);

    std::printf("    buffered  : scan %llu rec/%llu pread | undo %llu calls/"
                "%llu pread, %d page flush (undone %zu)\n",
                (unsigned long long)buf.scan_records,
                (unsigned long long)buf.scan_preads,
                (unsigned long long)buf.undo_calls,
                (unsigned long long)buf.undo_preads, buf.page_flushes,
                buf.undone);
    std::printf("    unbuffered: scan %llu rec/%llu pread | undo %llu calls/"
                "%llu pread, %d page flush (undone %zu)\n",
                (unsigned long long)old.scan_records,
                (unsigned long long)old.scan_preads,
                (unsigned long long)old.undo_calls,
                (unsigned long long)old.undo_preads, old.page_flushes,
                old.undone);
    std::printf("    40 pages  : %d page flush (undone %zu)\n",
                wide.page_flushes, wide.undone);

    CHECK_MSG(buf.undone == kN, "整条链都应回滚");
    CHECK_MSG(old.undone == kN, "A/B 组也应回滚同样条数");
    CHECK_MSG(wide.undone == kN, "40 页超容量的链也应整条回滚（不得 exhausted）");

    // 顺序缓冲：每次 pread 至少 8 条记录（旧路径 0.5 条/次 → 至少 16 倍）
    if (buf.scan_preads != 0) {
        CHECK_MSG(buf.scan_records >= 8 * buf.scan_preads,
                  "顺序扫描应做到每次 pread ≥ 8 条记录");
    } else {
        CHECK_MSG(false, "顺序扫描应至少发生一次 pread");
    }
    // 关掉缓冲：回到「每条记录 ≥1 次 pread」的旧路径（头 + 体）
    CHECK_MSG(old.scan_preads >= old.scan_records,
              "WAL_READ_UNBUFFERED=1 应复现逐记录 pread 的旧行为");

    // 窗口预读：N 步链遍历只开 N/16 以下次读；旧实现是 N 次
    CHECK_MSG(buf.undo_calls <= kN / 16,
              "窗口预读应把 N 次链跳转压到 N/16 以内");
    // 回滚阶段的 pread：窗口 + 缓冲之后是个位/两位数（旧实现 ≈ 2N）
    CHECK_MSG(buf.undo_preads <= 64, "回滚千条链的 pread 次数应在两位数以内");
    CHECK_MSG(old.undo_preads >= kN / 2,
              "关闭缓冲后回滚的 pread 应回到 O(N) 量级");

    // 刷盘次数（1.3 之后每次刷盘 = 3 个 fsync，这是 2.3 要还的账）：
    // 1024 条全落在同一页，旧实现按条数计数 → ceil(1024/16) = 64 次；
    // 按脏页计数后，一个页永远填不满 16 帧，只剩收尾那一次。
    CHECK_MSG(buf.page_flushes <= 2,
              "同一页改 1024 次不应按条数刷盘（旧行为 64 次）");
    // 多页时仍必须分批刷：脏页到容量才刷。注意这里的次数**不可能**远小于
    // N/16——工作集 40 页 > 池容量 16 帧，每 16 次修改就必然要把 16 页推下去，
    // 这是容量决定的，不是策略浪费。所以只断言「没有退化成逐条刷盘」
    // （N 次）与「确实在批量刷」（≥2）两端。
    CHECK_MSG(wide.page_flushes >= 2,
              "多页超容量时必须分批刷盘（否则会在中途 exhausted）");
    CHECK_MSG(wide.page_flushes <= kN / 8,
              "多页刷盘次数应远小于逐条刷盘的 N 次");
}

void test_redo_rejects_corrupt_body(const std::string& base) {
    const std::string wal_dir = base + "/redo_corrupt";
    std::filesystem::remove_all(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto store = std::unique_ptr<MemStore>(new MemStore());
    BufferPool pool(std::move(store), BufferPoolOptions{16});

    // body 只有 8 字节，不足 24 字节头
    std::vector<std::byte> bad(8, std::byte{0xAB});
    auto u = wal.append(RecordType::UPDATE, 1, kNullLsn, bad);
    CHECK(u.ok());
    CHECK(wal.flush(u.value()).ok());

    auto r = redo(wal, pool, 1, u.value() + 1);
    CHECK_MSG(!r.ok(), "损坏的 data record body 必须报错");
}

// R11: sync 失败时 flush_dirty 必须失败且保持脏页
void test_flush_dirty_sync_failure_keeps_dirty(const std::string& base) {
    const std::string wal_dir = base + "/sync_fail";
    std::filesystem::remove_all(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto store = std::unique_ptr<MemStore>(new MemStore());
    MemStore* raw = store.get();
    BufferPool pool(std::move(store), BufferPoolOptions{8});

    auto u = wal.append(RecordType::UPDATE, 1, kNullLsn,
                        update_body(1, 0, "a", "b"));
    CHECK(u.ok());
    CHECK(wal.flush(u.value()).ok());
    set_text(pool, 1, 0, "b", u.value());
    CHECK_MSG(pool.dirty_count() == 1, "页应已脏");

    raw->fail_sync = true;
    auto fr = pool.flush_dirty(wal);
    CHECK_MSG(!fr.ok(), "sync 失败时 flush_dirty 必须失败");
    CHECK_MSG(pool.dirty_count() == 1, "sync 失败后页必须仍是脏的");
    // 页的初始持久化内容是零页（此前从未刷过），sync 失败时不应变成 "b"
    CHECK_MSG(raw->text(1, 0, 1) != "b",
              "sync 失败时数据不得进入持久化视图");

    // 恢复后重试应成功
    raw->fail_sync = false;
    auto fr2 = pool.flush_dirty(wal);
    CHECK(fr2.ok());
    CHECK_MSG(pool.dirty_count() == 0, "重试成功后页应变干净");
    CHECK_MSG(raw->text(1, 0, 1) == "b", "重试后数据应持久化");
    CHECK_MSG(raw->syncs == 2, "sync 应被调用两次");
}

}  // namespace

int main(int argc, char** argv) {
    const std::string base =
        (argc > 1) ? argv[1] : std::string("redo_data");

    struct Case {
        const char* name;
        void (*fn)(const std::string&);
    };
    const Case cases[] = {
        {"data_record_roundtrip", test_data_record_roundtrip},
        {"compute_redo_start", test_compute_redo_start},
        {"redo_applies_and_is_idempotent", test_redo_applies_and_is_idempotent},
        {"redo_skips_when_page_lsn_ahead", test_redo_skips_when_page_lsn_ahead},
        {"redo_clr_uses_before_image", test_redo_clr_uses_before_image},
        {"undo_restores_before_image", test_undo_restores_before_image},
        {"undo_sets_page_lsn_to_clr", test_undo_sets_page_lsn_to_clr},
        {"undo_resumes_after_clr", test_undo_resumes_after_clr},
        {"full_recovery_with_dpt", test_full_recovery_with_dpt},
        {"redo_workload_exceeds_capacity",
         test_redo_workload_exceeds_capacity},
        {"undo_global_lsn_order", test_undo_global_lsn_order},
        {"undo_rejects_winner_clobber", test_undo_rejects_winner_clobber},
        {"undo_io_coalescing", test_undo_io_coalescing},
        {"redo_rejects_corrupt_body", test_redo_rejects_corrupt_body},
        {"flush_dirty_sync_failure_keeps_dirty",
         test_flush_dirty_sync_failure_keeps_dirty},
    };

    for (const Case& c : cases) {
        const int before = failures;
        std::string dir = base + "/" + c.name;
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        c.fn(dir);
        std::printf("  %-40s %s\n", c.name, failures == before ? "ok" : "FAILED");
        std::fflush(stdout);   // 逐个用例落盘：某个用例挂住时能看出是哪个
    }

    if (failures != 0) {
        std::fprintf(stderr, "REDO TESTS FAILED: %d checks\n", failures);
        return 1;
    }
    std::printf("REDO TESTS OK\n");
    return 0;
}