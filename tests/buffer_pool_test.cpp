// buffer_pool_test.cpp —— 最小页缓存测试
//
// 重点是 WAL-before-page 与 recLSN（DPT 的来源）。这两条若不成立，
// 恢复要么丢数据要么跳过未刷的页——都是静默的数据损坏。
#include <cstdio>
#include <fstream>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "wal/buffer_pool.h"
#include "wal/crc32c.h"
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

// 页内容变更只走 apply_bytes（池锁内完成 memcpy + 标脏）——与生产代码守同
// 一条锁纪律，不再演示「fetch 后锁外改页」这种已被禁止的写法。
void put_text(BufferPool& p, PageId id, uint32_t off, const std::string& s,
              Lsn lsn) {
    const Status st = p.apply_bytes(id, off,
                                    reinterpret_cast<const std::byte*>(s.data()),
                                    s.size(), lsn);
    CHECK_MSG(st.ok(), ("apply_bytes 失败: " + st.error()).c_str());
}

// 单线程只读 helper：读页内容（锁纪律只禁止锁外**写**）。
std::string get_text(const std::vector<std::byte>& d, size_t off,
                     size_t n) {
    return std::string(reinterpret_cast<const char*>(d.data()) + off, n);
}

// 内存版 PageStore，便于断言「页是否真的落盘」。
//
// 关键：记录**写页那一刻**的 wal.durable_lsn()。只在 flush_dirty 返回后
// 再查 durable_lsn 是无效的——写线程可能恰好已自行推进水位线，那样即使
// 违反 WAL-before-page 也测不出来。必须在写发生的瞬间取样。
class MemStore : public PageStore {
public:
    Status read(PageId id, std::vector<std::byte>& out) override {
        auto it = pages.find(id);
        out = std::vector<std::byte>(kPageSize, std::byte{0});
        if (it != pages.end()) out = it->second;
        ++reads;
        return Status::Ok();
    }
Status write(PageId id, const std::vector<std::byte>& data) override {
        // 刻意不立刻生效——只有 sync() 之后才算数。这模拟真实存储中
        // 「写进 OS 页缓存 ≠ 已持久化」这一点，也正是加 sync() 的理由。
        pending[id] = data;
        if (wal != nullptr) {
            durable_at_write = wal->durable_lsn();
            write_order.push_back(id);
        }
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

    // 只读 sync 之后的持久化视图
    std::vector<std::byte> persisted(PageId id) const {
        auto it = pages.find(id);
        if (it == pages.end()) return std::vector<std::byte>(kPageSize, std::byte{0});
        return it->second;
    }

    std::map<PageId, std::vector<std::byte>> pages;     // 已持久化
    std::map<PageId, std::vector<std::byte>> pending;   // 已 write 未 sync
    std::vector<PageId> write_order;
    Lsn durable_at_write{kNullLsn};
    const WalEngine* wal{nullptr};
    bool fail_sync{false};
    int reads = 0, writes = 0, syncs = 0;
};

// B1: 基本读写与 pin/unpin（带真实 WAL 引擎）
void test_basic_with_wal(const std::string& base) {
    const std::string wal_dir = base + "/basic_wal";
    std::filesystem::remove_all(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    // 必须先写 WAL 再标脏：flush_dirty 会结构性地把 WAL 刷到 page_lsn。
    // 若对应的日志记录根本不存在，flush_dirty 会**显式报错**（见 B13），
    // 而不是等一个永不出现的位置——WAL-before-page 无法满足时只有两种
    // 诚实的结果：报错或挂起，显式报错是其中唯一可诊断的。
    auto rec = wal.append(RecordType::UPDATE, 1, kNullLsn, body_of("u"));
    CHECK(rec.ok());
    CHECK(wal.flush(rec.value()).ok());

    auto store = std::unique_ptr<MemStore>(new MemStore());
    MemStore* raw = store.get();
    BufferPool pool(std::move(store), BufferPoolOptions{8});

    auto p = pool.fetch_page(42);
    CHECK(p.ok());
    put_text(pool, 42, 0, "hello", rec.value());
    CHECK(pool.dirty_count() == 1);

    const auto fr = pool.flush_dirty(wal);
    CHECK(fr.ok());
    CHECK_MSG(fr.value().pages_written == 1, "应刷 1 页");
    CHECK_MSG(raw->writes == 1, "PageStore 应被写 1 次");
    CHECK_MSG(raw->pages.count(42) == 1, "页 42 应已落盘");

    // 刷完不再是脏页
    CHECK_MSG(pool.dirty_count() == 0, "刷盘后不应再有脏页");
    // 且 recLSN 上报后被清空，避免重复计入 DPT
    CHECK_MSG(fr.value().rec_lsns.at(42) == rec.value(),
              ("recLSN 应等于该 UPDATE 的 LSN " +
               std::to_string(rec.value())).c_str());
    const auto fr2 = pool.flush_dirty(wal);
    CHECK(fr2.ok());
    CHECK_MSG(fr2.value().rec_lsns.empty(),
              "第二次刷盘不应重复上报 recLSN");

    CHECK(pool.unpin_page(42).ok());
}

// B2: WAL-before-page —— 页的 page_lsn 超过 durable 时必须先刷 WAL
void test_wal_before_page(const std::string& base) {
    const std::string wal_dir = base + "/walbefore";
    std::filesystem::remove_all(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto store = std::unique_ptr<MemStore>(new MemStore());
    MemStore* raw = store.get();
    raw->wal = &wal;   // 记录写页瞬间的 durable_lsn
    BufferPool pool(std::move(store), BufferPoolOptions{8});

    auto r = wal.append(RecordType::UPDATE, 1, kNullLsn, body_of("x"));
    CHECK(r.ok());
    const Lsn update_lsn = r.value();
    // 故意不 flush：写页时 WAL 很可能尚未持久化

    auto p = pool.fetch_page(1);
    CHECK(p.ok());
    put_text(pool, 1, 0, "dirty", update_lsn);
    const Result<Lsn> pl = pool.page_lsn(1);
    CHECK_MSG(pl.ok() && pl.value() == update_lsn,
              "page_lsn 应为 UPDATE 的 LSN");

    const auto fr = pool.flush_dirty(wal);
    CHECK_MSG(fr.ok(), "flush_dirty 应先刷 WAL 再写页");
    CHECK_MSG(raw->writes == 1, "页应已写入");

    // 决定性断言：写页**那一刻** WAL 必须已持久化到 page_lsn。
    // 只在 flush_dirty 返回后查 durable_lsn 是无效的——写线程可能恰好
    // 已自行推进水位线，那样即使违反 WAL-before-page 也测不出来。
    CHECK_MSG(raw->durable_at_write >= update_lsn,
              ("WAL-before-page 被违反：写页瞬间 durable_lsn=" +
               std::to_string(raw->durable_at_write) + " < page_lsn=" +
               std::to_string(update_lsn)).c_str());
}

// B3: WAL 无法达到持久化时，一张页都不能写
//
// 这是 WAL-before-page 的**决定性**断言：用一个未 open 的 WalEngine，
// 其 flush() 必然立即失败，于是 flush_dirty 必须整批放弃。
//
// 反面做法（只在 flush_dirty 返回后查 durable_lsn）是无效的：写线程可能
// 恰好已自行推进水位线，违反规则的实现也能蒙混过关——实测确实蒙混过关过。
void test_no_page_write_when_wal_cannot_sync(const std::string& base) {
    const std::string wal_dir = base + "/walfail";
    std::filesystem::remove_all(wal_dir);

    WalEngine closed({wal_dir});   // 故意不 open()
    // 用一个可用的引擎产生日志记录
    std::vector<Lsn> lsns;
    {
        WalEngine open_wal({wal_dir});
        CHECK(open_wal.open().ok());
        Lsn prev = kNullLsn;
        for (int i = 0; i < 3; ++i) {
            auto r = open_wal.append(RecordType::UPDATE, 1, prev,
                                     body_of("u"));
            CHECK(r.ok());
            prev = r.value();
            lsns.push_back(prev);
        }
        CHECK(open_wal.flush(prev).ok());
    }
    // closed 未 open → flush 必然报错

    auto store = std::unique_ptr<MemStore>(new MemStore());
    MemStore* raw = store.get();
    raw->wal = &closed;
    BufferPool pool(std::move(store), BufferPoolOptions{8});

    auto p = pool.fetch_page(1);
    CHECK(p.ok());
    put_text(pool, 1, 0, "dirty", lsns[0]);

    const auto fr = pool.flush_dirty(closed);
    CHECK_MSG(!fr.ok(), "WAL 无法持久化时 flush_dirty 必须失败");
    CHECK_MSG(raw->writes == 0,
              ("WAL 未持久化却写了页（writes=" +
               std::to_string(raw->writes) + "）——违反 WAL-before-page").c_str());
    CHECK_MSG(pool.dirty_count() == 1, "失败后页必须仍是脏的，可重试");

// 用可用的引擎重试 → 应成功
    WalEngine good({wal_dir});
    CHECK(good.open().ok());
    raw->wal = &good;   // 换掉未 open 的 closed，避免取样时崩溃
    const auto fr2 = pool.flush_dirty(good);
    CHECK_MSG(fr2.ok(), "WAL 可用后重试应成功");
    CHECK_MSG(raw->writes == 1, "重试后应写入 1 页");
    CHECK_MSG(raw->durable_at_write >= lsns[0],
              "重试写页时 WAL 必须已持久化到 page_lsn");
}

// B13: page_lsn 越过 WAL 末尾 → 显式失败，而不是等一个永不出现的位置
//
// `flush_dirty` 必须先让 WAL 持久化到 max(page_lsn)。若某页的 page_lsn
// 比 `next_lsn()` 还大，这个位置永远不会被追加，`wait_durable` 会一直等
// ——**挂起**是最糟的失败形态：没有错误、没有超时、只有卡死。
//
// 真实路径不会产生这种页（page_lsn 一律来自已追加的记录，必然 < next_lsn），
// 但它可以通过人工构造或错误的恢复代码出现，所以判据写成显式的。
void test_flush_dirty_rejects_future_page_lsn(const std::string& base) {
    const std::string wal_dir = base + "/future_lsn";
    std::filesystem::remove_all(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto rec = wal.append(RecordType::UPDATE, 1, kNullLsn, body_of("u"));
    CHECK(rec.ok());
    CHECK(wal.flush(rec.value()).ok());

    auto store = std::unique_ptr<MemStore>(new MemStore());
    MemStore* raw = store.get();
    BufferPool pool(std::move(store), BufferPoolOptions{8});

    // 比 WAL 末尾还大 100：这个 LSN 对应的记录不存在，也永远不会存在
    const Lsn future = wal.next_lsn() + 100;
    put_text(pool, 7, 0, "future", future);
    CHECK_MSG(pool.dirty_count() == 1, "前提：页已是脏的");

    const auto fr = pool.flush_dirty(wal);
    CHECK_MSG(!fr.ok(), "page_lsn 越过 WAL 末尾时 flush_dirty 必须报错而非挂起");
    if (!fr.ok()) {
        CHECK_MSG(fr.error().find("beyond WAL end") != std::string::npos,
                  ("错误信息应指明 page_lsn 越过 WAL 末尾: " +
                   fr.error()).c_str());
        CHECK_MSG(fr.error().find("page 7") != std::string::npos,
                  "错误信息应指明是哪个页");
    }
    CHECK_MSG(raw->writes == 0, "拒绝时不得写任何页");
    CHECK_MSG(pool.dirty_count() == 1, "拒绝后页仍应是脏的（现场未被破坏）");
}

// B2b: 未 open() 的引擎上调用公开访问器不得崩溃
void test_unopened_engine_accessors(const std::string& base) {
    const std::string wal_dir = base + "/unopened";
    std::filesystem::remove_all(wal_dir);
    WalEngine e({wal_dir});       // 从不 open()
    CHECK_MSG(!e.is_open(), "未 open 的引擎 is_open 应为 false");
    CHECK_MSG(e.durable_lsn() == 0, "未 open 时 durable_lsn 应为 0");
    CHECK_MSG(e.next_lsn() == 1, "未 open 时 next_lsn 应为初值 1");
    CHECK_MSG(!e.flush(1).ok(), "未 open 时 flush 应报错");
    auto r = e.append(RecordType::UPDATE, 1, kNullLsn, body_of("x"));
    CHECK_MSG(!r.ok(), "未 open 时 append 应报错");
    CHECK_MSG(!e.truncate(1).ok(), "未 open 时 truncate 应报错");
    CHECK_MSG(!e.scan(1, kMaxLsn).ok(), "未 open 时 scan 应报错");
    CHECK_MSG(!e.recover().ok(), "未 open 时 recover 应报错");
}

// B4: 容量耗尽 —— 全部 pin 住时 fetch 必须报错，且不驱逐脏页
void test_capacity_exhaustion(const std::string& base) {
    const std::string wal_dir = base + "/capacity";
    std::filesystem::remove_all(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    // 先写足量 WAL 记录并刷盘：flush_dirty 会把 WAL 刷到 page_lsn，
    // 若该 LSN 处没有日志记录，flush 将永久等待。
    std::vector<Lsn> lsns;
    Lsn prev = kNullLsn;
    for (int i = 0; i < 6; ++i) {
        auto r = wal.append(RecordType::UPDATE, 1, prev, body_of("u"));
        CHECK(r.ok());
        prev = r.value();
        lsns.push_back(prev);
    }
    CHECK(wal.flush(prev).ok());

    auto store = std::unique_ptr<MemStore>(new MemStore());
    BufferPool pool(std::move(store), BufferPoolOptions{2});

    auto a = pool.fetch_page(1);
    auto b = pool.fetch_page(2);
    CHECK(a.ok() && b.ok());
    CHECK(pool.size() == 2);
    CHECK(pool.mark_dirty(1, lsns[0]).ok());   // 页 1 变脏

    // 页 2 虽然干净，但被 fetch_page pin 住了 —— 不可驱逐。
    // 这正是设计意图：驱逐被 pin 的页等于破坏调用方持有的指针。
    auto c = pool.fetch_page(3);
    CHECK_MSG(!c.ok(), "唯一的候选（页 2）被 pin 住，fetch 必须失败");

    // 解除页 2 的 pin 后才能驱逐
    CHECK(pool.unpin_page(2).ok());
    auto c2 = pool.fetch_page(3);
    CHECK_MSG(c2.ok(), "解除 pin 后应能驱逐页 2");
    CHECK_MSG(pool.size() == 2, "容量应保持 2");
    CHECK_MSG(pool.dirty_count() == 1, "脏页不应被驱逐");

    // 现在页 1(pin,dirty) 与页 3(pin,clean)。再取页 4：页 3 被 pin，
    // 页 1 是脏的 → 两者都不可驱逐。
    CHECK(pool.mark_dirty(3, lsns[1]).ok());
    auto d = pool.fetch_page(4);
    CHECK_MSG(!d.ok(), "两帧全脏且全 pin 时 fetch 必须失败，不得驱逐脏页");
    CHECK_MSG(pool.dirty_count() == 2, "两个脏页都应保留");

    // 刷盘后可驱逐
    const auto fr = pool.flush_dirty(wal);
    CHECK(fr.ok());
    CHECK(pool.dirty_count() == 0);
    CHECK(pool.unpin_page(3).ok());
    CHECK(pool.unpin_page(1).ok());
    auto e = pool.fetch_page(4);
    CHECK_MSG(e.ok(), "刷盘并解除 pin 后应能取到新帧");
}

// B5: recLSN 捕获时机 —— 必须在第一次变脏时，不是刷盘前
void test_rec_lsn_captured_on_first_dirty(const std::string& base) {
    const std::string wal_dir = base + "/reclsn";
    std::filesystem::remove_all(wal_dir);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto store = std::unique_ptr<MemStore>(new MemStore());
    BufferPool pool(std::move(store), BufferPoolOptions{8});

    // 必须先写足量 WAL：mark_dirty 的 lsn 会成为 page_lsn，而
    // flush_dirty 会把 WAL 刷到那里。引用不存在的 LSN 会永久等待。
    std::vector<Lsn> lsns;
    Lsn prev = kNullLsn;
    for (int i = 0; i < 6; ++i) {
        auto r = wal.append(RecordType::UPDATE, 1, prev, body_of("u"));
        CHECK(r.ok());
        prev = r.value();
        lsns.push_back(prev);
    }
    CHECK(wal.flush(prev).ok());

    // 第一次更新 LSN=lsns[0]
    auto p = pool.fetch_page(7);
    CHECK(p.ok());
    CHECK(pool.mark_dirty(7, lsns[0]).ok());
    // 第二次更新 LSN=lsns[4] —— recLSN 必须仍是第一次的值
    CHECK(pool.mark_dirty(7, lsns[4]).ok());
    CHECK_MSG(p.value()->rec_lsn == lsns[0],
              ("recLSN 应为首次变脏时的 LSN " +
               std::to_string(lsns[0]) + "，实际 " +
               std::to_string(p.value()->rec_lsn)).c_str());
    CHECK_MSG(p.value()->page_lsn == lsns[4], "page_lsn 应为最大 LSN");

    const auto fr = pool.flush_dirty(wal);
    CHECK(fr.ok());
    CHECK_MSG(fr.value().rec_lsns.count(7) == 1, "应上报页 7");
    CHECK_MSG(fr.value().rec_lsns.at(7) == lsns[0],
              "DPT 中的 recLSN 应为首次变脏时的 LSN");
}

// B6: 页内容跨池持久化 —— 重新建池后能读回
void test_page_persistence(const std::string& base) {
    const std::string wal_dir = base + "/persist_wal";
    const std::string data_path = base + "/pages.dat";
    std::filesystem::remove_all(wal_dir);
    std::filesystem::remove(data_path);

    {
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(new FilePageStore(data_path)),
                        BufferPoolOptions{8});
        auto r = wal.append(RecordType::UPDATE, 1, kNullLsn, body_of("x"));
        CHECK(r.ok());
        auto p = pool.fetch_page(5);
        CHECK(p.ok());
        put_text(pool, 5, 0, "persisted-content", r.value());
        const auto fr = pool.flush_dirty(wal);
        CHECK(fr.ok());
    }
    {
        // 新池从文件读回
        WalEngine wal({wal_dir});
        CHECK(wal.open().ok());
        BufferPool pool(std::unique_ptr<PageStore>(new FilePageStore(data_path)),
                        BufferPoolOptions{8});
        auto p = pool.fetch_page(5);
        CHECK(p.ok());
        CHECK_MSG(get_text(p.value()->data, 0, 17) == "persisted-content",
                  "重开池后应能读回页内容");
        // 读回的页应是干净的，且 page_lsn 为 0（page_lsn 不持久化，
        // 崩溃后由 Redo 重建）
        CHECK_MSG(p.value()->dirty == false, "读回的页应为干净");
    }
    std::filesystem::remove(data_path);
}

// B7: FilePageStore 的尾部短读（新页）不应报错
// 注意：必须先让 FilePageStore 析构再 remove —— Windows 上带打开句柄的
// 文件无法删除，无 error_code 的 fs::remove 会抛异常。
void test_new_page_read(const std::string& base) {
    const std::string data_path = base + "/newpage.dat";
    std::error_code ec;
    std::filesystem::remove(data_path, ec);
    {
        FilePageStore store(data_path);
        CHECK(store.path() == data_path);
        // 读一个远超文件末尾的页 → 应返回零页而非错误
        std::vector<std::byte> out;
        CHECK(store.read(9999, out).ok());
        CHECK_MSG(out.size() == kPageSize, "应返回整页零缓冲");
        bool all_zero = true;
        for (auto b : out) {
            if (b != std::byte{0}) { all_zero = false; break; }
        }
        CHECK_MSG(all_zero, "新页应全零");
    }
    std::filesystem::remove(data_path, ec);
}


// B11: peek_bytes —— 只读快照，不标脏、不改 page_lsn（roadmap 1.4a 的地基）
//
// Undo 前置校验靠它回答「这一页此刻是什么」。它必须**没有副作用**：
// 若顺手标脏，一条只读校验就会让页变脏，进而触发 flush_dirty 写盘、
// 污染 DPT，把「检测」变成「制造写放大」。
void test_peek_bytes_is_read_only(const std::string& base) {
    const std::string wal_dir = base + "/peek_wal";
    std::error_code ec;
    std::filesystem::remove_all(wal_dir, ec);
    WalEngine wal({wal_dir});
    CHECK(wal.open().ok());

    auto store = std::unique_ptr<MemStore>(new MemStore());
    BufferPool pool(std::move(store), BufferPoolOptions{8});

    // 页的 page_lsn 必须是「存在的 LSN」：flush_dirty 会把 WAL 刷到那里。
    const auto u = wal.append(RecordType::UPDATE, 1, kNullLsn, body_of("u"));
    CHECK(u.ok());
    CHECK(wal.flush(u.value()).ok());
    put_text(pool, 1, 0, "ABCD", u.value());
    CHECK_MSG(pool.dirty_count() == 1, "前提：apply_bytes 之后页是脏的");
    CHECK(pool.flush_dirty(wal).ok());
    CHECK_MSG(pool.dirty_count() == 0, "前提：刷盘之后页是干净的");

    const Result<Lsn> lsn_before = pool.page_lsn(1);
    CHECK(lsn_before.ok());

    const Result<std::vector<std::byte>> cur = pool.peek_bytes(1, 0, 4);
    CHECK_MSG(cur.ok(), ("peek_bytes 应成功: " + (cur.ok() ? "" : cur.error())).c_str());
    if (cur.ok()) {
        CHECK_MSG(get_text(cur.value(), 0, 4) == "ABCD", "应读回页内当前字节");
    }
    CHECK_MSG(pool.dirty_count() == 0, "peek 不得把页标脏");
    const Result<Lsn> lsn_after = pool.page_lsn(1);
    CHECK_MSG(lsn_after.ok() && lsn_after.value() == lsn_before.value(),
              "peek 不得改 page_lsn");

    // 越界与空区间必须显式报错（调用方用法错误，不是「读到零」）
    CHECK_MSG(!pool.peek_bytes(1, kPageSize - 1, 4).ok(), "跨页尾必须报错");
    CHECK_MSG(!pool.peek_bytes(1, 0, 0).ok(), "空区间必须报错");

    // 未载入过的页：peek 会按需载入，新页读出来是全零，且仍然是干净的
    const Result<std::vector<std::byte>> fresh_page = pool.peek_bytes(77, 0, 4);
    CHECK_MSG(fresh_page.ok(), "未载入过的页应能按需载入后读到");
    if (fresh_page.ok()) {
        CHECK_MSG(get_text(fresh_page.value(), 0, 4) == std::string(4, '\0'),
                  "从未写过的页应是零页");
    }
    CHECK_MSG(pool.dirty_count() == 0, "载入新页做 peek 不得产生脏页");
}

// B8: 页内容跨重开持久（FilePageStore 槽位布局的端到端 sanity）
void test_page_content_persisted_across_reopen(const std::string& base) {
    const std::string data_path = base + "/lsn_persist.dat";
    std::error_code ec;
    std::filesystem::remove(data_path, ec);
    {
        FilePageStore store(data_path);
        std::vector<std::byte> img(kPageSize, std::byte{0});
        std::memcpy(img.data(), "marker", 6);
        CHECK(store.write(7, img).ok());
        CHECK(store.sync().ok());
    }
    {
        FilePageStore store(data_path);   // 重新打开（模拟重启）
        std::vector<std::byte> out;
        CHECK(store.read(7, out).ok());
        CHECK_MSG(out.size() == kPageSize, "应返回整页");
        CHECK_MSG(std::memcmp(out.data(), "marker", 6) == 0,
                  "页内容必须原样读回（尾块被剥掉）");
        // 未写过的页仍然是「新页」语义
        std::vector<std::byte> fresh;
        CHECK(store.read(8, fresh).ok());
        bool all_zero = true;
        for (auto b : fresh) {
            if (b != std::byte{0}) { all_zero = false; break; }
        }
        CHECK_MSG(all_zero, "未写页应全零");
    }
    std::filesystem::remove(data_path, ec);
}

// B9: 撕裂页 / 位翻转必须显式报错，不得静默补零（L8 回归）
//
// 旧实现短读补零：崩溃在 4KB 页写中途会得到「半新半旧」的页且无任何
// 告警——已提交数据从此不可见。现在页尾块带 CRC，损坏的槽位读取即报错。
void test_corrupt_page_detected(const std::string& base) {
    const std::string data_path = base + "/corrupt.dat";
    const std::string dir = base;
    std::error_code ec;
    std::filesystem::remove(data_path, ec);

    {
        FilePageStore store(data_path);
        std::vector<std::byte> img(kPageSize, std::byte{0});
        std::memcpy(img.data(), "payload", 7);
        CHECK(store.write(3, img).ok());
        CHECK(store.sync().ok());
    }
    // 在页数据中间翻转一个字节（模拟撕裂写 / 位翻转）
    {
        std::fstream f(data_path, std::ios::binary | std::ios::in |
                                      std::ios::out);
        CHECK(f.is_open());
        f.seekp(static_cast<std::streamoff>(kPageDataBase) +
                static_cast<std::streamoff>(3) *
                    static_cast<std::streamoff>(kPageSlotSize) + 100);
        char c = 0;
        f.get(c);
        f.seekp(-1, std::ios::cur);
        f.put(static_cast<char>(c ^ 0xFF));
        CHECK(f.good());
    }
    {
        FilePageStore store(data_path);
        std::vector<std::byte> out;
        const Status st = store.read(3, out);
        CHECK_MSG(!st.ok(), "校验不过的页必须报错，不得静默补零");
        CHECK_MSG(st.ok() || st.error().find("corrupt") != std::string::npos,
                  "错误信息应指明页损坏");
        // 其余页不受影响
        std::vector<std::byte> other;
        CHECK(store.read(9, other).ok());
        CHECK_MSG(other.size() == kPageSize, "未写页仍应可读（新页语义）");
    }
    std::filesystem::remove(data_path, ec);
}

// B10: doublewrite 修复路径——「staging 已落盘、原位写撕裂、消费标记未推进」
//
// 这是 §12.6 协议要挡的那个断电现场。手工摆出来而不是靠注入，是为了让断言
// 精确到字节：撕裂后的原位槽必须**由 staging 镜像修复**，而不是报错、
// 更不是补零。
void test_doublewrite_repair(const std::string& base) {
    const std::string data_path = base + "/dwb.dat";
    std::error_code ec;
    std::filesystem::remove(data_path, ec);

    std::vector<std::byte> before(kPageSize, std::byte{0});
    std::vector<std::byte> after(kPageSize, std::byte{0});
    std::memcpy(before.data(), "BEFORE", 6);
    std::memcpy(after.data(), "AFTER", 5);

    // 一次干净写入：gen=1，原位页 + 消费标记都落盘
    {
        FilePageStore store(data_path);
        CHECK(store.write(4, before).ok());
        CHECK(store.sync().ok());
        CHECK_MSG(store.repaired_pages() == 0, "干净路径不应有修复");
    }

    // 摆现场：staging 槽 0 写 gen=2 的完整镜像；原位槽只留前 100 字节垃圾
    // （尾块因此失效）；消费标记仍是 gen=1。
    {
        std::fstream f(data_path,
                       std::ios::binary | std::ios::in | std::ios::out);
        CHECK(f.is_open());

        DwbSlotTrailer tr;
        tr.magic = kDwbSlotMagic;
        tr.crc32c = crc32c_extend(0xFFFFFFFFu, after.data(), after.size()) ^
                    0xFFFFFFFFu;
        tr.page_id = 4;
        tr.reserved0 = 0;
        tr.reserved1 = 0;
        std::vector<std::byte> slot(kDwbSlotSize);
        std::memcpy(slot.data(), after.data(), kPageSize);
        std::memcpy(slot.data() + kPageSize, &tr, sizeof(tr));
        f.seekp(static_cast<std::streamoff>(kPageDwbBase));
        f.write(reinterpret_cast<const char*>(slot.data()),
                static_cast<std::streamsize>(slot.size()));

        std::vector<char> junk(100, static_cast<char>(0x7f));
        f.seekp(static_cast<std::streamoff>(kPageDataBase) +
                static_cast<std::streamoff>(4) *
                    static_cast<std::streamoff>(kPageSlotSize));
        f.write(junk.data(), static_cast<std::streamsize>(junk.size()));
        CHECK(f.good());
    }

    {
        // 修复发生在**打开页文件时**（sweep），早于任何 read / redo：
        // 破裂只可能由断电产生，而断电必然终结进程。
        FilePageStore store(data_path);
        CHECK_MSG(store.repaired_pages() == 1, "打开时应修好 1 页");
        std::vector<std::byte> out;
        const Status st = store.read(4, out);
        CHECK_MSG(st.ok(), st.ok() ? "" : st.error().c_str());
        CHECK_MSG(std::memcmp(out.data(), "AFTER", 5) == 0,
                  "撕裂页必须由 staging 镜像修复");
    }

    // 修复必须落到原位页本身：把整个 staging 区抹成零后再读，仍应是
    // AFTER。若修复只停留在内存，这一步会退回到「读不出来」。
    {
        std::fstream f(data_path,
                       std::ios::binary | std::ios::in | std::ios::out);
        CHECK(f.is_open());
        std::vector<char> zeros(
            static_cast<size_t>(kDwbSlots) * kDwbSlotSize, 0);
        f.seekp(static_cast<std::streamoff>(kPageDwbBase));
        f.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
        CHECK(f.good());
    }
    {
        FilePageStore store(data_path);
        std::vector<std::byte> out;
        const Status st = store.read(4, out);
        CHECK_MSG(st.ok(), "修复后的原位页必须自足（staging 抹掉也能读）");
        CHECK_MSG(std::memcmp(out.data(), "AFTER", 5) == 0,
                  "修复后的内容必须是新的那一版");
    }

    std::filesystem::remove(data_path, ec);
}

}  // namespace

int main() {
    const std::string base = "buffer_pool_data";
    std::filesystem::create_directories(base);

    struct Case {
        const char* name;
        void (*fn)(const std::string&);
    };
    const Case cases[] = {
        {"basic_with_wal", test_basic_with_wal},
        {"wal_before_page", test_wal_before_page},
        {"no_page_write_when_wal_cannot_sync",
         test_no_page_write_when_wal_cannot_sync},
        {"flush_dirty_rejects_future_page_lsn",
         test_flush_dirty_rejects_future_page_lsn},
        {"capacity_exhaustion", test_capacity_exhaustion},
        {"rec_lsn_captured_on_first_dirty",
         test_rec_lsn_captured_on_first_dirty},
        {"page_persistence", test_page_persistence},
        {"unopened_engine_accessors", test_unopened_engine_accessors},
        {"new_page_read", test_new_page_read},
        {"page_content_persisted_across_reopen",
         test_page_content_persisted_across_reopen},
        {"corrupt_page_detected", test_corrupt_page_detected},
        {"doublewrite_repair", test_doublewrite_repair},
        {"peek_bytes_read_only", test_peek_bytes_is_read_only},
    };
    for (const Case& c : cases) {
        std::printf("  %-36s ", c.name);
        std::fflush(stdout);
        const int before = failures;
        c.fn(base);
        std::printf("%s\n", failures == before ? "ok" : "FAILED");
        std::fflush(stdout);
    }

    std::filesystem::remove_all(base);

    if (failures == 0) {
        std::printf("BUFFER POOL TESTS OK\n");
        return 0;
    }
    std::printf("BUFFER POOL TESTS FAILED: %d checks\n", failures);
    return 1;
}