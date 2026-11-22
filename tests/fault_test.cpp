// fault_test.cpp —— 基于 FAULT_POINT 的崩溃恢复测试（需 ENABLE_FAULT_INJECTOR=ON）
// 逐个崩溃点注入，验证恢复后的行为符合 WAL 规则。
#include <atomic>
#include <chrono>
#include <thread>
#include <memory>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "wal/format.h"
#include "wal/wal_engine.h"

#include "intentional_leak.h"

#ifdef FAULT_INJECTOR
#include "wal/fault_injector.h"
#endif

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

std::vector<std::byte> make_body(const std::string& s) {
    std::vector<std::byte> b(s.size());
    if (!s.empty()) std::memcpy(b.data(), s.data(), s.size());
    return b;
}

std::string seg_path(const std::string& dir) {
    return dir + "/0000000000000000.wal";
}

std::vector<Lsn> lsns_in_file(const std::string& path) {
    std::vector<Lsn> out;
    std::ifstream f(path, std::ios::binary);
    if (!f) return out;
    f.seekg(0, std::ios::end);
    const std::streamoff size = f.tellg();
    std::vector<char> buf(static_cast<size_t>(size));
    f.seekg(0);
    f.read(buf.data(), size);
    uint64_t off = sizeof(SegmentHeader);
    while (off + sizeof(WalRecordHeader) <= static_cast<uint64_t>(size)) {
        WalRecordHeader rh;
        std::memcpy(&rh, buf.data() + off, sizeof(rh));
        if (rh.magic != kRecordMagic) break;
        const uint64_t total = sizeof(WalRecordHeader) + rh.length;
        if (off + total > static_cast<uint64_t>(size)) break;
        out.push_back(rh.lsn);
        off += total;
    }
    return out;
}

// 写入 N 条已提交事务，途中在指定崩溃点注入；捕获异常模拟崩溃
// 返回实际已 flush 成功的最大 commit LSN（0 = 无）
Lsn write_with_fault(const std::string& dir, const char* fault_point,
                     int txns, Lsn* armed_out) {
#ifdef FAULT_INJECTOR
    FaultInjector::arm(fault_point);
    if (armed_out) *armed_out = 1;
#else
    (void)fault_point;
    if (armed_out) *armed_out = 0;
#endif
    WalEngine e({dir});
    Lsn durable = 0;
    try {
        if (!e.open().ok()) return 0;
        Lsn prev = kNullLsn;
        for (int i = 0; i < txns; ++i) {
            auto b = e.append(RecordType::UPDATE, 1, prev,
                              make_body("t" + std::to_string(i)));
            if (!b.ok()) break;
            prev = b.value();
            auto c = e.append(RecordType::COMMIT, 1, prev, {});
            if (!c.ok()) break;
            if (e.flush(c.value()).ok()) durable = c.value();
        }
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "  (injected: %s)\n", ex.what());
    }
    return durable;
}

// 场景 1：写段文件之前崩溃 → 所有事务都应回滚（无任何记录落盘）
void test_crash_before_write(const std::string& base) {
    const std::string dir = base + "/before_write";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    Lsn armed = 0;
    const Lsn durable = write_with_fault(dir, "wal_before_write", 5, &armed);
#ifdef FAULT_INJECTOR
    CHECK_MSG(armed == 1, "FAULT_POINT 应已布防");
    // 该点在第一次 append 就触发，故不应有任何 flush 成功
    CHECK_MSG(durable == 0, "崩溃前不应有事务提交成功");
#endif
    const auto lsns = lsns_in_file(seg_path(dir));
    CHECK_MSG(lsns.empty(), "wal_before_write 崩溃后不应有完整记录");
}

// 场景 2：写入后 fsync 前崩溃 → 记录可能在页缓存但未持久化；
//         恢复时 torn 尾部应被截断，且不得出现半条记录
void test_crash_before_fsync(const std::string& base) {
    const std::string dir = base + "/before_fsync";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    Lsn armed = 0;
    write_with_fault(dir, "wal_after_write_before_fsync", 5, &armed);

    // 恢复：必须能正常打开（尾部被截断），且记录数与文件实际完整记录数一致
    WalEngine e({dir});
    const Status st = e.open();
    CHECK_MSG(st.ok(), ("崩溃后应能恢复打开: " + st.error()).c_str());
    if (st.ok()) {
        const auto r = e.scan(1, kMaxLsn);
        CHECK(r.ok());
        // 扫描结果中的每条记录都应通过 CRC（scan 已保证），此处校验数量一致
        const auto lsns = lsns_in_file(seg_path(dir));
        CHECK_MSG(r.value().size() == lsns.size(),
                  ("scan 数量 " + std::to_string(r.value().size()) +
                   " 应等于文件中完整记录数 " + std::to_string(lsns.size()))
                      .c_str());
    }
}

// 场景 3：fsync 之后崩溃 → 已提交事务必须仍在（不得丢失）
void test_crash_after_fsync(const std::string& base) {
    const std::string dir = base + "/after_fsync";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    Lsn armed = 0;
    const Lsn durable = write_with_fault(dir, "wal_after_fsync", 5, &armed);

    const auto lsns = lsns_in_file(seg_path(dir));
#ifdef FAULT_INJECTOR
    CHECK_MSG(armed == 1, "FAULT_POINT 应已布防");
    if (durable > 0) {
        // flush 返回 OK 的记录必须真实落盘（WAL 规则核心）
        const bool present =
            std::find(lsns.begin(), lsns.end(), durable) != lsns.end();
        CHECK_MSG(present,
                  ("flush 返回 OK 的 commit lsn " + std::to_string(durable) +
                   " 必须已落盘").c_str());
    }
#endif
    CHECK_MSG(!lsns.empty(), "fsync 后崩溃应有记录落盘");
}

// 场景 4：open 恢复截断前崩溃 → 再次恢复仍应一致（幂等）
void test_crash_during_recovery(const std::string& base) {
    const std::string dir = base + "/during_recovery";
    std::filesystem::remove_all(dir);
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        Lsn prev = kNullLsn;
        for (int i = 0; i < 5; ++i) {
            auto b = e.append(RecordType::UPDATE, 1, prev, make_body("d"));
            CHECK(b.ok());
            prev = b.value();
        }
        CHECK(e.flush(prev).ok());
    }

    Lsn armed = 0;
#ifdef FAULT_INJECTOR
    FaultInjector::arm("wal_open_before_truncate_tail");
    armed = 1;
#endif
    try {
        WalEngine e({dir});
        e.open();
    } catch (const std::exception&) {
    }
    if (armed) {
        // 再次恢复必须成功且结果稳定
        WalEngine e({dir});
        const Status st = e.open();
        CHECK_MSG(st.ok(), ("恢复期崩溃后再次恢复应成功: " + st.error()).c_str());
    }
}

// 段滚动过程中的崩溃注入
//
// 此前所有崩溃点都在「单段内」的写路径上，段滚动整条路径没有注入点。而滚动
// 是 WAL 里最容易出「半成品状态」的流程：它要按顺序做
// 建新段文件 → 给旧段补清单 → 写新段头 → fsync 段头，
// 崩在任何一步之间都会在磁盘上留下一个**合法但未完成**的组合。
//
// 三个注入点分别落在三个边界上，逐个验证：
//   1. 新段文件已建、段头未写        → 留下比段头还短的文件
//   2. 旧段清单已追加、段头未写      → 清单与目录一致，但最新段是空的
//   3. 段头已写、未 fsync            → 文件可能短于段头，也可能刚好完整
//
// 判据（对每个注入点都必须成立）：
//   · 崩溃后 `open()` 必须成功 —— 滚动是低频事件，崩溃最容易聚集在这里，
//     把正常中间态判成损坏就等于让 WAL 永久锁死
//   · 崩溃前已 flush 的记录必须一条不少、字节不变
//   · 存活的 LSN 必须是从 1 起的**连续一段**（尾部允许丢，不能有内部空洞）
//   · 必须能继续追加，flush 不得挂起，且新 LSN 不与任何存活记录撞号
//   · 最新段的**段头必须仍是合法段头** —— 直接钉住「roll_to_locked 必须
//     重建段头」。少了重建，write_off_ 停在 0，第一条新记录会写进段头位置
//     把它覆盖，下次 open() 就把这个段判为损坏。

struct FlushOutcome {
    bool done{false};
    bool ok{false};
    std::string error;
};

// 有界等待 flush 完成。返回 done=false 表示它**挂住了**。
//
// 为什么必须有：段头未被重建时，写线程的 segments_.append() 会失败（对
// 0 字节文件 pread 段头失败），那条记录被吞掉，durable_lsn 永远到不了它，
// flush() 于是永久等待。挂起在 CI 上只表现为「job 超时」，看不到失败原因。
//
// **正常路径必须 join，不能只 detach。** 只等一个标志位是不够的：detach 之后
// 那个线程可能还没真正退出，而它持有 `WalEngine&`。此时若调用方销毁引擎
// （unique_ptr 出作用域），线程随后收尾时就会访问已释放的引擎 —— 症状是
// 「崩在毫不相干的地方、且时机飘忽」，极难定位（本轮实测：崩在下一阶段，
// 连本阶段的调试打印都已全部输出之后）。
//
// 超时路径不能 join（那正是要避免的卡死），只能 detach；好在紧接着就
// bail_on_hang() 结束进程，不会有人再去销毁引擎。
FlushOutcome bounded_flush(WalEngine& e, Lsn lsn, int timeout_ms) {
    FlushOutcome out;
    std::atomic<bool> finished{false};
    std::thread th([&e, lsn, &out, &finished]() {
        const Status st = e.flush(lsn);
        out.ok = st.ok();
        out.error = st.error();
        finished.store(true, std::memory_order_release);
    });
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (finished.load(std::memory_order_acquire)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (finished.load(std::memory_order_acquire)) {
        out.done = true;
        th.join();          // 正常路径：确保线程已退出，引擎才可被销毁
    } else {
        th.detach();        // 挂起：只能 detach，紧接着就终止进程
    }
    return out;
}

// 挂起后必须**立即终止本进程**，不能只是泄漏引擎再返回。
//
// 两条路都试过：
//   · 泄漏引擎再返回 → 进程退出时那个仍卡在等待里的 detached 线程还在跑，
//     CRT 的退出路径与它并发使用内部状态 → `0xC0000409`，而且 stdout 缓冲区
//     的内容全部丢失，失败信息一条都看不到。
//   · 正常返回让引擎析构 → `~FlushCoordinator` 走 `stop_and_join()`，而写线程
//     永远等不到 `durable_lsn` 前进 ⇒ 整个进程卡死。
//
// 所以：先把失败信息打到 stderr 并 flush，再 `_Exit(1)`。CHECK_MSG 写的是
// stderr（无缓冲），所以信息一定送得出去；跳过静态析构也就避开了与那个卡住
// 的线程并发退出。代价是本进程剩余用例不再跑 —— 引擎一旦卡死，本来也跑不动了。
[[noreturn]] void bail_on_hang(const char* what) {
    std::fprintf(stderr, "ABORTING: %s\n", what);
    std::fflush(stderr);
    std::fflush(stdout);
    std::_Exit(1);
}

void test_crash_during_segment_roll(const std::string& base,
                                    const char* point) {
    const std::string dir = base + "/roll_" + point;
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    // 每条记录的 body 里放自己的序号，验证「字节不变」而不只是「条数不变」
    auto body_of = [](int i) {
        return make_body("rec" + std::to_string(i) + std::string(30, '.'));
    };

    // ---- 阶段 1：正常写若干条并全部 flush，记录应有的完整 LSN 集合
    std::vector<Lsn> expected;
    {
        WalOptions o;
        o.dir = dir;
        o.segment_capacity = 8 * 1024;   // 小段，保证后续会滚动
        WalEngine e(o);
        CHECK(e.open().ok());
        Lsn prev = kNullLsn;
        for (int i = 0; i < 12; ++i) {
            auto r = e.append(RecordType::UPDATE, 1, prev, body_of(i));
            CHECK(r.ok());
            if (!r.ok()) break;
            prev = r.value();
            expected.push_back(prev);
        }
        CHECK_MSG(e.flush(prev).ok(), "阶段 1 应能全部持久化");
    }
    CHECK_MSG(expected.size() == 12, "阶段 1 应写入 12 条");
    if (expected.empty()) return;

    WalOptions o;
    o.dir = dir;
    o.segment_capacity = 8 * 1024;

    // ---- 阶段 2：武装注入点，继续写直到触发段滚动
    //
    // 注入点位于 `roll_to_locked`，而段滚动发生在**写线程**里。写线程自己捕获
    // FaultTriggered 并转成 flush 错误（见 FlushCoordinator 的 catch），所以异常
    // **不会**传播到这里的 try。因此改用「注入点是否已被消费」来判定触发：
    // `trigger_if_set` 命中后会自我解除武装。
    bool triggered = false;
    bool hung = false;
    //
    // 引擎用 unique_ptr 持有：一旦检测到 flush 挂起，就要**故意泄漏**它。
    // 挂起时写线程正卡在一个已经被吞掉的 LSN 上，析构会走 `stop_and_join()`，
    // 而那个线程永远等不到 `durable_lsn` 前进 —— 于是连「报告失败」这一步
    // 都会变成整个测试进程卡死。泄漏是这里唯一能让失败信息真正打出来的办法。
    {
        auto engine = std::unique_ptr<WalEngine>(new WalEngine(o));
        WalEngine& e = *engine;
#ifdef FAULT_INJECTOR
        FaultInjector::arm(point);
#endif
        try {
            const Status st = e.open();
            CHECK_MSG(st.ok(), ("阶段 2 应能打开: " + st.error()).c_str());
            if (!st.ok()) {
                WAL_TEST_ALLOW_LEAK(engine.get());
                engine.release();
                return;
            }
            Lsn prev = expected.back();
            for (int i = 100; i < 600; ++i) {
                auto r = e.append(RecordType::UPDATE, 1, prev, body_of(i));
                if (!r.ok()) break;
                prev = r.value();
                // 写线程捕获注入异常、或段头缺失导致 append 失败时，这条
                // 记录会被吞掉，durable_lsn 永远到不了 —— flush 会**永久
                // 挂起**。所以这里也必须有界：是否触发改由 is_armed() 判定，
                // 不依赖 flush 的返回值。
                const FlushOutcome fo = bounded_flush(e, prev, 5000);
                if (!fo.done) {
                    hung = true;
                    break;
                }
                if (!fo.ok) break;
            }
        } catch (const std::exception&) {
            // 若注入点落在调用线程（如 open 期间的 roll_to_locked）也会走到这
        }
#ifdef FAULT_INJECTOR
        triggered = !FaultInjector::is_armed(point);
#endif
        if (hung) {
            CHECK_MSG(false,
                      "阶段 2 的 flush 挂住了：写线程没能落盘某条记录。"
                      "段头未被重建时 append 会在读段头处失败，记录被吞掉，"
                      "durable_lsn 便永远到不了");
#ifdef FAULT_INJECTOR
            FaultInjector::disarm_all();
#endif
            bail_on_hang("段滚动崩溃后写线程卡住（段头未重建?）");
        }
    }

#ifdef FAULT_INJECTOR
    CHECK_MSG(triggered,
              ("注入点 " + std::string(point) +
               " 应被触发：滚动路径上没有这个注入点，或写了 500 条仍未触发滚动")
                  .c_str());
    if (!triggered) {
        std::filesystem::remove_all(dir);
        return;
    }
    FaultInjector::disarm_all();
#else
    (void)triggered;
    // 非注入构建：本用例无事可做，直接返回（不判失败）
    std::filesystem::remove_all(dir);
    return;
#endif

    // ---- 阶段 3：崩溃后必须能重新打开，且已 flush 的记录完好
    WalOptions o3;   // 阶段 3 用默认段容量：与阶段 1/2 写入时的容量无关
    o3.dir = dir;
    auto engine3 = std::unique_ptr<WalEngine>(new WalEngine(o3));
    {
        WalEngine& e = *engine3;
        const Status st = e.open();
        CHECK_MSG(st.ok(),
                  ("滚动中途崩溃后 open() 必须成功（这是滚动的正常中间态，"
                   "不是损坏）: " + st.error()).c_str());
        if (!st.ok()) return;

        const auto r = e.scan(1, kMaxLsn);
        CHECK_MSG(r.ok(), ("扫描必须成功: " + r.error()).c_str());
if (r.ok()) {
            // 存活的 LSN 必须是从 1 开始的**连续一段**（尾部允许丢，
            // 中间出现空洞才是危险信号）。LSN 由分配器连续发出，所以
            // 「丢了若干尾部记录」是合法的，「中间缺一段」不是。
            for (size_t i2 = 0; i2 < r.value().size(); ++i2) {
                const Lsn got = r.value()[i2].header.lsn;
                if (got != static_cast<Lsn>(i2 + 1)) {
                    CHECK_MSG(false,
                              ("存活 LSN 必须从 1 起连续：第 " +
                               std::to_string(i2) + " 条应是 " +
                               std::to_string(i2 + 1) + "，实际 " +
                               std::to_string(got) +
                               "。尾部丢失合法，中间空洞意味着数据不可信")
                                  .c_str());
                    break;
                }
            }
            CHECK_MSG(r.value().size() >= expected.size(),
                      ("阶段 1 已 flush 的 " + std::to_string(expected.size()) +
                           " 条必须一条不少，实际只剩 " +
                           std::to_string(r.value().size()) + " 条")
                          .c_str());
            // 阶段 1 那 12 条的字节必须逐条不变
            const size_t n = r.value().size() < 12 ? r.value().size() : 12;
            for (size_t i2 = 0; i2 < n; ++i2) {
                const std::vector<std::byte>& got = r.value()[i2].body;
                const std::vector<std::byte> want = body_of(static_cast<int>(i2));
                if (got != want) {
                    CHECK_MSG(false,
                              "已 flush 记录的字节必须不变（第 " +
                                  std::to_string(i2) + " 条）");
                    break;
                }
            }
        }

        // 必须能继续追加，且 LSN 不与任何存活记录撞号
        const Lsn max_alive =
            r.ok() && !r.value().empty() ? r.value().back().header.lsn : kNullLsn;
        auto n2 = e.append(RecordType::UPDATE, 1, kNullLsn, body_of(999));
        CHECK_MSG(n2.ok(), ("崩溃后应能继续追加: " + n2.error()).c_str());
        if (n2.ok()) {
            CHECK_MSG(n2.value() > max_alive,
                      ("新 LSN " + std::to_string(n2.value()) +
                       " 必须大于崩溃前存活的末条 " + std::to_string(max_alive) +
                       "，否则会与已有记录撞号")
                          .c_str());

            // flush 必须用**有界等待**：若段头没被重建，写线程的
            // `segments_.append()` 会失败（对 0 字节文件 pread 段头），
            // 那条记录被吞掉、`durable_lsn` 永远到不了它，`flush()` 于是
            // **永久挂起**。挂起不能当失败信号（CI 只看得到超时 job）。
            const FlushOutcome fo = bounded_flush(e, n2.value(), 5000);

            // ---- 确定性检查：最新段的段头必须仍然是**合法段头**
            //
            // 放在 flush 失败的处理**之前**，因为它给出的信息更接近根因：
            // 段头没被重建时那条记录根本没写出去（append 先在读段头处失败），
            // 文件仍是 0 字节 —— 断言会报「必须至少有段头那么长」，直接点出
            // 「这个段压根没有段头」。若先因 flush 失败而 bail，就只能看到
            // 「write failed at lsn N」，根因要靠推断。
            const auto segs_after = e.segment_list();
            CHECK_MSG(!segs_after.empty(), "应有段目录");
            if (!segs_after.empty()) {
                const uint64_t newest = segs_after.back().seg_no;
                char name[32];
                std::snprintf(name, sizeof(name), "%016llu.wal",
                              static_cast<unsigned long long>(newest));
                const std::string hpath = dir + "/" + name;
                std::ifstream hf(hpath, std::ios::binary);
                SegmentHeader hdr{};
                hf.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
                CHECK_MSG(static_cast<size_t>(hf.gcount()) == sizeof(hdr),
                          ("最新段 " + hpath +
                           " 必须至少有段头那么长。段头没被重建时，崩溃后"
                           "追加的记录写不出去，文件仍是 0 字节；而若 "
                           "write_off_ 停在 0 则会反过来把段头覆盖")
                              .c_str());
                CHECK_MSG(hdr.magic == kSegmentMagic,
                          "最新段的段头 magic 已被覆盖 —— 崩溃后追加的记录"
                          "写进了段头位置，下次 open() 会判为损坏");
                CHECK_MSG(hdr.segment_no == newest,
                          "最新段段头里的 segment_no 与文件名不符");
            }

            if (!fo.done) {
                CHECK_MSG(false,
                          ("flush(" + std::to_string(n2.value()) +
                           ") 挂住了 —— 写线程没能把这条记录落盘。"
                           "段头未被重建时 append 会在读段头处失败，"
                           "记录被吞掉，durable_lsn 便永远到不了")
                              .c_str());
                bail_on_hang("崩溃后追加的记录无法落盘，flush 永久挂起");
            }
            if (!fo.ok) {
                // 写线程已报错并卡住（durable_lsn 再也不会前进）。此时**绝不能**
                // 让引擎析构：`~FlushCoordinator` 的 stop_and_join()` 会等一个
                // 永远等不到的线程，测试进程直接挂死，连失败信息都出不来。
                CHECK_MSG(false,
                          ("崩溃后 flush 应成功: " + fo.error).c_str());
                bail_on_hang("写线程因落盘失败而卡住，引擎不可安全析构");
            }
        }
    }
    // 必须先关掉引擎再删目录：Windows 上删除仍有打开句柄的文件会抛
    // filesystem_error，没人接 → terminate → 0xC0000409。engine3 声明在
    // 块外，所以要显式 reset()（SKILL 规则 81）。
    engine3.reset();
    std::filesystem::remove_all(dir);
}

void test_crash_at_all_roll_points(const std::string& base) {
    test_crash_during_segment_roll(base, "wal_roll_after_new_file_created");
    test_crash_during_segment_roll(base, "wal_roll_after_manifest_append");
    test_crash_during_segment_roll(base, "wal_roll_after_header_before_fsync");
}

}  // namespace

int main() {
#ifndef FAULT_INJECTOR
    // 本文件的全部断言都建立在「FAULT_POINT 会触发」的前提上；无注入构建
    // 里 arm() 是空操作、FAULT_POINT 退化 (void)0，崩溃根本不会发生，
    // 「崩溃后不应有完整记录」之类的断言必然失败。整文件跳过（与
    // powercut_test 的 skip 策略一致）。
    std::printf("FAULT TESTS SKIPPED "
                "(build with -DENABLE_FAULT_INJECTOR=ON for actual coverage)\n");
    return 0;
#else
    std::printf("FAULT_INJECTOR: enabled\n");
    const std::string base = "fault_data";
    std::filesystem::create_directories(base);

    test_crash_before_write(base);
    test_crash_before_fsync(base);
    test_crash_after_fsync(base);
    test_crash_during_recovery(base);
    test_crash_at_all_roll_points(base);

    if (failures == 0) {
        std::printf("FAULT TESTS OK\n");
        return 0;
    }
    std::printf("FAULT TESTS FAILED: %d checks\n", failures);
    return 1;
#endif
}
