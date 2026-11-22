// checkpoint_test.cpp —— 检查点与 DPT 落盘测试
//
// 这一组针对的是「跨重启恢复」——此前 DPT 只存在于内存，进程一重启就
// 不知道该从哪里重放，redo/undo 实现只在进程内成立。
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "wal/analysis.h"
#include "wal/buffer_pool.h"
#include "wal/checkpoint.h"
#include "wal/data_record.h"
#include "wal/lock_manager.h"
#include "wal/redo.h"
#include "wal/transaction.h"
#include "wal/wal_io.h"

#include <chrono>
#include <thread>

#include "intentional_leak.h"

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

// 持久化 page store：跨重启测试需要真的读回。
// 直接复用 FilePageStore——页文件格式（槽位 + 尾块 + CRC）只有一份实现，
// 测试里不再维护第二份。
class FileStore : public PageStore {
public:
    // FilePageStore 构造即打开。保留 open() 是为了不改动调用方
    // 「显式 open + 硬断言」的写法；重复打开同一文件会被 DirLock 之外的
    // fd 叠加持有，这里转发给已打开的实现即可。
    explicit FileStore(std::string p) : store_(std::move(p)) {}
    ~FileStore() override = default;
    Status open() { return Status::Ok(); }
    Status read(PageId id, std::vector<std::byte>& out) override {
        return store_.read(id, out);
    }
    Status write(PageId id, const std::vector<std::byte>& data) override {
        return store_.write(id, data);
    }
    Status sync() override { return store_.sync(); }

private:
    FilePageStore store_;
};

// 人为放慢的 PageStore：write 每次 20ms，用来验证「异步检查点不阻塞调用方」
// ——若检查点仍是同步的，6 个脏页就要 120ms 以上。
class SlowStore : public PageStore {
public:
    Status read(PageId id, std::vector<std::byte>& out) override {
        out = std::vector<std::byte>(kPageSize, std::byte{0});
        return Status::Ok();
    }
    Status write(PageId id, const std::vector<std::byte>& data) override {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        pages[id] = data;
        return Status::Ok();
    }
    Status sync() override { return Status::Ok(); }
    std::map<PageId, std::vector<std::byte>> pages;
};

std::string read_page(BufferPool& pool, PageId id, size_t off, size_t n) {
    Result<Page*> p = pool.fetch_page(id);
    CHECK(p.ok());
    if (!p.ok()) return std::string();
    std::string s(reinterpret_cast<const char*>(p.value()->data.data()) + off, n);
    CHECK(pool.unpin_page(id).ok());
    return s;
}

DataChange ch(PageId page, size_t off, const std::string& o,
              const std::string& n) {
    DataChange c;
    c.page_id = page;
    c.offset_in_page = static_cast<uint32_t>(off);
    c.old_value = std::vector<std::byte>(o.size(), std::byte{0});
    c.new_value = std::vector<std::byte>(n.size(), std::byte{0});
    if (!o.empty()) std::memcpy(c.old_value.data(), o.data(), o.size());
    if (!n.empty()) std::memcpy(c.new_value.data(), n.data(), n.size());
    return c;
}

// C1: 检查点编解码往返 + 排序确定性
void test_encode_roundtrip(const std::string& base) {
    CheckpointData d;
    d.begin_lsn = 42;
    for (uint64_t t : {7ull, 3ull, 11ull, 5ull}) {
        TxnState st;
        st.first_lsn = t * 10;
        st.last_lsn = t * 10 + 5;
        st.status = (t == 3) ? TxnStatus::kActive : TxnStatus::kCommitted;
        d.att[t] = st;
    }
    d.dpt[100] = 11;
    d.dpt[7] = 3;
    d.dpt[55] = 900;

    const auto enc = encode_checkpoint(d);
    CHECK(enc.ok());
    const auto dec = decode_checkpoint(enc.value());
    CHECK(dec.ok());
    CHECK(dec.value().begin_lsn == 42);
    CHECK(dec.value().att.size() == 4);
    CHECK(dec.value().dpt.size() == 3);
    CHECK(dec.value().att.at(11).last_lsn == 115);
    CHECK(dec.value().dpt.at(100) == 11);
    CHECK(dec.value().dpt.at(7) == 3);

    // 确定性：同样的状态必须编码成同样的字节（ATT 是 unordered_map，
    // 若不排序，遍历顺序会随插入历史变化）
    const auto enc2 = encode_checkpoint(d);
    CHECK(enc2.ok());
    CHECK_MSG(enc2.value() == enc.value(), "检查点编码必须是确定性的");

    // 构造一个遍历顺序不同的等价对象，编码仍须一致
    CheckpointData d2;
    d2.begin_lsn = 42;
    for (uint64_t t : {5ull, 11ull, 3ull, 7ull}) {
        TxnState st;
        st.first_lsn = t * 10;
        st.last_lsn = t * 10 + 5;
        st.status = (t == 3) ? TxnStatus::kActive : TxnStatus::kCommitted;
        d2.att[t] = st;
    }
    d2.dpt[55] = 900;
    d2.dpt[100] = 11;
    d2.dpt[7] = 3;
    const auto enc3 = encode_checkpoint(d2);
    CHECK(enc3.ok());
    CHECK_MSG(enc3.value() == enc.value(),
              "插入顺序不同也应编码成相同字节（故必须排序）");

    // 损坏输入必须报错
    CHECK(!decode_checkpoint({}).ok());
    CHECK(!decode_checkpoint(std::vector<std::byte>(23, std::byte{0})).ok());
    std::vector<std::byte> bad = enc.value();
    bad[0] = std::byte{0xFF};   // 破坏 magic
    CHECK_MSG(!decode_checkpoint(bad).ok(), "坏 magic 必须报错");
    bad = enc.value();
    bad[4] = std::byte{0x09};   // 破坏 version
    CHECK(!decode_checkpoint(bad).ok());
    bad = enc.value();
    bad.pop_back();             // 截断
    CHECK_MSG(!decode_checkpoint(bad).ok(), "截断的 body 必须报错");
}

// C2: DPT 采集在刷盘前拿到全量页，刷盘后不再重复上报
void test_collect_dpt_before_flush(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_dpt";
    std::error_code ec;
    clean_dir(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto store = std::unique_ptr<FileStore>(new FileStore(wal_dir + "/pages.dat"));
    CHECK(store->open().ok());
    BufferPool pool(std::move(store), BufferPoolOptions{16});

    auto u1 = wal.append(RecordType::UPDATE, 1, kNullLsn,
                         encode_data_change(ch(1, 0, "aaaa", "bbbb")));
    CHECK(u1.ok());
    CHECK(wal.flush(u1.value()).ok());
    CHECK(apply_change(pool, ch(1, 0, "aaaa", "bbbb"), u1.value(), false).ok());

    // 刷盘前：DPT 应含 page 1
    const DirtyPageTable before = collect_dpt(pool);
    CHECK_MSG(before.size() == 1, "刷盘前 DPT 应含 1 个脏页");
    CHECK_MSG(before.at(1) == u1.value(), "DPT 的 recLSN 应等于首次变脏的 LSN");

    // 刷盘后：页已干净，不再需要 redo
    const auto fr = pool.flush_dirty(wal);
    CHECK(fr.ok());
    const DirtyPageTable after = collect_dpt(pool);
    CHECK_MSG(after.empty(), "刷盘后不应再有脏页");

    // 这正是「必须在刷盘前采集」的原因：采集顺序反了就只能拿到空表
}

// C3: 检查点必须先持久化 END 再刷页（write-ahead 规则）
void test_checkpoint_end_durable_before_flush(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_wa";
    std::error_code ec;
    clean_dir(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto store = std::unique_ptr<FileStore>(new FileStore(wal_dir + "/pages.dat"));
    CHECK(store->open().ok());
    BufferPool pool(std::move(store), BufferPoolOptions{16});

    auto u = wal.append(RecordType::UPDATE, 1, kNullLsn,
                        encode_data_change(ch(1, 0, "aaaa", "bbbb")));
    CHECK(u.ok());
    CHECK(wal.flush(u.value()).ok());
    CHECK(apply_change(pool, ch(1, 0, "aaaa", "bbbb"), u.value(), false).ok());

    std::map<uint64_t, TxnState> att;
    const Result<Lsn> ck = create_checkpoint(wal, pool, att);
    CHECK(ck.ok());

    // create_checkpoint 返回时 END 必须已持久化 —— 否则重启后找不到它
    CHECK_MSG(wal.durable_lsn() >= ck.value(),
              "检查点 END 必须已持久化才能返回");
}

// C4: 完整跨重启恢复 —— 已提交保留，未提交回滚
void test_recover_across_restart(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_restart";
    const std::string page_file = wal_dir + "/pages.dat";
    std::error_code ec;
    clean_dir(wal_dir);

    // ---- 第一次运行：事务 1 提交；手工造一个未提交事务（绕过 Transaction，
    // 因为它的析构会 abort，那样测的是正常回滚而非崩溃）
    const auto crash_txn = allocate_txn_id();
    CHECK(crash_txn.ok());
    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto* fs1 = new FileStore(page_file);
        CHECK(fs1->open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(fs1), BufferPoolOptions{16});

        // 已提交：page 1 → GOOD，并刷盘
        auto t1 = allocate_txn_id();
        CHECK(t1.ok());
        {
            Transaction a(wal, pool, t1.value());
            CHECK(a.begin().ok());
            CHECK(a.update(1, 0, "orig", 4, "GOOD").ok());
            CHECK(a.commit().ok());
        }
        CHECK(pool.flush_dirty(wal).ok());

        // 未提交：page 2 → LOST，只 append 不 commit
        auto bg = wal.append(RecordType::BEGIN, crash_txn.value(), kNullLsn, {});
        CHECK(bg.ok());
        const DataChange c2 = ch(2, 0, "orig", "LOST");
        auto up = wal.append(RecordType::UPDATE, crash_txn.value(), bg.value(),
                             encode_data_change(c2));
        CHECK(up.ok());
        CHECK(wal.flush(up.value()).ok());
        CHECK(apply_change(pool, c2, up.value(), false).ok());

        std::map<uint64_t, TxnState> att;
        att[crash_txn.value()].first_lsn = bg.value();
        att[crash_txn.value()].last_lsn = up.value();
        att[crash_txn.value()].status = TxnStatus::kActive;

        const Result<Lsn> ck = create_checkpoint(wal, pool, att);
        CHECK(ck.ok());
        CHECK_MSG(ck.value() != kNullLsn, "应写出一条检查点");
    }

    // ---- 第二次运行：重启，检查点必须带出 ATT 与 DPT
    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto* fs2 = new FileStore(page_file);
        CHECK(fs2->open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(fs2), BufferPoolOptions{16});

        bool has_ckpt = false;
        const Result<CheckpointData> ck =
            find_last_checkpoint(wal, wal.next_lsn(), &has_ckpt);
        CHECK(ck.ok());
        CHECK_MSG(has_ckpt, "应找到检查点");
        CHECK_MSG(ck.value().att.count(crash_txn.value()) == 1,
                  "检查点里应记着未提交事务");
        CHECK_MSG(ck.value().dpt.count(2) == 1,
                  "DPT 应含未落盘就被检查点记录下来的 page 2");
    }
}

// C5: 真崩溃 —— 绕过 Transaction，重启后 recover() 必须撤销未提交改动
void test_true_crash_restart(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_crash";
    const std::string page_file = wal_dir + "/pages.dat";
    std::error_code ec;
    clean_dir(wal_dir);

    uint64_t crash_txn = 0;

    // ---- 第一次运行
    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto* fs1 = new FileStore(page_file);
        CHECK(fs1->open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(fs1), BufferPoolOptions{16});

        // 已提交：page 1 → GOOD
        auto t1 = allocate_txn_id();
        {
            Transaction a(wal, pool, t1.value());
            CHECK(a.begin().ok());
            CHECK(a.update(1, 0, "orig", 4, "GOOD").ok());
            CHECK(a.commit().ok());
        }
        CHECK(pool.flush_dirty(wal).ok());   // page 1 已落盘

        // 未提交：page 2 → LOST，手工 append 以绕过 Transaction 的析构回滚
        crash_txn = 9001;
        auto bg = wal.append(RecordType::BEGIN, crash_txn, kNullLsn, {});
        CHECK(bg.ok());
        const DataChange c2 = ch(2, 0, "orig", "LOST");
        auto up = wal.append(RecordType::UPDATE, crash_txn, bg.value(),
                             encode_data_change(c2));
        CHECK(up.ok());
        CHECK(wal.flush(up.value()).ok());
        // 只改内存页，**不** flush_dirty —— 页未落盘
        CHECK(apply_change(pool, c2, up.value(), false).ok());

        // 写检查点，DPT 应含 page 2（它在内存里是脏的）
        std::map<uint64_t, TxnState> att;
        att[crash_txn].first_lsn = bg.value();
        att[crash_txn].last_lsn = up.value();
        att[crash_txn].status = TxnStatus::kActive;

        const Result<Lsn> ck = create_checkpoint(wal, pool, att);
        CHECK_MSG(ck.ok(), "检查点应成功");

        // 重读刚写的检查点，验证它确实记下了 page 2
        bool rb_found = false;
        const Result<CheckpointData> read_back =
            find_last_checkpoint(wal, wal.next_lsn(), &rb_found);
        CHECK(read_back.ok());
        if (read_back.ok()) {
            CHECK_MSG(read_back.value().dpt.count(2) == 1,
                      "检查点的 DPT 应含未落盘的 page 2");
        }
        // 注意：create_checkpoint 内部会 flush_dirty，所以此时 page 2 已落盘
        // 为 LOST —— 这正是需要 Undo 的原因。
    }

    // ---- 第二次运行：重启
    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto* fs2 = new FileStore(page_file);
        CHECK(fs2->open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(fs2), BufferPoolOptions{16});

        // 重启后先看页的实际内容：page 2 落盘为 LOST（未回滚）
        Result<Page*> probe = pool.fetch_page(2);
        CHECK(probe.ok());
        if (probe.ok()) {
            const std::string s(
                reinterpret_cast<const char*>(probe.value()->data.data()), 4);
            CHECK_MSG(s == "LOST", "重启后 page 2 应是未回滚的值 LOST");
            CHECK(pool.unpin_page(2).ok());
        }

        const Result<RecoveryReport> rep = recover(wal, pool);
        CHECK_MSG(rep.ok(), "recover 应成功");
        if (rep.ok()) {
            CHECK_MSG(rep.value().used_checkpoint, "应使用检查点");
            CHECK_MSG(rep.value().dpt_pages_at_start >= 1,
                      "检查点应带来非空 DPT");
            CHECK_MSG(rep.value().undo.txns_aborted == 1,
                      "应回滚恰好 1 个未提交事务");
            CHECK_MSG(rep.value().undo.records_undone == 1,
                      "应回滚 1 条记录");
        }

        CHECK_MSG(read_page(pool, 2, 0, 4) == "orig",
                  "崩溃恢复必须把未提交的改动撤销为原值");
        CHECK_MSG(read_page(pool, 1, 0, 4) == "GOOD", "已提交数据必须保留");

        const Result<FlushResult> fr = pool.flush_dirty(wal);
        CHECK(fr.ok());
    }
}

// C6: 没有检查点时 find_last_checkpoint 返回「空错误」而非报错
void test_no_checkpoint(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_none";
    std::error_code ec;
    clean_dir(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto u = wal.append(RecordType::UPDATE, 1, kNullLsn,
                        encode_data_change(ch(1, 0, "aaaa", "bbbb")));
    CHECK(u.ok());
    CHECK(wal.flush(u.value()).ok());

    bool has_ckpt = true;   // 预置为真，验证函数会把它清成 false
    const Result<CheckpointData> ck =
        find_last_checkpoint(wal, wal.next_lsn(), &has_ckpt);
    CHECK_MSG(ck.ok(), "无检查点时不应报错");
    CHECK_MSG(!has_ckpt, "无检查点时 found 必须为 false");
}

// C7: 损坏的检查点必须报错，不能静默退回从头扫
void test_corrupt_checkpoint_reports_error(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_corrupt";
    std::error_code ec;
    clean_dir(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    // 手工写一条 body 损坏的 CHECKPOINT_END
    std::vector<std::byte> junk(30, std::byte{0xAB});
    auto e = wal.append(RecordType::CHECKPOINT_END, 0, kNullLsn, junk);
    CHECK(e.ok());
    CHECK(wal.flush(e.value()).ok());

    bool has_ckpt = false;
    const Result<CheckpointData> ck =
        find_last_checkpoint(wal, wal.next_lsn(), &has_ckpt);
    CHECK_MSG(!ck.ok(), "损坏的检查点必须报错");
    CHECK_MSG(!ck.error().empty(), "损坏必须带错误信息，不能是「从未有过」");
    CHECK_MSG(!has_ckpt, "损坏的检查点不得被标记为可用");

    // recover 也不能把它当「无检查点」处理
    auto store = std::unique_ptr<FileStore>(new FileStore(wal_dir + "/p.dat"));
    CHECK(store->open().ok());
    BufferPool pool(std::move(store), BufferPoolOptions{8});
    const Result<RecoveryReport> rep = recover(wal, pool);
    CHECK_MSG(!rep.ok(), "recover 必须因损坏的检查点而失败");
}

// C8: 截断水位 —— 取检查点 redo 起点与活跃事务 first_lsn 的最小值

// C12: 清库防线——kNullLsn/0 的截断必须在每一层被拒绝（S5 回归）
//
// compute_truncate_lsn 曾经在空 DPT 时返回 0，truncate(0) 会把整份 WAL
// （含唯一可用的检查点）删光。这是已运行证实的清库路径，现在由
// WalEngine::truncate 与 SegmentManager::truncate 双层拒绝。
void test_truncate_rejects_null_lsn(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_trunc_null";
    std::error_code ec;
    clean_dir(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    // 先放几条记录进去，确保「拒绝」不是因为目录本来就空
    auto u = wal.append(RecordType::UPDATE, 1, kNullLsn,
                        encode_data_change(ch(1, 0, "aaaa", "bbbb")));
    CHECK(u.ok());
    CHECK(wal.flush(u.value()).ok());

    const Status st = wal.truncate(kNullLsn);
    CHECK_MSG(!st.ok(), "WalEngine::truncate 必须拒绝 kNullLsn");
    CHECK_MSG(wal.next_lsn() > 1, "被拒绝的截断不得删任何记录");

    // 最低层同样拒绝：绕过门面直接使用 SegmentManager 的调用方
    // （retention / shipper / 管理工具）也受保护——checkpoint.cpp 里
    // 「SegmentManager::truncate 会显式拒绝 kNullLsn」的注释指的就是这道
    // 防线。用独立目录避免与上面已打开引擎的目录锁冲突。
    const std::string seg_dir = base + "/ckpt_trunc_null_seg";
    clean_dir(seg_dir);
    SegmentManager sm(seg_dir, 0);
    CHECK(sm.open().ok());
    WalRecord rec = WalRecord::Make(RecordType::UPDATE, 1, 1, kNullLsn, {});
    CHECK(sm.append(rec).ok());
    CHECK(sm.sync().ok());
    const Status low = sm.truncate(kNullLsn);
    CHECK_MSG(!low.ok(), "SegmentManager::truncate 必须拒绝 kNullLsn");
}

// C13: find_last_checkpoint 必须跳过损坏的检查点，保留更早的完整检查点
//（M3 回归：旧实现遇到第一条损坏的 CHECKPOINT_END 就整体失败）
void test_find_last_checkpoint_skips_corrupt(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_skip_corrupt";
    std::error_code ec;
    clean_dir(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    // 一个完整检查点（begin_lsn=1 占位语义即可）
    CheckpointData good;
    good.begin_lsn = 1;
    good.dpt[3] = 2;
    std::vector<std::byte> body1;
    {
        const auto b = encode_checkpoint(good);
        CHECK(b.ok());
        body1 = b.value();
    }
    auto e1 = wal.append(RecordType::CHECKPOINT_END, 0, kNullLsn, body1);
    CHECK(e1.ok());
    CHECK(wal.flush(e1.value()).ok());

    // 一条**记录 CRC 合法但 body 解不开**的检查点（绕过读路径 CRC，
    // 直接命中 decode 失败分支）
    std::vector<std::byte> junk(30, std::byte{0xAB});
    auto e2 = wal.append(RecordType::CHECKPOINT_END, 0, kNullLsn, junk);
    CHECK(e2.ok());
    CHECK(wal.flush(e2.value()).ok());

    bool has_ckpt = false;
    const Result<CheckpointData> ck =
        find_last_checkpoint(wal, wal.next_lsn(), &has_ckpt);
    CHECK_MSG(ck.ok(), "更早的完整检查点仍是合法候选，不得整体失败");
    CHECK_MSG(has_ckpt, "应找到检查点");
    CHECK_MSG(ck.ok() && ck.value().begin_lsn == 1,
              "应返回最早那条完整检查点，而不是被损坏条目顶掉");
}


// C14: LSN 空间回绕后页缓存元数据必须同步清理（truncate_wal 回归）
//
// 截断把分配器重置到 file_end+1，页缓存里遗留的 page_lsn 属于旧纪元。
// 不清理的话：下一次 flush_dirty 会去等「durable >= 旧 page_lsn」——
// 新纪元要写很多条记录才够得到，单条更新的测试会直接挂死。
void test_truncate_wal_rewinds_page_meta(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_trunc_rewind";
    std::error_code ec;
    clean_dir(wal_dir);
    Lsn stale_lsn = kNullLsn;
    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto store =
            std::unique_ptr<FileStore>(new FileStore(wal_dir + "/p.dat"));
        CHECK(store->open().ok());
        BufferPool pool(std::move(store), BufferPoolOptions{16});

        // 检查点先行：尾部截断必须保留它，重开恢复才有起点
        const auto ck = create_checkpoint(wal, pool);
        CHECK(ck.ok());
        const Lsn ck_end = ck.value();

        // 检查点之后提交多个事务，把页的 page_lsn 推到高位（旧纪元）
        for (int i = 0; i < 50; ++i) {
            Transaction txn(wal, pool, 900 + static_cast<uint64_t>(i));
            CHECK(txn.begin().ok());
            CHECK(txn.update(static_cast<PageId>(1 + i), 0, "aaaa", 4,
                             "bbbb").ok());
            CHECK(txn.commit().ok());
        }
        CHECK(pool.flush_dirty(wal).ok());
        {
            const Result<Page*> p = pool.fetch_page(50);
            CHECK(p.ok());
            CHECK_MSG(p.value()->page_lsn != kNullLsn,
                      "page_lsn 应已带上旧纪元的高位值");
            stale_lsn = p.value()->page_lsn;
            CHECK(pool.unpin_page(50).ok());
        }
        CHECK_MSG(stale_lsn > ck_end, "测试前提：page_lsn 高于检查点");

        // 尾部截断：砍掉检查点之后的**大部分**记录（保留检查点自身与
        // 第一条提交，让恢复仍有确定内容）。截断后分配器回绕，
        // next_lsn 远低于旧纪元的 page_lsn——过度等待的根源。
        const Lsn trunc_at = ck_end + 2;
        const Status st = truncate_wal(wal, pool, trunc_at);
        CHECK_MSG(st.ok(), ("truncate_wal 应成功: " +
                            (st.ok() ? std::string() : st.error())).c_str());
        CHECK_MSG(wal.next_lsn() < stale_lsn,
                  "LSN 空间应已回绕到旧纪元 page_lsn 之下");

        // 回绕后的页更新 + flush_dirty 必须立即完成，不得去等旧纪元水位
        {
            Transaction txn(wal, pool, 901);
            CHECK(txn.begin().ok());
            CHECK(txn.update(1, 0, "bbbb", 4, "cccc").ok());
            CHECK(txn.commit().ok());
            const auto fr = pool.flush_dirty(wal);
            CHECK_MSG(fr.ok(), ("回绕后的 flush_dirty 应成功: " +
                                (fr.ok() ? std::string() : fr.error())).c_str());
        }

        // 脏页存在时 handle_lsn_rewind 必须拒绝（WAL-before-page 依据不可清）
        {
            Transaction txn(wal, pool, 902);
            CHECK(txn.begin().ok());
            CHECK(txn.update(2, 0, "dddd", 4, "eeee").ok());
            const Status rw = pool.handle_lsn_rewind();
            CHECK_MSG(!rw.ok(), "有脏页时 handle_lsn_rewind 必须报错");
            CHECK(txn.abort().ok());
        }

        CHECK(pool.flush_dirty(wal).ok());
    }

    // 重开恢复：检查点已保留，日志链完整，最后一次提交的值在页上
    {
        WalEngine wal2({wal_dir});
        CHECK(wal2.open().ok());
        auto store2 =
            std::unique_ptr<FileStore>(new FileStore(wal_dir + "/p.dat"));
        CHECK(store2->open().ok());
        BufferPool pool2(std::move(store2), BufferPoolOptions{16});
        const auto rep = recover(wal2, pool2);
        CHECK_MSG(rep.ok(), ("回绕后恢复应成功: " +
                             (rep.ok() ? std::string() : rep.error())).c_str());
        const Result<Page*> p = pool2.fetch_page(1);
        CHECK(p.ok());
        CHECK_MSG(std::string(
                      reinterpret_cast<const char*>(p.value()->data.data()),
                      4) == "cccc",
                  "最后一次提交的值应保留");
        CHECK(pool2.unpin_page(1).ok());
    }
}

void test_truncate_lsn(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_trunc";
    std::error_code ec;
    clean_dir(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto store = std::unique_ptr<FileStore>(new FileStore(wal_dir + "/p.dat"));
    CHECK(store->open().ok());
    BufferPool pool(std::move(store), BufferPoolOptions{16});

    CheckpointData d;
    d.begin_lsn = 5;
    d.dpt[1] = 100;
    d.dpt[2] = 50;          // 更小的 redo 起点
    d.att[7].first_lsn = 20;  // 活跃事务更早
    d.att[7].last_lsn = 25;
    d.att[7].status = TxnStatus::kActive;
    d.att[9].first_lsn = 30;
    d.att[9].status = TxnStatus::kCommitted;   // 已结束，不约束截断

    const Result<Lsn> t = compute_truncate_lsn(wal, &d);
    CHECK(t.ok());
    CHECK_MSG(t.value() == 20,
              "截断水位应是 min(redo 起点 50, 活跃事务 first_lsn 20) = 20");

    // 没有检查点、没有活跃事务 → 无水位（不截断任何东西）
    const Result<Lsn> t2 = compute_truncate_lsn(wal, nullptr);
    CHECK(t2.ok());
    CHECK_MSG(t2.value() == kNullLsn, "无检查点时不应给出截断水位");
}

// C11: 检查点 DPT 为空时，redo 起点必须回退到检查点本身
//
// 这是一个真实的数据丢失路径。ARIES 的规定是：
//     redo 起点 = DPT 中最小的 recLSN；**DPT 为空时从 begin_checkpoint 起**
//
// 若实现只写 `redo_start = min(DPT)`，DPT 为空就得到 kNullLsn，redo 直接
// 什么都不做——于是「检查点之后提交、且页未刷盘」的事务被静默丢弃。
void test_empty_dpt_redo_starts_at_checkpoint(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_empty_dpt";
    const std::string page_file = wal_dir + "/pages.dat";
    std::error_code ec;
    clean_dir(wal_dir);

    const auto good = allocate_txn_id();
    CHECK(good.ok());

    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto* fs = new FileStore(page_file);
        CHECK(fs->open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(fs), BufferPoolOptions{16});

        // 检查点时**没有任何脏页** → DPT 为空
        // 先把页写成 "orig"，使后续断言有意义
        {
            const auto seed = allocate_txn_id();
            CHECK(seed.ok());
            Transaction t(wal, pool, seed.value());
            CHECK(t.begin().ok());
            CHECK(t.update(1, 0, "zzzz", 4, "orig").ok());
            CHECK(t.commit().ok());
            CHECK(pool.flush_dirty(wal).ok());   // 落盘后 DPT 又空了
        }
        std::map<uint64_t, TxnState> empty;
        const Result<Lsn> ck = create_checkpoint(wal, pool, empty);
        CHECK(ck.ok());

        bool found = false;
        const Result<CheckpointData> back =
            find_last_checkpoint(wal, wal.next_lsn(), &found);
        CHECK(found);
        CHECK(back.ok());
        CHECK_MSG(back.value().dpt.empty(),
                  "本用例要求检查点 DPT 为空（否则测不到空 DPT 分支）");

        // 检查点**之后**提交一个事务，但页不刷盘（模拟崩溃）
        {
            Transaction t(wal, pool, good.value());
            CHECK(t.begin().ok());
            CHECK(t.update(1, 0, "orig", 4, "GOOD").ok());
            CHECK(t.commit().ok());   // 已提交且已 fsync
        }
        // 故意不 flush_dirty
    }

    // 重启恢复：已提交的数据必须在页上
    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto* fs = new FileStore(page_file);
        CHECK(fs->open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(fs), BufferPoolOptions{16});

        // 重启后页上还是原值（未刷盘）
        Result<Page*> probe = pool.fetch_page(1);
        CHECK(probe.ok());
        if (probe.ok()) {
            const std::string s(
                reinterpret_cast<const char*>(probe.value()->data.data()), 4);
            CHECK_MSG(s == "orig", "重启后页应仍是未刷盘的原值");
            CHECK(pool.unpin_page(1).ok());
        }

        const Result<RecoveryReport> rep = recover(wal, pool);
        CHECK_MSG(rep.ok(), "recover 应成功");
        if (rep.ok()) {
            CHECK_MSG(rep.value().redo.applied >= 1,
                      "空 DPT 时 redo 必须从检查点起重放（applied=" +
                          std::to_string(rep.value().redo.applied) + "）");
        }
        CHECK_MSG(read_page(pool, 1, 0, 4) == "GOOD",
                  "已提交数据绝不能丢失：空 DPT 时 redo 起点须回退到检查点");
    }
}

// C12: 异步检查点 —— 后台执行，不阻塞调用方
//
// 用慢速 PageStore（write 每次 20ms）放大效果：6 个脏页同步刷要 120ms 以上。
// 若 create_checkpoint 是同步的，request_checkpoint 返回前就已经刷完了。
void test_async_checkpoint_non_blocking(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_async";
    std::error_code ec;
    clean_dir(wal_dir);

    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());
    auto* store = new SlowStore();
    BufferPool pool(std::unique_ptr<PageStore>(store), BufferPoolOptions{16});
    LockManager lm;

    for (PageId p = 1; p <= 6; ++p) {
        auto tid = allocate_txn_id();
        CHECK(tid.ok());
        Transaction t(wal, pool, tid.value(), lm);
        CHECK(t.begin().ok());
        const std::string nv = "P" + std::to_string(p) + "00";
        CHECK(t.update(p, 0, "aaaa", 4, nv.c_str()).ok());
        CHECK(t.commit().ok());
    }

    {
        CheckpointManager mgr(wal, pool);
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(mgr.request_checkpoint().ok());
        const auto t1 = std::chrono::steady_clock::now();
        // 请求本身只应做「置位 + 起线程」，不该包含刷页
        const auto req_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
        CHECK_MSG(req_ms < 50,
                  "request_checkpoint 不应同步刷页，实际耗时 " +
                      std::to_string(req_ms) + "ms");

        const Status done = mgr.wait_for_idle(20000);
        CHECK_MSG(done.ok(), done.ok() ? "" : ("异步检查点超时: " + done.error()).c_str());
        CHECK_MSG(mgr.checkpoints_completed() >= 1, "应至少完成一次检查点");
        CHECK_MSG(mgr.checkpoints_failed() == 0,
                  "检查点不应失败: " + mgr.last_error());
        CHECK_MSG(wal.durable_lsn() > 0, "检查点应已把 WAL 刷到位");
    }

    // 周期模式：起 → 自动跑几次 → 停
    {
        CheckpointManager mgr(wal, pool);
        CHECK(mgr.start_periodic(50).ok());
        CHECK_MSG(!mgr.start_periodic(50).ok(), "重复启动应被拒绝");
        CHECK(mgr.wait_for_idle(20000).ok() ||
              mgr.checkpoints_completed() > 0);
        // 等它自己跑几轮
        for (int i = 0; i < 200 && mgr.checkpoints_completed() < 2; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK_MSG(mgr.checkpoints_completed() >= 2,
                  "周期检查点应自动执行多次，实际 " +
                      std::to_string(mgr.checkpoints_completed()));
        CHECK(mgr.stop().ok());
        const size_t after_stop = mgr.checkpoints_completed();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        CHECK_MSG(mgr.checkpoints_completed() == after_stop,
                  "stop() 之后不应再执行检查点");
    }
}

// C13: 检查点必须记录「正在运行的事务」—— 否则恢复无法撤销它
//
// 这不是优化问题，而是正确性问题：
//   事务 T 的 BEGIN 早于检查点 → 检查点之后的增量扫描看不到 T
//   若检查点的 ATT 里也没有 T → 恢复认为没有活跃事务
//   → Redo 之后不 Undo → **T 的未提交改动留在页上，变成可见数据**
//
// 修复方式：进程内事务表（txn_registry.h），Transaction 在 begin 时登记、
// 每次 append 后更新 last_lsn、commit/abort 时注销；CheckpointManager
// 从它取真实 ATT。
void test_checkpoint_records_running_txn(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_running";
    const std::string page_file = wal_dir + "/pages.dat";
    std::error_code ec;
    clean_dir(wal_dir);

    const auto t1 = allocate_txn_id();
    CHECK(t1.ok());

    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto* fs = new FileStore(page_file);
        CHECK(fs->open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(fs), BufferPoolOptions{16});
        LockManager lm;

        // 事务 1：提交并刷盘（干净基线）
        {
            Transaction a(wal, pool, t1.value(), lm);
            CHECK(a.begin().ok());
            CHECK(a.update(1, 0, "zzzz", 4, "GOOD").ok());
            CHECK(a.commit().ok());
        }
        CHECK(pool.flush_dirty(wal).ok());

        // 事务 2：begin 后跨过检查点，仍在运行
        const auto t2 = allocate_txn_id();
        CHECK(t2.ok());
        //
        // **故意 new 之后不 delete** —— 这就是「崩溃」。
        //
        // 栈上 Transaction 离开作用域时析构会 abort：回滚全部改动、写 CLR、
        // 写 ABORT。那样测到的是「运行时正常回滚」，而不是崩溃恢复，
        // 而且日志里已经出现 ABORT，恢复时本就无事可做 —— 断言会假通过。
        // 只有让对象连同其锁一起随进程一起消失，才是真正的崩溃现场。
        auto* b = new Transaction(wal, pool, t2.value(), lm);
        WAL_TEST_ALLOW_LEAK(b);
        CHECK(b->begin().ok());
        CHECK(b->update(2, 0, "orig", 4, "LOST").ok());

        // 检查点走真实路径：CheckpointManager 从进程内事务表取 ATT。
        // 若 ATT 是空的，恢复就会漏掉事务 2。
        {
            CheckpointManager mgr(wal, pool);
            CHECK(mgr.request_checkpoint().ok());
            CHECK(mgr.wait_for_idle(20000).ok());
            CHECK_MSG(mgr.checkpoints_completed() >= 1, "检查点应完成一次");
            CHECK_MSG(mgr.checkpoints_failed() == 0,
                      "检查点不应失败: " + mgr.last_error());
        }

        bool found = false;
        const Result<CheckpointData> back =
            find_last_checkpoint(wal, wal.next_lsn(), &found);
        CHECK(found);
        CHECK(back.ok());
        CHECK_MSG(back.ok() && back.value().att.count(t2.value()) == 1,
                  "检查点的 ATT 必须记着仍在运行的事务 2");

        // 事务 2 再写一条（检查点之后），然后「崩溃」
        CHECK(b->update(2, 4, "more", 4, "MORE").ok());
        // 页已落盘但事务未提交 —— 最危险的状态
        CHECK(pool.flush_dirty(wal).ok());
        (void)b;   // 故意泄漏，见上
    }
    // 作用域结束：WalEngine 与 BufferPool 一起销毁。磁盘上留下的是
    // 「未提交的改动已经刷进页文件、事务 2 的日志停在 UPDATE、
    // 没有 COMMIT 也没有 ABORT」—— 正是需要 Undo 的崩溃现场。

    // 重启恢复：事务 2 的两处改动都必须被撤销
    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto* fs = new FileStore(page_file);
        CHECK(fs->open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(fs), BufferPoolOptions{16});

        const Result<RecoveryReport> rep = recover(wal, pool);
        CHECK_MSG(rep.ok(), rep.ok() ? "" : ("recover 失败: " + rep.error()).c_str());
        if (rep.ok()) {
            CHECK_MSG(rep.value().undo.txns_aborted == 1,
                      "恢复必须回滚恰好 1 个未提交事务，实际 " +
                          std::to_string(rep.value().undo.txns_aborted));
        }
        CHECK_MSG(read_page(pool, 1, 0, 4) == "GOOD", "已提交数据必须保留");
        CHECK_MSG(read_page(pool, 2, 0, 8) == "origmore",
                  "未提交事务的全部改动都必须被撤销回原值");
    }
}

// C10: 崩溃发生在「BEGIN 之前」—— 那时什么都没有，不该凭空造出事务
//
// 上一条检查点快照的 ATT 里没有该事务，且崩溃前的记录里也没有它的 BEGIN。
// 若恢复时凭「页是脏的」就造出一个事务，Undo 会从错误的 first_lsn 起步。
void test_crash_before_begin(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_nobegin";
    std::error_code ec;
    clean_dir(wal_dir);

    const uint64_t phantom = 7777;
    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto* fs = new FileStore(wal_dir + "/p.dat");
        CHECK(fs->open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(fs), BufferPoolOptions{16});

        // 检查点：ATT 为空
        std::map<uint64_t, TxnState> empty;
        const Result<Lsn> ck = create_checkpoint(wal, pool, empty);
        CHECK(ck.ok());

        // 事务 7777 只有 UPDATE 没有 BEGIN —— 日志不完整
        const DataChange c = ch(9, 0, "orig", "GHOST");
        auto up = wal.append(RecordType::UPDATE, phantom, kNullLsn,
                             encode_data_change(c));
        CHECK(up.ok());
        CHECK(wal.flush(up.value()).ok());
        CHECK(apply_change(pool, c, up.value(), false).ok());

        const AnalysisResult an = analyze(wal, 1, wal.next_lsn());
        CHECK_MSG(an.broken_chains >= 1,
                  "缺少 BEGIN 的事务必须被记为链断裂");
        CHECK_MSG(an.active_txns.count(phantom) == 0,
                  "绝不能凭 UPDATE 凭空造出事务条目");
    }

    // recover 必须因日志不完整而拒绝，而不是「猜一个状态恢复」
    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto* fs = new FileStore(wal_dir + "/p.dat");
        CHECK(fs->open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(fs), BufferPoolOptions{16});

        const Result<RecoveryReport> rep = recover(wal, pool);
        CHECK_MSG(!rep.ok(), "日志不完整时 recover 必须拒绝");
    }
}

// C9: 检查点后新增的事务与新脏页能被增量 Analysis 接上
void test_checkpoint_then_more_work(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_incr";
    std::error_code ec;
    clean_dir(wal_dir);

    uint64_t late_txn = 0;
    Lsn ckpt_lsn = 0;

    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto* fs = new FileStore(wal_dir + "/p.dat");
        CHECK(fs->open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(fs), BufferPoolOptions{16});

        // 检查点时没有活跃事务
        std::map<uint64_t, TxnState> empty;
        const Result<Lsn> ck = create_checkpoint(wal, pool, empty);
        CHECK(ck.ok());
        // create_checkpoint 返回的是 **CHECKPOINT_END** 的 LSN；
        // Analysis 起点是 **CHECKPOINT_BEGIN + 1**，两者相差 1（BEGIN 在前）。
        // 所以断言不能拿 END 的 LSN 推算——必须用检查点里记录的 begin_lsn。
        bool f1 = false;
        const Result<CheckpointData> back =
            find_last_checkpoint(wal, wal.next_lsn(), &f1);
        CHECK(f1);
        CHECK(back.ok());
        ckpt_lsn = back.value().begin_lsn;
        CHECK(ckpt_lsn != kNullLsn);

        // 检查点之后才有事务 —— 增量 Analysis 必须发现它
        late_txn = 9002;
        auto bg = wal.append(RecordType::BEGIN, late_txn, kNullLsn, {});
        CHECK(bg.ok());
        const DataChange c = ch(3, 0, "orig", "LATE");
        auto up = wal.append(RecordType::UPDATE, late_txn, bg.value(),
                             encode_data_change(c));
        CHECK(up.ok());
        CHECK(wal.flush(up.value()).ok());
        CHECK(apply_change(pool, c, up.value(), false).ok());

        // Analysis 从检查点之后开始，必须能看到 late_txn
        const AnalysisResult an = analyze(wal, ckpt_lsn + 1, wal.next_lsn());
        CHECK_MSG(an.active_txns.count(late_txn) == 1,
                  "检查点之后的事务必须被增量 Analysis 发现");
    }

    // 重启：recover 应回滚它
    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto* fs = new FileStore(wal_dir + "/p.dat");
        CHECK(fs->open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(fs), BufferPoolOptions{16});

        const Result<RecoveryReport> rep = recover(wal, pool);
        CHECK(rep.ok());
        if (rep.ok()) {
            CHECK_MSG(rep.value().analysis_start == ckpt_lsn + 1,
                      "Analysis 应从检查点之后开始");
            CHECK_MSG(rep.value().undo.txns_aborted == 1,
                      "检查点之后新增的事务也必须被回滚");
        }
        CHECK_MSG(read_page(pool, 3, 0, 4) == "orig",
                  "检查点之后的未提交改动也必须撤销");
    }
}

// C14: 检查点恰好落在 commit() 的两步之间
//
// commit() 先 append COMMIT，再把事务从注册表摘除。检查点若正好插在两步
// 之间，ATT 快照里就是一个「已提交但仍在表里」的事务。若 Analysis 不把
// 它剔除出 ATT，恢复就会去 Undo 一个已提交事务 —— 把已提交数据改回去，
// 而这次回滚没有人会再撤销：数据静默丢失，而且报告里看不出异常。
void test_checkpoint_with_committed_txn_not_undone(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_committing";
    const std::string page_file = wal_dir + "/pages.dat";
    std::error_code ec;
    clean_dir(wal_dir);

    const auto committed = allocate_txn_id();
    const auto crash_txn = allocate_txn_id();
    CHECK(committed.ok());
    CHECK(crash_txn.ok());

    Lsn crash_begin = kNullLsn;
    Lsn crash_update = kNullLsn;

    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto* fs = new FileStore(page_file);
        CHECK(fs->open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(fs), BufferPoolOptions{16});

        // ---- 事务 1 正常提交：page 1 → GOOD
        {
            Transaction a(wal, pool, committed.value());
            CHECK(a.begin().ok());
            CHECK(a.update(1, 0, "orig", 4, "GOOD").ok());
            CHECK(a.commit().ok());
        }
        CHECK(pool.flush_dirty(wal).ok());

        // ---- 事务 2 未提交：page 2 → LOST，刷盘后崩溃
        const auto bg = wal.append(RecordType::BEGIN, crash_txn.value(),
                                   kNullLsn, {});
        CHECK(bg.ok());
        crash_begin = bg.value();
        const DataChange c2 = ch(2, 0, "orig", "LOST");
        const auto up = wal.append(RecordType::UPDATE, crash_txn.value(),
                                   crash_begin, encode_data_change(c2));
        CHECK(up.ok());
        crash_update = up.value();
        CHECK(wal.flush(crash_update).ok());
        CHECK(apply_change(pool, c2, crash_update, false).ok());
        CHECK(pool.flush_dirty(wal).ok());

        // ---- 手工构造「commit 的两步之间」的快照：
        // 事务 1 的 COMMIT 已经持久化，但它仍在注册表里；事务 2 正常活跃。
        const AnalysisResult done = analyze(wal, 1, wal.next_lsn());
        Lsn commit_lsn = kNullLsn;
        for (const Lsn l : done.commit_lsns) commit_lsn = l;
        CHECK_MSG(commit_lsn != kNullLsn, "事务 1 的 COMMIT 必须已持久化");

        std::map<uint64_t, TxnState> att;
        TxnState done_st;
        done_st.first_lsn = 1;   // 事务 1 的 BEGIN
        done_st.last_lsn = commit_lsn;
        done_st.commit_lsn = commit_lsn;
        done_st.status = TxnStatus::kCommitted;
        att[committed.value()] = done_st;
        att[crash_txn.value()].first_lsn = crash_begin;
        att[crash_txn.value()].last_lsn = crash_update;
        att[crash_txn.value()].status = TxnStatus::kActive;

        const Result<Lsn> ck = create_checkpoint(wal, pool, att);
        CHECK(ck.ok());
    }

    // 崩溃 → 恢复：只回滚事务 2；事务 1 的已提交数据必须原样保留
    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto* fs = new FileStore(page_file);
        CHECK(fs->open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(fs), BufferPoolOptions{16});

        const Result<RecoveryReport> rep = recover(wal, pool);
        CHECK_MSG(rep.ok(), rep.ok() ? "" : ("recover 失败: " + rep.error()).c_str());
        if (rep.ok()) {
            CHECK_MSG(rep.value().undo.txns_aborted == 1,
                      "只能回滚未提交的事务 2，实际回滚 " +
                          std::to_string(rep.value().undo.txns_aborted) +
                          " 个（回滚已提交事务 = 已提交数据被改回去）");
        }
        CHECK_MSG(read_page(pool, 1, 0, 4) == "GOOD",
                  "快照里已提交的事务绝不能被 Undo —— 已提交数据必须保留");
        CHECK_MSG(read_page(pool, 2, 0, 4) == "orig",
                  "未提交事务的改动必须被撤销回原值");
    }
}

// C15: ATT 的采集点必须晚于 CHECKPOINT_BEGIN 的 LSN
//
// 这是静默数据泄漏的时序前提。若在 append CHECKPOINT_BEGIN **之前**采集：
//
//     t0  采集 ATT —— 事务 T 还不在表里
//     t1  T 的 BEGIN 落日志，LSN = L < K
//     t2  append CHECKPOINT_BEGIN，LSN = K
//
// 恢复的 Analysis 从 K+1 起扫，扫不到 L；ATT 里也没有 T → 恢复漏掉 T，
// 它的未提交改动就留在页上变成可见数据。
//
// 本用例用 AttProvider 回调精确观测采集时刻：provider 被调用的那一刻追加一条
// 标记记录。标记的 LSN 必须大于检查点的 begin_lsn —— 这直接证明采集发生在
// CHECKPOINT_BEGIN 落盘**之后**。若有人把采集挪回之前，这里立刻失败。
void test_att_captured_after_checkpoint_begin(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_att_order";
    const std::string page_file = wal_dir + "/pages.dat";
    std::error_code ec;
    clean_dir(wal_dir);

    const auto t1 = allocate_txn_id();
    CHECK(t1.ok());

    Lsn provider_marker = kNullLsn;
    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto* fs = new FileStore(page_file);
        CHECK(fs->open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(fs), BufferPoolOptions{16});

        // 事务 1：只 begin，不提交 —— 检查点时它必须出现在 ATT 里
        auto* a = new Transaction(wal, pool, t1.value());
        WAL_TEST_ALLOW_LEAK(a);
        CHECK(a->begin().ok());
        CHECK(a->update(1, 0, "orig", 4, "LIVE").ok());

        const Result<Lsn> ck = create_checkpoint(
            wal, pool, [&](WalEngine& w) -> std::map<uint64_t, TxnState> {
                // provider 被调用的确切时刻：追加一条标记记录。
                // 注意用的是 txn_id = 0（非事务记录），不污染 ATT。
                const auto m = w.append(RecordType::NOP, 0, kNullLsn, {});
                CHECK(m.ok());
                provider_marker = m.ok() ? m.value() : kNullLsn;
                // create_checkpoint 现在在 append_gate 的**独占区**内调用
                // provider（ATT 与 DPT 必须来自同一时间点）。此时再调
                // snapshot() 会对同一把 shared_mutex 重复加锁而死锁；
                // 改用 snapshot_locked()——语义相同，只是由调用方持闸门。
                return w.txn_registry().snapshot_locked();
            });
        CHECK(ck.ok());

        bool found = false;
        const Result<CheckpointData> back =
            find_last_checkpoint(wal, wal.next_lsn(), &found);
        CHECK(found);
        CHECK(back.ok());
        if (back.ok()) {
            CHECK_MSG(provider_marker > back.value().begin_lsn,
                      "ATT 的采集点必须晚于 CHECKPOINT_BEGIN 的 LSN（标记 " +
                          std::to_string(provider_marker) + " vs begin_lsn " +
                          std::to_string(back.value().begin_lsn) +
                          "）；否则采集之后才 BEGIN 的事务会被恢复漏掉");
            CHECK_MSG(back.value().att.count(t1.value()) == 1,
                      "检查点的 ATT 必须含仍在运行的事务 1");
        }
        (void)a;   // 故意泄漏：模拟崩溃
    }
    std::filesystem::remove_all(wal_dir, ec);
}

// C16: 检查点与事务并发时，恢复必须仍然成功
//
// C15 用回调精确验证了采集顺序；本用例走真实并发路径：多个事务线程不断
// begin/update/commit|abort，同时检查点线程不停打检查点。
//
// 判据是 `recover()` 必须成功。若采集被挪回 CHECKPOINT_BEGIN 之前，就会出现
// 「BEGIN 的 LSN < K、但事务不在采集到的 ATT 里」：增量 Analysis 从 K+1 起扫
// 扫不到那条 BEGIN，于是判为链断裂 → `recover()` **拒绝恢复**。
// 一个完全正常的并发时序就会让数据库起不来。
//
// 注意本用例是概率性的：只有恰好有事务的 BEGIN 落进那个窗口才会触发。
// C15 负责确定性地钉住顺序，本用例负责在真实并发下兜底。
void test_checkpoint_concurrent_with_transactions(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_concurrent";
    const std::string page_file = wal_dir + "/pages.dat";
    std::error_code ec;
    clean_dir(wal_dir);

    constexpr int kWorkers = 4;
    constexpr int kIters = 25;
    std::atomic<int> failures_here{0};

    // 每个事务独占一页，于是恢复后每页的内容是确定的：
    //   提交 → "CCCC"（after-image 保留）
    //   回滚 → "0000"（before-image 恢复）
    //   **崩溃时仍活跃 → 必须被 Undo 成 "0000"**
    //
    // after-image 刻意取可区分的值：回滚的写 "AAAA"、泄漏的写 "ZZZZ"。
    // 恢复后任何一页读到 "AAAA" 或 "ZZZZ"，就是**未提交数据留在盘上**——
    // 没有错误信号，正是这个用例要抓的东西。
    //
    // 关键设计：约 1/4 的事务被**故意泄漏**（new 之后不 delete），于是崩溃时
    // 它们仍在运行。此时检查点的 ATT 是它们唯一的救命稻草：漏记就等于放弃
    // 回滚。若所有事务都规规矩矩结束，崩溃时没有活跃事务，ATT 写错也无所谓
    // —— 那样这个用例对 ATT 缺陷毫无鉴别力。
    const int kPages = kWorkers * kIters;
    std::vector<int> expect;   // 0 = 应为 "0000"，1 = 应为 "CCCC"
    expect.assign(static_cast<size_t>(kPages), 0);

    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto* fs = new FileStore(page_file);
        CHECK(fs->open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(fs), BufferPoolOptions{32});

        std::atomic<bool> stop{false};
        std::vector<std::thread> workers;

        for (int w = 0; w < kWorkers; ++w) {
            workers.emplace_back([&, w]() {
                for (int i = 0; i < kIters; ++i) {
                    const auto tid = allocate_txn_id();
                    if (!tid.ok()) {
                        ++failures_here;
                        return;
                    }
                    // 堆上分配：泄漏分支必须能跳过析构（析构会 abort）
                    std::unique_ptr<Transaction> t(
                        new Transaction(wal, pool, tid.value()));
                    // 一事务一页，互不干扰：这样恢复后的页内容是确定的
                    const int slot = w * kIters + i;
                    const PageId page = static_cast<PageId>(1 + slot);
                    // 每 4 个里泄漏一个：崩溃时它们仍在运行
                    const bool leak = ((i % 4) == 2);
                    const bool will_abort = ((w + i) % 3 == 0);
                    if (!t->begin().ok()) {
                        ++failures_here;
                        continue;
                    }
                    const std::string before = "0000";
                    // 泄漏的事务写一个独一无二的标记值，便于事后分辨
                    const std::string after =
                        will_abort ? "AAAA" : (leak ? "ZZZZ" : "CCCC");
                    if (!t->update(page, 0, before.data(), before.size(),
                                  after.data()).ok()) {
                        ++failures_here;
                        continue;
                    }
                    expect[static_cast<size_t>(slot)] = (will_abort || leak) ? 0 : 1;
                    if (leak) {
                        // **故意泄漏**：不 commit、不 abort、不 delete。
                        // 栈上/unique_ptr 持有的 Transaction 析构时会 abort，
                        // 那样测到的就是「运行时正常回滚」而不是「崩溃时仍未
                        // 提交」—— 后者才是 ATT 要负责的场景。
                        WAL_TEST_ALLOW_LEAK(t.get());
                        t.release();
                        continue;
                    }
                    if (will_abort) {
                        (void)t->abort();
                    } else if (!t->commit().ok()) {
                        ++failures_here;
                    }
                }
            });
        }

        // 检查点线程：全程不停打检查点
        std::thread ckpt([&]() {
            while (!stop.load()) {
                const Result<Lsn> r = create_checkpoint(wal, pool);
                if (!r.ok()) ++failures_here;
            }
        });

        for (auto& t : workers) t.join();
        stop.store(true);
        ckpt.join();

        // 收尾必须有一个成功的检查点，否则恢复没有起点
        CHECK(create_checkpoint(wal, pool).ok());
    }
    CHECK_MSG(failures_here.load() == 0,
              "并发阶段出现 " + std::to_string(failures_here.load()) +
                  " 次失败");

    // 崩溃 → 恢复。必须成功；若 ATT 漏记，会有事务的 BEGIN 落在
    // CHECKPOINT_BEGIN 之前而增量扫描又看不到它，恢复会拒绝。
    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto* fs = new FileStore(page_file);
        CHECK(fs->open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(fs), BufferPoolOptions{32});

        const Result<RecoveryReport> rep = recover(wal, pool);
        CHECK_MSG(rep.ok(),
                  rep.ok() ? "" : ("并发检查点后恢复失败: " + rep.error()).c_str());

        // 恢复必须幂等：第二次不应再回滚任何东西
        if (rep.ok()) {
            const Result<RecoveryReport> again = recover(wal, pool);
            CHECK(again.ok());
            if (again.ok()) {
                CHECK_MSG(again.value().undo.txns_aborted == 0,
                          "恢复必须幂等：第二次不应再回滚事务，实际 " +
                              std::to_string(again.value().undo.txns_aborted));
            }
        }

        // 逐页核对：任何读到 "AAAA"（回滚的 after-image）或 "ZZZZ"（泄漏事务的
        // after-image）的页，都是未提交数据留在了盘上
        int leaked = 0;
        std::string first_leak;
        for (int slot = 0; slot < kPages; ++slot) {
            const std::string got =
                read_page(pool, static_cast<PageId>(1 + slot), 0, 4);
            const std::string want =
                expect[static_cast<size_t>(slot)] == 1 ? "CCCC" : "0000";
            if (got == "AAAA" || got == "ZZZZ") {
                if (leaked == 0) {
                    first_leak = "page " + std::to_string(1 + slot) +
                                 "=\"" + got + "\"";
                }
                ++leaked;
            } else if (got != want) {
                CHECK_MSG(false,
                          ("page " + std::to_string(1 + slot) + " 期望 \"" +
                           want + "\" 实际 \"" + got + "\"").c_str());
            }
        }
        CHECK_MSG(leaked == 0,
                  "有 " + std::to_string(leaked) +
                      " 页残留未提交数据（首个：" + first_leak +
                      "）—— ATT 漏记了崩溃时仍在运行的事务，或恢复漏回滚");
    }
    std::filesystem::remove_all(wal_dir, ec);
}

// C17: 恢复必须把事务从活跃表里清掉
//
// 恢复期回滚走的是 `undo()`，它用**裸 `wal.append()`** 写 ABORT 记录，并不经过
// `Transaction::abort()` —— 于是注册表（`TxnRegistry`）里那些「已经被恢复回滚」的
// 事务仍然是 active。后果有两处，都不是「多扫一点日志」那种无害问题：
//
//   · 紧接着的检查点会把已 abort 的事务**记成活跃**，于是下一次恢复又去回滚它。
//   · 保留策略拿 ATT 里未完成事务的 `first_lsn` 当回收下界（retention.cpp），
//     一个幽灵事务会**永久钉住 WAL 回收** —— 磁盘一天天涨，没人知道是谁害的。
//
// 注意这只在「恢复与登记发生在同一进程」时才可见：正常的崩溃重启会换一个进程、
// 注册表自然是空的。本用例刻意在**不重启引擎**的情况下调用 `recover()`。
void test_recover_clears_txn_registry(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_recover_registry";
    const std::string page_file = wal_dir + "/pages.dat";
    std::error_code ec;
    clean_dir(wal_dir);

    const auto committed = allocate_txn_id();
    const auto crashed = allocate_txn_id();
    CHECK(committed.ok());
    CHECK(crashed.ok());

    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());
    auto* fs = new FileStore(page_file);
    CHECK(fs->open().ok());
    BufferPool pool(std::unique_ptr<PageStore>(fs), BufferPoolOptions{16});

    // 事务 1：提交，page 1 → GOOD
    {
        Transaction a(wal, pool, committed.value());
        CHECK(a.begin().ok());
        CHECK(a.update(1, 0, "orig", 4, "GOOD").ok());
        CHECK(a.commit().ok());
    }
    CHECK(pool.flush_dirty(wal).ok());

    // 检查点：ATT 为空
    CHECK(create_checkpoint(wal, pool).ok());

    // 事务 2：只 begin + update，故意不提交 → 崩溃时仍在运行
    auto* leak = new Transaction(wal, pool, crashed.value());
    WAL_TEST_ALLOW_LEAK(leak);
    CHECK(leak->begin().ok());
    CHECK(leak->update(2, 0, "keep", 4, "LOST").ok());
    CHECK(pool.flush_dirty(wal).ok());
    CHECK_MSG(wal.txn_registry().contains(crashed.value()),
              "崩溃前事务 2 应在活跃表里");

    // ---- 同一个引擎、**不重启**，直接恢复
    const Result<RecoveryReport> rep = recover(wal, pool);
    CHECK_MSG(rep.ok(),
              rep.ok() ? "" : ("recover 失败: " + rep.error()).c_str());
    if (rep.ok()) {
        CHECK_MSG(rep.value().undo.txns_aborted == 1,
                  "事务 2 应被回滚");
    }
    CHECK_MSG(read_page(pool, 1, 0, 4) == "GOOD", "已提交数据必须保留");
    CHECK_MSG(read_page(pool, 2, 0, 4) == "keep", "未提交改动必须被撤销");

    // 恢复已经回滚了事务 2，它**不该**还在活跃表里
    CHECK_MSG(!wal.txn_registry().contains(crashed.value()),
              "恢复已回滚该事务，却仍留在活跃事务表里 —— "
              "紧接着的检查点会把它记成活跃，保留策略还会被它的 first_lsn "
              "永久钉住");

    // 恢复之后再做检查点：ATT 必须是空的
    bool found = false;
    const Result<Lsn> ck = create_checkpoint(wal, pool);
    CHECK(ck.ok());
    const Result<CheckpointData> back =
        find_last_checkpoint(wal, wal.next_lsn(), &found);
    CHECK(found);
    CHECK(back.ok());
    CHECK_MSG(back.ok() && back.value().att.empty(),
              "恢复后的检查点 ATT 必须为空（幽灵事务会让下一次恢复重复回滚）");

    // 恢复之后引擎仍可正常使用
    {
        Transaction c(wal, pool, 3);
        CHECK(c.begin().ok());
        CHECK(c.update(3, 0, "void", 4, "LIVE").ok());
        CHECK(c.commit().ok());
    }
    CHECK(pool.flush_dirty(wal).ok());
    CHECK_MSG(read_page(pool, 3, 0, 4) == "LIVE",
              "恢复之后必须还能正常提交新事务");

    (void)leak;   // 故意泄漏，模拟崩溃现场
    std::filesystem::remove_all(wal_dir, ec);
}

// C18: 同进程内两个引擎必须互不可见
//
// 活跃事务表刻意做成**每引擎一份**而不是进程全局单例（见 txn_registry.h）。
// 这个决定此前只有「单元测试各测各的」，从未被端到端验证过 —— 而它错起来是
// 灾难性的：A 的检查点若把 B 的事务写进自己的 ATT，恢复 A 时会去回滚 B 的
// 日志，而那些 LSN 在 A 里根本不存在。
//
// 本用例同时开着两个引擎、各自的 WAL 目录与页文件，交替操作，然后检查：
//   · A 的检查点 ATT 只含 A 的活跃事务，**不含** B 的
//   · B 的检查点 ATT 为空（B 的事务已提交）
//   · 恢复 A 之后 B 的 WAL 与页数据**完全不受影响**
//
// 换成全局单例时第一条就会失败。
void test_two_engines_are_isolated(const std::string& base) {
    const std::string dir_a = base + "/two_eng_a";
    const std::string dir_b = base + "/two_eng_b";
    std::error_code ec;
    clean_dir(dir_a);
    clean_dir(dir_b);

    const auto a_txn = allocate_txn_id();
    const auto b_txn = allocate_txn_id();
    CHECK(a_txn.ok());
    CHECK(b_txn.ok());

    WalEngine wal_a({dir_a});
    WalEngine wal_b({dir_b});
    CHECK_MSG(wal_a.open().ok(), "引擎 A 应能打开");
    CHECK_MSG(wal_b.open().ok(), "引擎 B 应能打开（不同目录互不冲突）");

    // 直接钉住设计前提：两个引擎必须**各持一份**事务表。
    //
    // 下面那些行为断言（A 的 ATT 不含 B 的事务）依赖这个前提，但它们是间接的
    // —— 一旦有人把访问器改成返回某个共享实例，还要等某个具体事务恰好在同一
    // 检查点窗口里活跃才暴露。这一条是即时的、无概率的。
    CHECK_MSG(&wal_a.txn_registry() != &wal_b.txn_registry(),
              "两个引擎返回了同一张事务表 —— 必须是每引擎一份。"
              "全局单例会让 A 的检查点记下 B 的事务，恢复 A 时去回滚 B 的日志");

    auto* fsa = new FileStore(dir_a + "/pages.dat");
    auto* fsb = new FileStore(dir_b + "/pages.dat");
    CHECK(fsa->open().ok());
    CHECK(fsb->open().ok());
    BufferPool pool_a(std::unique_ptr<PageStore>(fsa), BufferPoolOptions{16});
    BufferPool pool_b(std::unique_ptr<PageStore>(fsb), BufferPoolOptions{16});

    // A 的事务：只 begin + update，故意不提交 ⇒ 活跃
    auto* ta = new Transaction(wal_a, pool_a, a_txn.value());
    WAL_TEST_ALLOW_LEAK(ta);
    CHECK(ta->begin().ok());
    CHECK(ta->update(1, 0, "aaaa", 4, "AAAA").ok());
    CHECK(pool_a.flush_dirty(wal_a).ok());

    // B 的事务：正常提交 ⇒ 不再活跃
    {
        Transaction tb(wal_b, pool_b, b_txn.value());
        CHECK(tb.begin().ok());
        CHECK(tb.update(1, 0, "bbbb", 4, "BBBB").ok());
        CHECK(tb.commit().ok());
    }
    CHECK(pool_b.flush_dirty(wal_b).ok());

    CHECK(wal_a.txn_registry().contains(a_txn.value()));
    CHECK_MSG(!wal_b.txn_registry().contains(b_txn.value()),
              "B 的事务已提交，不该还在活跃表里");

    // ---- A 的检查点：ATT 只应有 A 的事务
    const Result<Lsn> ck_a = create_checkpoint(wal_a, pool_a);
    CHECK(ck_a.ok());
    {
        bool found = false;
        const Result<CheckpointData> da =
            find_last_checkpoint(wal_a, wal_a.next_lsn(), &found);
        CHECK(found);
        CHECK(da.ok());
        if (da.ok()) {
            CHECK_MSG(da.value().att.count(a_txn.value()) == 1,
                      "A 的 ATT 必须含 A 自己的活跃事务");
            CHECK_MSG(da.value().att.count(b_txn.value()) == 0,
                      "A 的 ATT 混进了 B 的事务 —— 事务表是进程全局的。"
                      "恢复 A 时会去回滚 B 的日志，而那些 LSN 在 A 里不存在");
        }
    }

    // ---- B 的检查点：ATT 应为空
    {
        const Result<Lsn> ck_b = create_checkpoint(wal_b, pool_b);
        CHECK(ck_b.ok());
        bool found = false;
        const Result<CheckpointData> db =
            find_last_checkpoint(wal_b, wal_b.next_lsn(), &found);
        CHECK(found);
        CHECK(db.ok());
        CHECK_MSG(db.ok() && db.value().att.empty(),
                  "B 没有活跃事务，ATT 必须为空（若含 A 的事务即说明表是全局的）");
    }

    // ---- 恢复 A，B 必须毫发无损
    const Result<RecoveryReport> rep = recover(wal_a, pool_a);
    CHECK_MSG(rep.ok(),
              rep.ok() ? "" : ("恢复 A 失败: " + rep.error()).c_str());
    CHECK_MSG(read_page(pool_a, 1, 0, 4) == "aaaa",
              "A 的未提交改动必须被撤销");
    CHECK_MSG(read_page(pool_b, 1, 0, 4) == "BBBB",
              "恢复 A 绝不能碰 B 的页数据");

    // B 仍可继续正常使用
    {
        const auto b2 = allocate_txn_id();
        CHECK(b2.ok());
        Transaction tb(wal_b, pool_b, b2.value());
        CHECK(tb.begin().ok());
        CHECK(tb.update(1, 0, "BBBB", 4, "CCCC").ok());
        CHECK(tb.commit().ok());
    }
    CHECK_MSG(read_page(pool_b, 1, 0, 4) == "CCCC", "B 应仍能正常提交");

    (void)ta;   // 故意泄漏，模拟 A 崩溃时仍在运行
    std::filesystem::remove_all(dir_a, ec);
    std::filesystem::remove_all(dir_b, ec);
}

// 删除测试目录。
//
// 注意：这里**不是**断言成败，而是有界重试后打印结果。原因是实测发现，本套件里
// 许多用例（不只是这一个）都是在 `WalEngine`/`FileStore` 的作用域之外调用
// `remove_all`，且用 `error_code` 把错误整个吞掉 —— 于是「根本没删干净」这件事
// 在测试输出里完全看不见。而一旦反过来严格断言，Windows 的句柄释放时机会把这个
// 用例变成间歇性失败，且病因在几百行之外。
//
// 所以这里折中：**有界重试 + 可见告警**。真的泄漏会一直打出来，正常的时序抖动
// 不会误报成测试失败。
// 删除测试目录，并**要求真的删掉了**。
//
// 这里曾经是 `remove_all(dir, ec)` 之后不检查 `ec`，把「根本没删干净」在输出里整个
// 吞掉 —— 下一次运行才因目录锁或残留段莫名失败，病灶与病因隔了整整一个用例、还跨
// 进程，排查成本极高。
//
// 把它改成可见之后，根因立刻就浮出来了：本文件上面这个 `FileStore` 的析构是
// `= default`，**从不关闭 fd**。于是每个用例都泄漏一个 pages.dat 句柄，进程存续期间
// 该文件永远删不掉 —— 而 WAL 段与 `.wal.lock` 都删得掉，所以看起来像是「WAL 目录
// 有问题」，其实问题在页文件这一侧。
//
// 现在是有界重试 + 硬断言：fd 确实关掉了，就该第一次就删成功。
static int remove_all_strict(const std::string& dir) {
    for (int attempt = 1; attempt <= 20; ++attempt) {
        std::error_code ec;
        clean_dir(dir);
        if (!ec) return attempt;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return -1;
}

// C19: 恢复期间必须拒绝写入
//
// `recover()` 在 `end = next_lsn()` 处判定「崩溃瞬间仍活跃的事务」，据此沿它们的
// 链做 Undo。若此刻允许并发写入：
//
//   恢复判定事务 T 仍活跃（它在检查点 ATT 里）
//     → T 提交，COMMIT 拿到 LSN > end，commit() 返回 **OK**
//     → 恢复随后 Undo T、写 CLR —— 把一个已经提交成功的事务改回去
//
// 客户端拿到的是「提交成功」，没有报错、没有告警，数据没了。
//
// 修法不是「请不要在恢复时写入」这种约定，而是**结构性**地拒绝：恢复期间
// `append()` / `truncate()` / `discard_before()` 一律返回错误。
//
// 本用例不靠线程时序 —— 直接用 `begin_recovery()` 显式进入恢复模式，于是
// 「提交被拒」这件事是确定的，不依赖运气。
void test_recovery_rejects_concurrent_writes(const std::string& base) {
    const std::string wal_dir = base + "/ckpt_recovery_guard";
    const std::string page_file = wal_dir + "/pages.dat";
    std::error_code ec;
    clean_dir(wal_dir);

    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        auto* fs = new FileStore(page_file);
        CHECK(fs->open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(fs), BufferPoolOptions{16});

        // 一个已经提交的事务（保证页上有真实数据，也让恢复有检查点可用）
        {
            Transaction a(wal, pool, 1);
            CHECK(a.begin().ok());
            CHECK(a.update(1, 0, "orig", 4, "GOOD").ok());
            CHECK(a.commit().ok());
        }
        CHECK(pool.flush_dirty(wal).ok());
        CHECK(create_checkpoint(wal, pool).ok());

        // 事务 2：begin + update，之后一直 running（崩溃现场的活跃事务）
        const auto t2 = allocate_txn_id();
        CHECK(t2.ok());
        auto* leak = new Transaction(wal, pool, t2.value());
        WAL_TEST_ALLOW_LEAK(leak);
        CHECK(leak->begin().ok());
        CHECK(leak->update(2, 0, "keep", 4, "LOST").ok());
        CHECK(pool.flush_dirty(wal).ok());

        // ---- 进入恢复模式
        CHECK(wal.begin_recovery().ok());
        CHECK(wal.in_recovery());
        CHECK_MSG(!wal.begin_recovery().ok(),
                  "重复 begin_recovery 必须失败：嵌套恢复会让两次 Undo 互相踩踏");

        // 恢复期间写入必须被拒
        //
        // 关键：**从另一个线程**尝试写入，且此时恢复线程**正处在放行作用域内**
        // （模拟恢复正在写 CLR）。若放行标记不是线程局部的，而是普通计数器或
        // 成员变量，那么别的线程也会被一起放行 —— 而那正是守卫存在的理由。
        //
        // 只有在「作用域已生效」时才能区分这两种实现，所以必须把 other 线程
        // 放在作用域**里面**发起。
        std::atomic<int> other_thread_accepted{0};
        {
            WalEngine::RecoveryWriterScope recovery_writer{wal};
            std::thread other([&]() {
                auto r = wal.append(RecordType::UPDATE, 98, kNullLsn,
                                    std::vector<std::byte>(8, std::byte{0}));
                if (r.ok()) ++other_thread_accepted;
            });
            other.join();
        }
        CHECK_MSG(other_thread_accepted.load() == 0,
                  "别的线程在恢复期间居然能 append —— 放行范围过宽（放行必须是"
                  "线程局部的，否则恢复写日志时会把所有线程一起放行）");

        {
            Transaction c(wal, pool, 99);
            // begin 本身就该失败（它要 append BEGIN）
            const Status b = c.begin();
            CHECK_MSG(!b.ok(),
                      ("恢复期间事务必须无法开始: " + b.error()).c_str());
        }
        {
            auto direct = wal.append(RecordType::UPDATE, 99, kNullLsn,
                                     std::vector<std::byte>(8, std::byte{0}));
            CHECK_MSG(!direct.ok(), "恢复期间裸 append 必须被拒");
            CHECK_MSG(!direct.ok() &&
                          direct.error().find("recovery") != std::string::npos,
                      "错误信息应说明是恢复模式拒绝了写入");
        }
        CHECK_MSG(!wal.truncate(1).ok(), "恢复期间 truncate 必须被拒");
        CHECK_MSG(!wal.discard_before(wal.next_lsn()).ok(),
                  "恢复期间 discard_before 必须被拒（它会删掉恢复正在读的段）");

        // ---- 退出恢复模式后一切恢复正常
        wal.end_recovery();
        CHECK(!wal.in_recovery());
        {
            Transaction c(wal, pool, 100);
            CHECK_MSG(c.begin().ok(), "退出恢复模式后必须能正常开始事务");
            CHECK(c.update(3, 0, "void", 4, "LIVE").ok());
            CHECK_MSG(c.commit().ok(), "退出恢复模式后必须能正常提交");
        }

        // ---- 真正的 recover() 自己会进出恢复模式
        const Result<RecoveryReport> rep = recover(wal, pool);
        CHECK_MSG(rep.ok(), rep.ok() ? "" : ("recover 失败: " + rep.error()).c_str());
        CHECK_MSG(!wal.in_recovery(),
                  "recover() 返回后必须已退出恢复模式（否则引擎被永久卡住）");
        CHECK_MSG(wal.begin_recovery().ok(),
                  "recover() 之后应能再次进入恢复模式（说明标志确实被释放了）");
        wal.end_recovery();

        // 事务 2 仍活跃且从未提交 ⇒ 必须被撤销；事务 1、3 的已提交数据必须保留
        CHECK_MSG(read_page(pool, 1, 0, 4) == "GOOD", "已提交数据必须保留");
        CHECK_MSG(read_page(pool, 2, 0, 4) == "keep",
                  "崩溃时活跃的事务必须被撤销 —— 它从未成功提交过");
        CHECK_MSG(read_page(pool, 3, 0, 4) == "LIVE", "恢复前提交的数据必须保留");

        (void)leak;   // 故意泄漏，模拟崩溃现场
    }
    // 引擎与页文件都已析构后才能删目录。提前删会在 Windows 上因句柄仍被占用
    // 而失败 —— 而且失败会被下面的 ec 静默吞掉，于是这个用例可能在「根本没
    // 清理干净」的情况下照样报 ok，下一次运行才因目录锁而莫名其妙地失败。
    const int removed = remove_all_strict(wal_dir);
    CHECK_MSG(removed > 0,
              ("删除测试目录失败 —— PageStore 的 fd 是否泄漏？: " + wal_dir).c_str());

    // ---- recover() **失败**时也必须退出恢复模式（RAII 的真正考验）
    //
    // 中途 return Err 的分支才是 RAII 存在的理由：只要有一条失败路径忘了
    // end_recovery()，引擎就永久停在恢复模式 —— 之后**所有**写入都被拒，库再也
    // 起不来，而症状（「写不进去」）与原因（一个恢复标志泄漏了）完全对不上号。
    //
    // 制造一次真实的 recover() 失败：事务只有 UPDATE 没有 BEGIN ⇒ 链断裂。
    // 注意不能用手工 begin/end 摆拍那种 —— 那测的是 begin_recovery 的 CAS，
    // 与 recover 的 RAII 无关。
    const std::string broken_dir = base + "/ckpt_recovery_guard_broken";
    std::filesystem::remove_all(broken_dir, ec);
    {
        WalEngine bw({broken_dir});
        CHECK(bw.open().ok());
        auto* bfs = new FileStore(broken_dir + "/pages.dat");
        CHECK(bfs->open().ok());
        BufferPool bpool(std::unique_ptr<PageStore>(bfs), BufferPoolOptions{16});

        const auto phantom = allocate_txn_id();
        CHECK(phantom.ok());
        const DataChange pc = ch(7, 0, "orig", "PHANTOM");
        const auto pu = bw.append(RecordType::UPDATE, phantom.value(), kNullLsn,
                                  encode_data_change(pc));
        CHECK(pu.ok());
        CHECK(bw.flush(pu.value()).ok());
        CHECK(apply_change(bpool, pc, pu.value(), false).ok());

        const Result<RecoveryReport> bad = recover(bw, bpool);
        CHECK_MSG(!bad.ok(), "链断裂的日志必须让 recover 拒绝，而不是猜状态硬恢复");

        CHECK_MSG(!bw.in_recovery(),
                  "recover() 失败后仍停在恢复模式 —— 引擎被永久卡死，之后所有写入"
                  "都会被拒，而症状与原因完全对不上号");

        // 光断言 in_recovery()==false 不够：标志与 append 的实际行为可能脱节。
        // 必须真的写一次，才知道引擎还能用。
        const auto after = bw.append(RecordType::NOP, 0, kNullLsn, {});
        CHECK_MSG(after.ok(),
                  ("失败恢复之后必须还能写入: " + after.error()).c_str());
    }
    const int removed_broken = remove_all_strict(broken_dir);
    CHECK_MSG(removed_broken > 0,
              ("删除测试目录失败 —— PageStore 的 fd 是否泄漏？: " + broken_dir).c_str());
}

}  // namespace

int main(int argc, char** argv) {
    const std::string base = (argc > 1) ? argv[1] : std::string("ckpt_data");

    struct Case {
        const char* name;
        void (*fn)(const std::string&);
    };
    const Case cases[] = {
        {"encode_roundtrip", test_encode_roundtrip},
        {"collect_dpt_before_flush", test_collect_dpt_before_flush},
        {"checkpoint_end_durable_before_flush",
         test_checkpoint_end_durable_before_flush},
        {"recover_across_restart", test_recover_across_restart},
        {"true_crash_restart", test_true_crash_restart},
        {"no_checkpoint", test_no_checkpoint},
        {"corrupt_checkpoint_reports_error", test_corrupt_checkpoint_reports_error},
        {"truncate_rejects_null_lsn", test_truncate_rejects_null_lsn},
        {"truncate_wal_rewinds_page_meta",
         test_truncate_wal_rewinds_page_meta},
        {"find_last_checkpoint_skips_corrupt",
         test_find_last_checkpoint_skips_corrupt},
        {"truncate_lsn", test_truncate_lsn},
        {"crash_before_begin", test_crash_before_begin},
        {"checkpoint_records_running_txn", test_checkpoint_records_running_txn},
        {"att_captured_after_checkpoint_begin",
         test_att_captured_after_checkpoint_begin},
        {"checkpoint_concurrent_with_transactions",
         test_checkpoint_concurrent_with_transactions},
        {"two_engines_are_isolated", test_two_engines_are_isolated},
        {"recovery_rejects_concurrent_writes", test_recovery_rejects_concurrent_writes},
        {"recover_clears_txn_registry", test_recover_clears_txn_registry},
        {"checkpoint_with_committed_txn_not_undone",
         test_checkpoint_with_committed_txn_not_undone},
        {"empty_dpt_redo_starts_at_checkpoint",
         test_empty_dpt_redo_starts_at_checkpoint},
        {"async_checkpoint_non_blocking", test_async_checkpoint_non_blocking},
        {"checkpoint_then_more_work", test_checkpoint_then_more_work},
    };

    for (const Case& c : cases) {
        const int before = failures;
        c.fn(base);
        std::printf("  %-38s %s\n", c.name,
                    failures == before ? "ok" : "FAILED");
        std::fflush(stdout);
    }

    if (failures != 0) {
        std::fprintf(stderr, "CKPT TESTS FAILED: %d checks\n", failures);
        return 1;
    }
    std::printf("CKPT TESTS OK\n");
    return 0;
}