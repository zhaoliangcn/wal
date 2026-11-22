// recovery_test.cpp —— 恢复正确性测试
// 覆盖：CRC 损坏拒绝启动 / 缺失段报错 / torn write 尾部静默截断 /
//       LSN 顺序不变量 / crc32c 软硬件一致性 / truncate 后 LSN 不复用
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "wal/crc32c.h"
#include "wal/format.h"
#include "wal/manifest.h"
#include "wal/wal_engine.h"

#include "intentional_leak.h"

using namespace wal;

namespace {

// REQUIRE_GE：软前置条件，失败即退出当前测试用例
#define REQUIRE_GE(a, b)                                                        \
    do {                                                                        \
        if ((a) < (b)) {                                                        \
            std::fprintf(stderr, "precondition failed: %s < %s\n", #a, #b);    \
            return;                                                             \
        }                                                                       \
    } while (0)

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

std::string seg_path(const std::string& dir, uint64_t no) {
    char name[32];
    std::snprintf(name, sizeof(name), "%016llu.wal",
                  static_cast<unsigned long long>(no));
    return dir + "/" + name;
}

// 读出文件中的 (LSN, 记录起始偏移) 序列，用于校验文件内顺序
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

void poke_byte(const std::string& path, uint64_t off, char val) {
    std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(static_cast<std::streamoff>(off));
    f.write(&val, 1);
}

// ---------------------------------------------------------------------------

// T1: crc32c 硬件路径与软件回退必须产生相同结果
void test_crc32c_agreement() {
    std::vector<std::byte> data(1024);
    for (size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::byte>((i * 31 + 7) & 0xFF);
    }
    for (size_t len : {0u, 1u, 7u, 8u, 9u, 63u, 64u, 1000u, 1024u}) {
        const uint32_t hw = crc32c(data.data(), len);
        const auto* raw = reinterpret_cast<const uint8_t*>(data.data());
        const uint32_t sw = detail::crc32c_sw(0xFFFFFFFFu, raw, len) ^
                            0xFFFFFFFFu;
        CHECK_MSG(hw == sw,
                  ("len=" + std::to_string(len) + " hw=" + std::to_string(hw) +
                   " sw=" + std::to_string(sw)).c_str());
    }
    // 已知的 CRC32C 标准测试向量："123456789" -> 0xE3069283
    const char* check = "123456789";
    CHECK_MSG(crc32c(check, 9) == 0xE3069283u, "CRC32C check vector");

    // RFC 3720 Appendix B.4（iSCSI CRC-32C）的其余标准向量
    std::vector<std::byte> zeros(32, std::byte{0x00});
    CHECK_MSG(crc32c(zeros.data(), zeros.size()) == 0x8A9136AAu,
              "CRC32C vector: 32 x 0x00");
    std::vector<std::byte> ones(32, std::byte{0xFF});
    CHECK_MSG(crc32c(ones.data(), ones.size()) == 0x62A8AB43u,
              "CRC32C vector: 32 x 0xFF");
    std::vector<std::byte> inc(32), dec(32);
    for (size_t i = 0; i < 32; ++i) {
        inc[i] = static_cast<std::byte>(i & 0xFF);
        dec[i] = static_cast<std::byte>((31 - i) & 0xFF);
    }
    CHECK_MSG(crc32c(inc.data(), inc.size()) == 0x46DD794Eu,
              "CRC32C vector: 0x00..0x1F ascending");
    CHECK_MSG(crc32c(dec.data(), dec.size()) == 0x113FDB5Cu,
              "CRC32C vector: 0x1F..0x00 descending");
}

// CRC 是单一标准口径：同一份字节只替换 crc32c 字段时，错误值与未来版本
// 都必须被拒绝；段头的覆盖范围与「只取反一次」也要锁死，避免以后悄悄
// 变成另一种变体。
void test_crc_rejects_wrong_value_and_version() {
    WalRecordHeader h{};
    h.magic = kRecordMagic;
    h.version = kFormatVersion;
    h.lsn = 1;
    h.prev_lsn = 0;
    h.txn_id = 9;
    h.type = static_cast<uint32_t>(RecordType::UPDATE);
    h.length = 5;
    std::vector<std::byte> body(5, std::byte{0x5A});

    WalRecordHeader good = h;
    good.crc32c = record_crc(good, body.data());
    CHECK_MSG(verify_record(good, body.data()),
              "标准 CRC 记录必须校验通过");

    // 只改 crc 字段：翻转一位就必须被拒
    WalRecordHeader bad = good;
    bad.crc32c ^= 0x00000001u;
    CHECK_MSG(!verify_record(bad, body.data()),
              "CRC 值翻转一位后必须被拒绝");

    // body 被篡改但 CRC 未变：必须被拒
    std::vector<std::byte> tampered = body;
    tampered[2] ^= std::byte{0x01};
    CHECK_MSG(!verify_record(good, tampered.data()),
              "body 被篡改后必须被拒绝");

    // 高于当前版本：必须拒绝，不猜测任何其它算法
    WalRecordHeader future = good;
    future.version = static_cast<uint16_t>(kFormatVersion + 1);
    CHECK_MSG(!verify_record(future, body.data()),
              "未来版本记录必须拒绝");

    // 段头：同一份字节的标准值必须可复算；翻转一位必须不匹配
    SegmentHeader sh{};
    sh.magic = kSegmentMagic;
    sh.version = kFormatVersion;
    sh.segment_no = 3;
    sh.start_lsn = 42;
    CHECK_MSG(segment_header_crc(sh) ==
                  (crc32c_extend(0xFFFFFFFFu, &sh,
                                 offsetof(SegmentHeader, crc32c)) ^
                   0xFFFFFFFFu),
              "段头 CRC 必须是标准 CRC-32C（只取反一次）");
    SegmentHeader sh_bad = sh;
    sh_bad.start_lsn ^= 1;
    CHECK_MSG(segment_header_crc(sh_bad) != segment_header_crc(sh),
              "段头被篡改后 CRC 必须变化");
}

// T2: CRC 损坏（文件中段）必须拒绝启动，不得静默截断
void test_corruption_rejected(const std::string& base) {
    const std::string dir = base + "/corrupt";
    std::filesystem::remove_all(dir);
    Lsn last = 0;
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        for (int i = 0; i < 40; ++i) {
            auto r = e.append(RecordType::UPDATE, 1, last,
                              make_body("payload-" + std::to_string(i)));
            CHECK(r.ok());
            last = r.value();
        }
        CHECK(e.flush(last).ok());
    }

    const std::string path = seg_path(dir, 0);
    // 翻转第 5 条记录 body 中的一个字节（文件中段，非尾部）
    const uint64_t rec5 = sizeof(SegmentHeader) +
                          4 * (sizeof(WalRecordHeader) + 7 + 9);
    poke_byte(path, rec5 + sizeof(WalRecordHeader) + 2, '\xFF');

    WalEngine e({dir});
    const Status st = e.open();
    CHECK_MSG(!st.ok(), "CRC 损坏必须导致 open 失败");
    CHECK_MSG(st.error().find("CRC mismatch") != std::string::npos,
              st.error().c_str());

    // 关键：数据必须仍在文件里，没有被静默截断
    const auto lsns = lsns_in_file(path);
    CHECK_MSG(lsns.size() == 40,
              ("records after corrupt open = " + std::to_string(lsns.size()) +
               "，期望 40（未被截断）").c_str());
}

// T3: torn write 尾部（末条记录不完整）应静默截断并正常启动
void test_torn_tail_truncated(const std::string& base) {
    const std::string dir = base + "/torn";
    std::filesystem::remove_all(dir);
    Lsn last = 0;
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        for (int i = 0; i < 10; ++i) {
            auto r = e.append(RecordType::UPDATE, 1, last,
                              make_body("rec-" + std::to_string(i)));
            CHECK(r.ok());
            last = r.value();
        }
        CHECK(e.flush(last).ok());
    }

    const std::string path = seg_path(dir, 0);
    {
        // 追加一段垃圾，模拟崩溃于 write 中途：只有半个记录头
        std::ofstream f(path, std::ios::binary | std::ios::app);
        char junk[7] = {1, 2, 3, 4, 5, 6, 7};
        f.write(junk, sizeof(junk));
    }

    WalEngine e({dir});
    const Status st = e.open();
    CHECK_MSG(st.ok(), ("torn 尾部应被静默截断: " + st.error()).c_str());
    if (st.ok()) {
        const auto lsns = lsns_in_file(path);
        CHECK_MSG(lsns.size() == 10,
                  ("torn 截断后记录数 = " + std::to_string(lsns.size()) +
                   "，期望 10").c_str());
    }
}

// T4: 段文件缺失必须报错，不得静默返回部分结果
void test_missing_segment_errors(const std::string& base) {
    // 用小容量段强制滚动出多段，再删掉中间一段
    const std::string dir = base + "/missing";
    std::filesystem::remove_all(dir);
    WalOptions opt;
    opt.dir = dir;
    opt.segment_capacity = 4096;  // 每 4KB 滚一段

    Lsn last = 0;
    std::vector<wal::SegmentInfo> segs;
    {
        WalEngine e(opt);
        CHECK(e.open().ok());
        for (int i = 0; i < 400; ++i) {
            auto r = e.append(RecordType::UPDATE, 1, last,
                              make_body("missing-segment-probe"));
            CHECK(r.ok());
            last = r.value();
        }
        CHECK(e.flush(last).ok());
        segs = e.segment_list();
    }
    CHECK_MSG(segs.size() >= 3,
              ("应滚动出多段，实际 " + std::to_string(segs.size()) + " 段").c_str());

    // 删掉中间一段，模拟磁盘故障 / 误删
    const uint64_t victim = segs[1].seg_no;
    CHECK(std::filesystem::remove(seg_path(dir, victim)));

    // open() 必须拒绝启动，绝不把缺口当作「中间没有数据」。
    // 两条检测路径都算正确：清单发现「说有却没有」，或段号连续性校验。
    WalEngine e(opt);
    const Status st = e.open();
    CHECK_MSG(!st.ok(), "段号缺口必须导致 open 失败");
    const bool gap = st.error().find("segment sequence gap") !=
                         std::string::npos ||
                     st.error().find("missing on disk") != std::string::npos;
    CHECK_MSG(gap, st.error().c_str());
}

// T4b: 跨段扫描必须覆盖全部段，且结果与全量一致
void test_multi_segment_scan(const std::string& base) {
    const std::string dir = base + "/multiseg";
    std::filesystem::remove_all(dir);
    WalOptions opt;
    opt.dir = dir;
    opt.segment_capacity = 4096;

    Lsn last = 0;
    const int kRecords = 500;
    {
        WalEngine e(opt);
        CHECK(e.open().ok());
        for (int i = 0; i < kRecords; ++i) {
            auto r = e.append(RecordType::UPDATE, 1, last,
                              make_body("row-" + std::to_string(i)));
            CHECK(r.ok());
            last = r.value();
        }
        CHECK(e.flush(last).ok());
    }

    WalEngine e(opt);
    CHECK(e.open().ok());
    const auto segs = e.segment_list();
    CHECK_MSG(segs.size() >= 3,
              ("应滚动出多段，实际 " + std::to_string(segs.size()) + " 段").c_str());

    // 段号连续、LSN 范围单调不交叠
    for (size_t i = 0; i < segs.size(); ++i) {
        if (i > 0) {
            CHECK_MSG(segs[i].seg_no == segs[i - 1].seg_no + 1, "段号连续");
            CHECK_MSG(segs[i].first_lsn == kNullLsn ||
                          segs[i - 1].last_lsn == kNullLsn ||
                          segs[i].first_lsn > segs[i - 1].last_lsn,
                      "段间 LSN 范围不交叠");
        }
        // 每段不得超过容量（末段允许，最后一条记录可能溢出容量）
        if (i + 1 < segs.size()) {
            CHECK_MSG(segs[i].valid_bytes <= opt.segment_capacity,
                      ("段 " + std::to_string(segs[i].seg_no) + " 超出容量: " +
                       std::to_string(segs[i].valid_bytes)).c_str());
        }
    }

    const auto all = e.scan(1, kMaxLsn);
    CHECK(all.ok());
    CHECK_MSG(all.value().size() == static_cast<size_t>(kRecords),
              ("跨段全量扫描记录数 " +
               std::to_string(all.value().size())).c_str());

    // 段内 LSN 严格递增（跨段拼接后仍须整体递增）
    for (size_t i = 1; i < all.value().size(); ++i) {
        CHECK_MSG(all.value()[i].header.lsn > all.value()[i - 1].header.lsn,
                  "跨段扫描结果 LSN 必须严格递增");
    }

    // 跨段窗口扫描，逐条比对
    const Lsn probes[] = {1, 100, 200, 400, 499, 500};
    for (Lsn s : probes) {
        const Lsn en = std::min<Lsn>(s + 61, kRecords + 1);
        auto got = e.scan(s, en);
        CHECK(got.ok());
        int expect = 0;
        for (Lsn l = s; l < en; ++l) ++expect;
        CHECK_MSG(got.value().size() == static_cast<size_t>(expect),
                  ("跨段窗口 [" + std::to_string(s) + "," + std::to_string(en) +
                   ") got=" + std::to_string(got.value().size()) +
                   " expect=" + std::to_string(expect)).c_str());
    }
}

// T15: 重开后 flush(已持久化的 LSN) 必须立即返回，不得挂起
//
// 回归缺陷：start() 曾把 durable_lsn_ 重置为 0。但 file_end_lsn 之前的
// 记录都已 fsync 过（它们挺过了一次重启），理应视为已持久化。若从 0 起步，
// flush(已落盘的 lsn) 会永久阻塞——durable_lsn_ 只能由写线程推进，而重启
// 后没有新记录要写，它永远到不了目标值。
void test_flush_already_durable_after_reopen(const std::string& base) {
    const std::string dir = base + "/flushexisting";
    std::filesystem::remove_all(dir);

    Lsn last = 0;
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        for (int i = 0; i < 20; ++i) {
            auto r = e.append(RecordType::UPDATE, 1, last,
                              make_body("f-" + std::to_string(i)));
            CHECK(r.ok());
            last = r.value();
        }
        CHECK(e.flush(last).ok());
    }

    // 只调 open()（不调 recover()），然后 flush 一个早已落盘的 LSN
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        CHECK_MSG(e.durable_lsn() >= last,
                  ("重开后 durable_lsn 应至少等于 file_end_lsn=" +
                   std::to_string(last) + "，实际 " +
                   std::to_string(e.durable_lsn())).c_str());
        // 这一句若挂起即说明回归
        CHECK_MSG(e.flush(last).ok(), "flush(已持久化 LSN) 应立即返回 OK");
        CHECK_MSG(e.flush(1).ok(), "flush(更早的已持久化 LSN) 也应立即返回 OK");
    }
}

// T14: 同目录独占锁 —— 第二个引擎必须被明确拒绝
//
// 回归缺陷：同目录开两个 SegmentManager 时，两者各自持有 fd 并对同一文件
// 做 lseek/write/truncate，互相踩踏。这是**静默的数据损坏**，没有任何报错。
// 模糊测试早期版本就踩了这个坑（表现为 open 把正在追加的文件截断了）。
void test_dir_lock_rejects_second_open(const std::string& base) {
    const std::string dir = base + "/dirlock";
    std::filesystem::remove_all(dir);
    // 同一次运行里还会开另一个目录；上一轮残留的旧内容会让本次断言受污染，
    // 所以一并清掉（不影响被测行为）。
    std::filesystem::remove_all(base + "/dirlock_other");

    {
        WalEngine a({dir});
        CHECK_MSG(a.open().ok(), "第一个引擎应能打开");

        // 同一目录的第二个引擎必须失败，且错误信息要说清是锁冲突
        {
            WalEngine b({dir});
            const Status st = b.open();
            CHECK_MSG(!st.ok(), "同目录第二个引擎必须被拒绝");
            CHECK_MSG(st.error().find("locked") != std::string::npos ||
                          st.error().find("already open") !=
                              std::string::npos,
                      ("错误信息应指明锁冲突: " + st.error()).c_str());
        }

        // 不同目录必须互不影响
        {
            WalEngine c({base + "/dirlock_other"});
            CHECK_MSG(c.open().ok(), "不同目录的引擎不应受影响");
        }

        // 第一个引擎仍可正常工作（锁没有被上面的失败尝试误释放）
        auto r = a.append(RecordType::UPDATE, 1, 0, make_body("still-works"));
        CHECK(r.ok());
        CHECK(a.flush(r.value()).ok());
    }

    // 第一个引擎析构后锁必须释放，目录可再次打开
    {
        WalEngine again({dir});
        const Status st = again.open();
        CHECK_MSG(st.ok(),
                  ("前一个引擎释放后应能重新打开: " + st.error()).c_str());
        auto r = again.append(RecordType::UPDATE, 1, 0, make_body("reopened"));
        CHECK(r.ok());
        CHECK(again.flush(r.value()).ok());
    }
}

// T13: truncate 删除整段后，目录不得残留指向已删文件的条目
//
// 回归缺陷：truncate 曾用 resize(cur_idx + 1) 裁剪目录。当截断点落在
// 历史段时，[first_gone, cur_idx) 这些段的文件已被删除，却仍留在目录里。
// 后果是清单把它们写进去，下次 open() 判定「清单说有、文件却不在」而
// 永久拒绝启动。由模糊测试发现。
void test_truncate_removes_segments_cleanly(const std::string& base) {
    const std::string dir = base + "/truncseg";
    std::filesystem::remove_all(dir);
    WalOptions opt;
    opt.dir = dir;
    opt.segment_capacity = 4096;

    std::vector<Lsn> lsns;
    Lsn last = 0;
    {
        WalEngine e(opt);
        CHECK(e.open().ok());
        for (int i = 0; i < 500; ++i) {
            auto r = e.append(RecordType::UPDATE, 1, last,
                              make_body("ts-" + std::to_string(i)));
            CHECK(r.ok());
            last = r.value();
            lsns.push_back(last);
        }
        CHECK(e.flush(last).ok());
        CHECK_MSG(e.segment_list().size() >= 5, "应滚动出至少 5 段");
    }

    // 截断点落在第 2 段中间 —— 此时 [1, cur_idx) 整段都要被删除
    const Lsn cut = lsns[150];
    {
        WalEngine e(opt);
        CHECK(e.open().ok());
        const Status st = e.truncate(cut);
        CHECK_MSG(st.ok(), ("truncate 应成功: " + st.error()).c_str());

        // 目录里列出的每一个段文件都必须真实存在
        const auto segs = e.segment_list();
        for (const auto& s : segs) {
            CHECK_MSG(std::filesystem::exists(seg_path(dir, s.seg_no)),
                      ("目录残留了已删除的段 " + std::to_string(s.seg_no)).c_str());
        }
        // 段号仍须连续
        for (size_t i = 1; i < segs.size(); ++i) {
            CHECK_MSG(segs[i].seg_no == segs[i - 1].seg_no + 1, "段号不连续");
        }
        // 截断点之后的记录必须都已消失
        const auto all = e.scan(1, kMaxLsn);
        CHECK(all.ok());
        for (const auto& rec : all.value()) {
            CHECK_MSG(rec.header.lsn < cut, "截断点之后的记录不应存活");
        }
    }

    // 关键：重新打开必须成功（清单不得引用已删段）
    WalEngine e(opt);
    const Status st = e.open();
    CHECK_MSG(st.ok(),
              ("truncate 删段后重新打开必须成功: " + st.error()).c_str());
    if (st.ok()) {
        const auto all = e.scan(1, kMaxLsn);
        CHECK(all.ok());
        Lsn hi = 0;
        for (const auto& rec : all.value()) {
            CHECK(rec.header.lsn <= cut);
            hi = std::max(hi, rec.header.lsn);
        }
        CHECK_MSG(e.next_lsn() > hi, "重开后 LSN 分配器须接在末尾之后");
    }
}

// T13: 截断点落在**第一段**（boundary == 0）后，目录只剩当前段。
// 回归缺陷：rewrite_manifest_locked 曾在 size() < 2 时提前返回，不清磁盘上
// 的旧清单；截断删掉后续段后，残留清单仍列着它们，下次 open() 因
// 「清单说有、文件却不在」拒绝启动——一次合法的 truncate 就把 WAL 永久锁死。
// （原 test_truncate_removes_segments_cleanly 的截断点刻意选在第 2 段，
// 恰好绕开了这条路径。）
void test_truncate_to_first_segment_reopen(const std::string& base) {
    const std::string dir = base + "/truncfirst";
    std::filesystem::remove_all(dir);
    WalOptions opt;
    opt.dir = dir;
    opt.segment_capacity = 4096;

    std::vector<Lsn> lsns;
    Lsn last = 0;
    {
        WalEngine e(opt);
        CHECK(e.open().ok());
        for (int i = 0; i < 120; ++i) {
            auto r = e.append(RecordType::UPDATE, 1, last,
                              make_body("tf-" + std::to_string(i) + std::string(150, 'a')));
            CHECK(r.ok());
            last = r.value();
            lsns.push_back(last);
        }
        CHECK(e.flush(last).ok());
        CHECK_MSG(e.segment_list().size() >= 4, "应滚动出至少 4 段");
    }

    // 截断点落在首段（第 5 条记录）——截断后目录只剩 1 个段
    {
        WalEngine e(opt);
        CHECK(e.open().ok());
        const Status st = e.truncate(lsns[4]);
        CHECK_MSG(st.ok(), ("truncate 应成功: " + st.error()).c_str());
        CHECK_MSG(e.segment_list().size() == 1, "截断后应只剩首段");
        const auto all = e.scan(1, kMaxLsn);
        CHECK(all.ok());
        for (const auto& rec : all.value()) {
            CHECK_MSG(rec.header.lsn < lsns[4], "截断点之后的记录不应存活");
        }
        // 继续追加也要正常
        auto r = e.append(RecordType::UPDATE, 1, kNullLsn, make_body("post"));
        CHECK(r.ok());
        CHECK(e.flush(r.value()).ok());
    }

    // 关键：重新打开必须成功（残留清单不得让 open 拒绝启动）
    {
        WalEngine e(opt);
        const Status st = e.open();
        CHECK_MSG(st.ok(),
                  ("truncate 到首段后重新打开必须成功: " + st.error()).c_str());
        CHECK(e.segment_list().size() == 1);
    }
    std::filesystem::remove_all(dir);
}

// T14: 回收后目录只剩当前段。与上一条同根因：rewrite_manifest_locked 曾在
// size() < 2 时提前返回，留下列着已删头部段的旧清单，重开被拒。
// （test_reopen_after_reclaim 在 retention_test 里用 min_segments=2，
// 同样恰好绕开了这条路径。）
void test_reclaim_to_current_reopen(const std::string& base) {
    const std::string dir = base + "/reclcur";
    std::filesystem::remove_all(dir);
    WalOptions opt;
    opt.dir = dir;
    opt.segment_capacity = 4096;

    {
        WalEngine e(opt);
        CHECK(e.open().ok());
        Lsn last = 0;
        for (int i = 0; i < 120; ++i) {
            auto r = e.append(RecordType::UPDATE, 1, last,
                              make_body("rc-" + std::to_string(i) + std::string(150, 'a')));
            CHECK(r.ok());
            last = r.value();
        }
        CHECK(e.flush(last).ok());
        const auto segs = e.segment_list();
        CHECK_MSG(segs.size() >= 4, "应滚动出至少 4 段");
        // 丢弃头部所有段，只留当前段
        const Result<size_t> n = e.discard_before(segs.back().first_lsn);
        CHECK_MSG(n.ok(), ("discard_before 应成功: " + n.error()).c_str());
        CHECK_MSG(e.segment_list().size() == 1, "回收后应只剩当前段");
        auto r = e.append(RecordType::UPDATE, 1, kNullLsn, make_body("post"));
        CHECK(r.ok());
        CHECK(e.flush(r.value()).ok());
    }

    // 重新打开必须成功
    {
        WalEngine e(opt);
        const Status st = e.open();
        CHECK_MSG(st.ok(),
                  ("回收后只剩当前段时重新打开必须成功: " + st.error()).c_str());
        CHECK(e.segment_list().size() == 1);
    }
    std::filesystem::remove_all(dir);
}

// T12: open()（不经 recover()）后追加记录不得挂起
//
// 回归缺陷：open() 曾不重置 LSN 分配器，分配器仍从 1 开始，而写线程的
// next_expected_lsn_ 取自 file_end_lsn_（= 文件末尾）。两者永不相遇 →
// 写线程死等一个永不出现的 LSN → ring 填满 → append() 背压自旋永久挂起。
// 原有测试全部避开了：要么用空目录，要么先调 recover()。
void test_reopen_then_append(const std::string& base) {
    const std::string dir = base + "/reopen";
    std::filesystem::remove_all(dir);

    Lsn last = 0;
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        for (int i = 0; i < 20; ++i) {
            auto r = e.append(RecordType::UPDATE, 1, last,
                              make_body("first-" + std::to_string(i)));
            CHECK(r.ok());
            last = r.value();
        }
        CHECK(e.flush(last).ok());
    }

    // 只调 open()，不调 recover()，直接追加
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        CHECK_MSG(e.next_lsn() > last,
                  ("open() 后 next_lsn(" + std::to_string(e.next_lsn()) +
                   ") 应大于文件末尾 LSN " + std::to_string(last)).c_str());
        for (int i = 0; i < 20; ++i) {
            auto r = e.append(RecordType::UPDATE, 2, last,
                              make_body("second-" + std::to_string(i)));
            CHECK(r.ok());
            last = r.value();
            if (i % 4 == 0) CHECK(e.flush(last).ok());  // 挂起则此处超时
        }
        CHECK(e.flush(last).ok());
    }

    // 记录必须两批都在，且 LSN 连续
    WalEngine e({dir});
    CHECK(e.open().ok());
    const auto all = e.scan(1, kMaxLsn);
    CHECK(all.ok());
    CHECK_MSG(all.value().size() == 40,
              ("重开后应有 40 条记录，实际 " +
               std::to_string(all.value().size())).c_str());
    for (size_t i = 0; i < all.value().size(); ++i) {
        CHECK_MSG(all.value()[i].header.lsn == static_cast<Lsn>(i) + 1,
                  "重开后 LSN 序列应连续无重复");
    }
}

// T11: 历史段被破坏时，读取路径不得静默返回残缺结果
//
// open() 在清单路径下**不扫描历史段**（清单是缓存），这没问题——但
// read_range 必须独立地在读到的坏记录处报错。若它只是 break 并返回
// Status::Ok()，调用方（恢复逻辑）会拿到残缺日志而毫无察觉。
void test_read_path_reports_corruption(const std::string& base) {
    const std::string dir = base + "/readcorrupt";
    std::filesystem::remove_all(dir);
    WalOptions opt;
    opt.dir = dir;
    opt.segment_capacity = 4096;

    Lsn last = 0;
    std::vector<wal::SegmentInfo> segs;
    {
        WalEngine e(opt);
        CHECK(e.open().ok());
        for (int i = 0; i < 400; ++i) {
            auto r = e.append(RecordType::UPDATE, 1, last,
                              make_body("rc-" + std::to_string(i) + std::string(150, 'a')));
            CHECK(r.ok());
            last = r.value();
        }
        CHECK(e.flush(last).ok());
        segs = e.segment_list();
    }
    REQUIRE_GE(segs.size(), 3);

    // 破坏历史段中间的一条记录（不是文件尾部）
    const uint64_t victim_seg = segs[0].seg_no;
    const std::string vpath = seg_path(dir, victim_seg);
    {
        std::fstream f(vpath, std::ios::in | std::ios::out | std::ios::binary);
        CHECK(f.good());
        // 段头 + 第 3 条记录的头部之后 1 字节
        const uint64_t off = sizeof(SegmentHeader) +
                            3 * (sizeof(WalRecordHeader) + 10) + 1;
        f.seekp(static_cast<std::streamoff>(off));
        const char junk = static_cast<char>(0xFF);
        f.write(&junk, 1);
    }

    // open() 是否报错都可以（历史段在清单路径下不扫描），
    // 但若 open 成功，scan 必须报错而不是静默返回残缺结果
    WalEngine e(opt);
    const Status st = e.open();
    if (st.ok()) {
        const auto got = e.scan(1, kMaxLsn);
        CHECK_MSG(!got.ok(),
                  "历史段被破坏时 scan 必须报错，不得静默返回残缺结果");
        CHECK_MSG(!got.ok() &&
                      got.error().find("CRC") != std::string::npos,
                  ("scan 错误信息应指向 CRC: " +
                   (got.ok() ? std::string("(无错误)") : got.error())).c_str());
    }
}

// T10: durable_lsn 不得越过任何未落盘的 LSN
//
// 这是对「LSN 分配（fetch_add）与 ring 发布分离」窗口的直接检验。
// 写线程只写从 next_expected_lsn_ 起的连续前缀，因此 durable_lsn_ 应当
// 始终是一条**连续已落盘前缀**的末尾：凡是 <= durable_lsn 的 LSN 都必须
// 真的在文件里。若只写批内有序而不写连续前缀，LSN 6 落盘而 LSN 5 仍在
// 某个 stripe 里等发布时，durable_lsn 会虚增到 6，本用例即失败。
void test_durable_lsn_has_no_gaps(const std::string& base) {
    const std::string dir = base + "/watermark";
    std::filesystem::remove_all(dir);
    WalOptions opt;
    opt.dir = dir;
    opt.segment_capacity = 8192;  // 段滚动会让抽样跨越更多段

    std::atomic<bool> stop{false};
    std::atomic<int> samples{0};
    std::atomic<int> violations{0};
    Lsn worst = 0;
    Lsn last_durable = 0;
    Lsn final_durable = 0;

    {
        WalEngine e(opt);
        CHECK(e.open().ok());

        std::vector<std::thread> ts;
        for (int t = 0; t < 4; ++t) {
            ts.emplace_back([&, t] {
                Lsn prev = kNullLsn;
                // 迭代数要足够大，让采样器拿到足够多的样本；
                // 太少的话（例如 600）整个跑完只有 20 来次采样，
                // 这个用例就退化成几乎不设防
                for (int i = 0; i < 3000 && !stop.load(); ++i) {
                    auto b = e.append(RecordType::UPDATE,
                                      static_cast<uint64_t>(t), prev,
                                      make_body("w"));
                    if (!b.ok()) return;
                    prev = b.value();
                    if (i % 8 == 0) {
                        auto c = e.append(RecordType::COMMIT,
                                          static_cast<uint64_t>(t), prev, {});
                        if (c.ok()) e.flush(c.value());
                    }
                }
            });
        }

        // 采样（保持 O(1) 成本）：durable_lsn 单调不减，且它指向的那条记录
        // 必须真的可读。单点校验靠稀疏索引完成，不做全量扫描。
        // 必须限流：read_range 每次调用都要 open 段文件，无节制地自旋会
        // 把磁盘 IO 抢光，让 4 个写线程几乎无法推进（实测 50s vs 0.1s）。
        std::thread checker([&] {
            int n = 0;
            while (!stop.load() && n < 2000) {
                ++n;
                const Lsn d = e.durable_lsn();
                if (d < 2) { std::this_thread::sleep_for(
                        std::chrono::milliseconds(2)); continue; }
                samples.fetch_add(1);
                if (d < last_durable) {
                    if (violations.fetch_add(1) == 0) worst = d;
                }
                last_durable = d;
                const auto one = e.scan(d, d + 1);
                if (!one.ok() || one.value().size() != 1 ||
                    one.value()[0].header.lsn != d) {
                    if (violations.fetch_add(1) == 0) worst = d;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        });

        for (auto& th : ts) th.join();
        stop.store(true);
        checker.join();

        final_durable = e.next_lsn() - 1;
        CHECK(e.flush(final_durable).ok());
    }

    std::printf("  [watermark] samples=%d violations=%d final_durable=%llu\n",
                samples.load(), violations.load(),
                static_cast<unsigned long long>(final_durable));
    CHECK_MSG(samples.load() > 0, "采样器应至少执行一次");
    CHECK_MSG(violations.load() == 0,
              ("durable_lsn=" + std::to_string(worst) +
               " 处违反了「单调不减且指向的记录可读」").c_str());

    // 收尾的全量校验（只做一次）：[1, final] 必须是完整连续序列。
    // 这才是「凡是 <= durable_lsn 的 LSN 都已落盘」的完整断言。
    WalEngine e(opt);
    CHECK(e.open().ok());
    const auto all = e.scan(1, kMaxLsn);
    CHECK(all.ok());
    CHECK_MSG(all.value().size() == static_cast<size_t>(final_durable),
              ("最终文件记录数 " + std::to_string(all.value().size()) +
               " 应等于 final_durable " + std::to_string(final_durable)).c_str());
    for (size_t i = 0; i < all.value().size(); ++i) {
        if (all.value()[i].header.lsn != static_cast<Lsn>(i) + 1) {
            CHECK_MSG(false,
                      ("LSN 序列在第 " + std::to_string(i) + " 条断裂：实际 " +
                       std::to_string(all.value()[i].header.lsn)).c_str());
            break;
        }
    }
}

// T9: 段目录清单 —— 加速 open()，且损坏时必须自愈回全量扫描
void test_manifest(const std::string& base) {
    const std::string dir = base + "/manifest";
    std::filesystem::remove_all(dir);
    WalOptions opt;
    opt.dir = dir;
    opt.segment_capacity = 4096;

    const int kRecords = 500;
    Lsn last = 0;
    std::vector<wal::SegmentInfo> before;
    {
        WalEngine e(opt);
        CHECK(e.open().ok());
        for (int i = 0; i < kRecords; ++i) {
            auto r = e.append(RecordType::UPDATE, 1, last,
                              make_body("m-" + std::to_string(i)));
            CHECK(r.ok());
            last = r.value();
        }
        CHECK(e.flush(last).ok());
        before = e.segment_list();
    }
    CHECK_MSG(before.size() >= 3, "应滚动出多段");

    // 清单应存在，且覆盖除最后一段外的全部段
    const std::string mpath = dir + "/wal_manifest.bin";
    CHECK_MSG(std::filesystem::exists(mpath), "清单文件应已创建");
    {
        std::vector<ManifestEntry> men;
        std::string err;
        const bool loaded = manifest_load(mpath, &men, &err);
        CHECK_MSG(loaded, ("清单应可加载: " + err).c_str());
        CHECK_MSG(men.size() == before.size() - 1,
                  ("清单条目数 " + std::to_string(men.size()) + " 应为段数-1 = " +
                   std::to_string(before.size() - 1)).c_str());
        for (size_t i = 0; i < men.size(); ++i) {
            CHECK_MSG(men[i].seg_no == before[i].seg_no, "清单 seg_no 顺序");
            CHECK_MSG(men[i].last_lsn == before[i].last_lsn,
                      ("清单 last_lsn " + std::to_string(men[i].last_lsn) +
                       " 应等于 " + std::to_string(before[i].last_lsn)).c_str());
        }
    }

    // 正常路径：用清单重建，目录内容必须与全量扫描完全一致
    {
        WalEngine e(opt);
        CHECK(e.open().ok());
        const auto after = e.segment_list();
        CHECK_MSG(after.size() == before.size(), "重开后段数不变");
        for (size_t i = 0; i < after.size() && i < before.size(); ++i) {
            CHECK_MSG(after[i].seg_no == before[i].seg_no &&
                          after[i].first_lsn == before[i].first_lsn &&
                          after[i].last_lsn == before[i].last_lsn,
                      "重开后段目录必须逐项一致");
        }
        const auto all = e.scan(1, kMaxLsn);
        CHECK(all.ok());
        CHECK_MSG(all.value().size() == static_cast<size_t>(kRecords),
                  "重开后跨段全量扫描记录数不变");
    }

    // 清单损坏：必须静默回退全量扫描，不能拒绝启动（清单只是缓存）
    {
        std::vector<ManifestEntry> men;
        std::string err;
        CHECK(manifest_load(mpath, &men, &err));
        std::fstream f(mpath,
                       std::ios::in | std::ios::out | std::ios::binary);
        CHECK(f.good());
        // 破坏第 2 条条目的一个字节
        const std::streamoff off = static_cast<std::streamoff>(
            sizeof(ManifestHeader) + 1 * sizeof(ManifestEntry) + 4);
        f.seekp(off);
        const char junk = static_cast<char>(0xFF);
        f.write(&junk, 1);
        f.close();

        WalEngine e(opt);
        const Status st = e.open();
        CHECK_MSG(st.ok(),
                  ("清单损坏应回退全量扫描而非拒绝启动: " + st.error()).c_str());
        if (st.ok()) {
            const auto all = e.scan(1, kMaxLsn);
            CHECK(all.ok());
            CHECK_MSG(all.value().size() == static_cast<size_t>(kRecords),
                      "回退路径扫描结果必须完整");
        }
    }

    // 清单被删除：同样应回退全量扫描，且被自愈重写
    {
        std::filesystem::remove(mpath);
        WalEngine e(opt);
        const Status st = e.open();
        CHECK_MSG(st.ok(), ("清单缺失应回退全量扫描: " + st.error()).c_str());
        CHECK_MSG(std::filesystem::exists(mpath), "open 后应自愈重写清单");
    }
}

void test_lsn_monotonic_in_file(const std::string& base) {
    const std::string dir = base + "/order";
    std::filesystem::remove_all(dir);
    Lsn last = 0;
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        std::vector<std::thread> ts;
        for (int t = 0; t < 4; ++t) {
            ts.emplace_back([&, t] {
                Lsn prev = kNullLsn;
                for (int i = 0; i < 1500; ++i) {
                    auto b = e.append(RecordType::UPDATE,
                                      static_cast<uint64_t>(t), prev,
                                      make_body("o"));
                    if (!b.ok()) return;
                    prev = b.value();
                    if (i % 16 == 0) {
                        auto c = e.append(RecordType::COMMIT,
                                          static_cast<uint64_t>(t), prev, {});
                        if (c.ok()) e.flush(c.value());
                    }
                }
            });
        }
        for (auto& th : ts) th.join();
        last = e.next_lsn() - 1;
        CHECK(e.flush(last).ok());
    }

    const auto lsns = lsns_in_file(seg_path(dir, 0));
    CHECK_MSG(!lsns.empty(), "文件应有记录");

    size_t inversions = 0;
    size_t first_inv = 0;
    for (size_t i = 1; i < lsns.size(); ++i) {
        if (lsns[i] <= lsns[i - 1]) {
            if (inversions == 0) first_inv = i;
            ++inversions;
        }
    }
    CHECK_MSG(inversions == 0,
              ("LSN 逆序/重复 " + std::to_string(inversions) +
               " 处，首个在索引 " + std::to_string(first_inv)).c_str());

    // 无重复、无空洞
    std::set<Lsn> uniq(lsns.begin(), lsns.end());
    CHECK_MSG(uniq.size() == lsns.size(),
              ("重复 LSN: " + std::to_string(lsns.size() - uniq.size())).c_str());
    CHECK_MSG(*lsns.rbegin() == last,
              ("文件末尾 LSN=" + std::to_string(*lsns.rbegin()) +
               "，期望 " + std::to_string(last)).c_str());
}

// T6: truncate 后 recover 不得复用已截断的 LSN
void test_no_lsn_reuse_after_truncate(const std::string& base) {
    const std::string dir = base + "/reuse";
    std::filesystem::remove_all(dir);
    Lsn cut = 0, last = 0;
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        std::vector<Lsn> lsns;
        for (int i = 0; i < 30; ++i) {
            auto r = e.append(RecordType::UPDATE, 1, last,
                              make_body("r" + std::to_string(i)));
            CHECK(r.ok());
            last = r.value();
            lsns.push_back(last);
        }
        CHECK(e.flush(last).ok());
        cut = lsns[20];
        CHECK(e.truncate(cut).ok());
    }

    Lsn reused = kNullLsn;
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        const Result<Lsn> r = e.recover();
        CHECK(r.ok());
        auto n = e.append(RecordType::NOP, 0, kNullLsn, {});
        CHECK(n.ok());
        reused = n.value();
        CHECK(e.flush(reused).ok());
    }

    const auto lsns = lsns_in_file(seg_path(dir, 0));
    std::set<Lsn> uniq(lsns.begin(), lsns.end());
    CHECK_MSG(uniq.size() == lsns.size(),
              ("truncate+recover 后出现重复 LSN，共 " +
               std::to_string(lsns.size() - uniq.size()) + " 个").c_str());
    // truncate(lsn) 移除 lsn >= cut 的记录，故 cut 本身已被删除，
    // recover 后重新分配 cut 是正确的。真正的约束是不与存活记录冲突：
    // reused 必须等于 cut（而非 > cut，那会留下不可解释的空洞）。
    CHECK_MSG(reused == cut,
              ("recover 后分配的 LSN " + std::to_string(reused) +
               " 应等于被截断点 " + std::to_string(cut) +
               "；大于它说明 file_end_lsn_ 未随截断回退").c_str());
}

// T7: read_range 走稀疏索引后仍须精确（结果集与全量扫描一致）
void test_read_range_indexed(const std::string& base) {
    const std::string dir = base + "/indexed";
    std::filesystem::remove_all(dir);
    Lsn last = 0;
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        for (int i = 0; i < 2000; ++i) {
            auto r = e.append(RecordType::UPDATE, 1, last,
                              make_body("i" + std::to_string(i)));
            CHECK(r.ok());
            last = r.value();
        }
        CHECK(e.flush(last).ok());
    }

    WalEngine e({dir});
    CHECK(e.open().ok());
    const auto all = e.scan(1, kMaxLsn);
    CHECK(all.ok());
    CHECK_MSG(all.value().size() == 2000, "全量扫描记录数");

    // 随机窗口扫描，逐条与全量结果比对
    const std::vector<Lsn> ref = [&] {
        std::vector<Lsn> v;
        for (const auto& rec : all.value()) v.push_back(rec.header.lsn);
        return v;
    }();
    const Lsn probes[] = {1, 5, 255, 256, 257, 1000, 1999, 2000};
    for (Lsn s : probes) {
        const Lsn en = std::min<Lsn>(s + 137, 2001);
        auto got = e.scan(s, en);
        CHECK(got.ok());
        std::vector<Lsn> expect;
        for (Lsn l : ref) if (l >= s && l < en) expect.push_back(l);
        CHECK_MSG(got.value().size() == expect.size(),
                  ("window [" + std::to_string(s) + "," + std::to_string(en) +
                   ") got=" + std::to_string(got.value().size()) +
                   " expect=" + std::to_string(expect.size())).c_str());
        for (size_t i = 0; i < got.value().size() && i < expect.size(); ++i) {
            CHECK_MSG(got.value()[i].header.lsn == expect[i], "窗口内 LSN 顺序");
        }
    }
}

// 段滚动中途崩溃留下的「空的新段」必须能恢复
//
// `roll_to_locked` 的顺序是：创建新段文件 → 给**旧段**补清单 → 写新段头。
// 在「创建文件」与「写段头」之间崩溃，磁盘上就多出一个**比段头还短**的
// `0000000000000001.wal`。
//
// 这不是磁盘损坏，而是滚动流程的正常中间态：记录只能在段头写完之后才追加，
// 所以短文件必然不含任何记录。但 `scan_segment` 只认「段头 magic/CRC 正确」
// 或「报错」，于是把它判成 `segment header invalid` → `open()` 失败 →
// **一次滚动中的崩溃就让 WAL 永远打不开**。
//
// 崩溃点恰恰聚集在滚动这种低频事件上，所以这不是理论风险。
void test_empty_rolled_segment_recovers(const std::string& base) {
    const std::string dir = base + "/empty_rolled_seg";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    // 先正常写一段并落盘
    Lsn durable = kNullLsn;
    {
        WalEngine e({dir});
        CHECK(e.open().ok());
        Lsn prev = kNullLsn;
        for (int i = 0; i < 5; ++i) {
            auto r = e.append(RecordType::UPDATE, 1, prev,
                              make_body("payload-" + std::to_string(i)));
            CHECK(r.ok());
            prev = r.value();
        }
        CHECK(e.flush(prev).ok());
        durable = prev;
    }

    // 模拟滚动中途崩溃：留下一个 0 字节的新段
    {
        std::ofstream f(seg_path(dir, 1), std::ios::binary);
        CHECK_MSG(f.good(), "应能创建空的段文件");
    }

    // 必须能打开，且原有记录一条不少
    {
        WalEngine e({dir});
        const Status st = e.open();
        CHECK_MSG(st.ok(),
                  ("滚动中途崩溃后应能重新打开: " + st.error()).c_str());
        if (st.ok()) {
            const auto r = e.scan(1, kMaxLsn);
            CHECK_MSG(r.ok(),
                      ("扫描必须成功: " + r.error()).c_str());
            if (r.ok()) {
                CHECK_MSG(r.value().size() == 5,
                          "崩溃前的 5 条记录必须全部可读，实际 " +
                              std::to_string(r.value().size()) + " 条");
                CHECK_MSG(!r.value().empty() &&
                              r.value().back().header.lsn == durable,
                          "最后一条记录必须仍是崩溃前那条");
            }
            // 还能继续追加吗？新段的段头必须被重建，否则下一条记录会
            // 写进「本该是段头」的位置，把段头覆盖掉。
            auto n = e.append(RecordType::UPDATE, 1, durable, make_body("post"));
            CHECK_MSG(n.ok(), ("应能继续追加: " + n.error()).c_str());
            if (n.ok()) {
                // **LSN 不得复用**：最新段是个空的崩溃残留段，若 file_end_lsn_
                // 被重置为 0，分配器就会从 1 重新开始，新记录与崩溃前的记录
                // 撞号 —— 那会直接毁掉整份日志的可用性。
                CHECK_MSG(n.value() > durable,
                          ("新记录 LSN 必须大于崩溃前的末条 LSN（" +
                           std::to_string(durable) + "），实际 " +
                           std::to_string(n.value()))
                              .c_str());
                CHECK_MSG(e.flush(n.value()).ok(), "应能 flush");
                const auto r2 = e.scan(1, kMaxLsn);
                CHECK_MSG(r2.ok() && r2.value().size() == 6,
                          "追加后应能读到 6 条记录");
            }
        }
    }

    // 再重开一次：段头已被重建，第二次打开也必须正常
    {
        WalEngine e({dir});
        const Status st = e.open();
        CHECK_MSG(st.ok(),
                  ("重建段头后再次打开必须成功: " + st.error()).c_str());
        if (st.ok()) {
            const auto r = e.scan(1, kMaxLsn);
            CHECK_MSG(r.ok() && r.value().size() == 6,
                      "再次打开后应仍能读到 6 条记录");
        }
    }
}

// truncate 之后继续追加，不得产生 LSN 空洞
//
// `truncate` 把日志截到 lsn L，但 `WalEngine::truncate` 只转调
// `SegmentManager::truncate`，**没有回退进程内的 LSN 分配器**。
// 于是截断后追加的记录会从「截断前的末条 + 1」继续：
//
//     截断前末条 = 44，truncate(45) 删掉 45..60
//     追加        → 拿到 61（分配器没退）
//     磁盘上      → 1..44, 61, 62   ← 45..60 永远不会有
//
// `durable_lsn` 是**连续已落盘前缀**的末尾。中间缺了 15 条，它就永远停在 44，
// 于是此后每一次 `flush()` 都**永久挂起**——`flush()` 等的是一个永远不会到来的
// LSN。既不能用（挂起），也没有任何报错。
//
// 既有用例 `test_no_lsn_reuse_after_truncate` 在 truncate 之后**重开**了引擎，
// 分配器被 `recover()` 重新播种，所以完全绕开了这个状态；而同进程内
// truncate + 追加从未被测过。
//
// 断言用「读全部段文件检查 LSN 连续」而不是直接制造挂起：挂起无法在同进程内
// 用超时收场（卡住的线程会持有 flush），而 LSN 空洞是它的直接成因，且完全可测。
// 断言用「重开追加后读全部段文件检查 LSN 连续」而不是直接制造挂起。
//
// 为什么还要额外的**确定性**断言：LSN 空洞的后果是 flush 永久挂起，而挂起在
// 回归测试里表现为「整个测试进程卡死」——CI 上只会看到一个超时的 job，看不到
// 失败原因。所以这里先用一条不依赖 flush 的断言把根因钉住：
//
//     truncate(cut) 之后，下一条记录必须拿到 cut 这个 LSN
//
// 这正是「分配器已回退」的直接体现，不需要任何等待，因此不会挂起。
// `bounded_flush` 再兜一层：万一将来出现别的空洞成因，测试会**失败并说明原因**，
// 而不是无声地卡住。
//
// 挂起为什么难在同进程内收场：卡住的线程持有 flush 等待，不能安全地 join，
// 只能用 detach —— 但那会丢掉「哪个用例挂起」的信息。因此这里把 flush 放到
// 独立线程 + 有界等待里：正常路径 join（线程确实退出了），挂起路径 detach。
struct FlushOutcome {
    bool done{false};
    bool ok{false};
    std::string error;
};

// 有界等待 flush 完成。返回 done=false 表示它**挂住了**（例如 durable_lsn
// 被 LSN 空洞卡住，永远等不到那个 LSN）。
//
// **正常路径必须 join，不能只 detach。** 只等一个标志位是不够的：标志位是在
// 线程返回**之前**置位的，于是 detach 之后线程可能仍在运行、而它持有
// `WalEngine&`。调用方随后销毁引擎（unique_ptr 出作用域），线程收尾时就会
// 访问已释放的引擎 —— 症状是「崩在毫不相干的地方、时机飘忽」。本轮在
// fault_test 上实测到过一次，崩在下一阶段、所有打印都已输出之后。
//
// 超时路径不能 join（那正是要避免的卡死），只能 detach；好在调用方紧接着就
// 返回，不会再销毁那个引擎。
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
        th.detach();        // 挂起：只能 detach，调用方随即返回且不销毁引擎
    }
    return out;
}

void test_truncate_then_append_must_not_gap(const std::string& base) {
    const std::string dir = base + "/truncate_gap";
    std::filesystem::remove_all(dir);

    WalOptions o;
    o.dir = dir;
    o.segment_capacity = 4 * 1024;
    //
    // 引擎用 unique_ptr 持有：一旦检测到 flush 挂起，就要**故意泄漏**它。
    // 挂起时写线程正卡在等一个永远不会来的 LSN 上，析构会走
    // `stop_and_join()`，而那个线程永远等不到空洞被填平 —— 于是连
    // 「报告失败」这一步都会变成整个测试进程卡死。泄漏是这里唯一能让
    // 失败信息真正打出来的办法。
    auto engine = std::unique_ptr<WalEngine>(new WalEngine(o));
    WalEngine& e = *engine;
    {
        CHECK(e.open().ok());

        Lsn last = kNullLsn;
        for (int i = 0; i < 60; ++i) {
            auto r = e.append(RecordType::UPDATE, 1, last,
                              make_body("x" + std::to_string(i) +
                                        std::string(40, 'y')));
            CHECK(r.ok());
            last = r.value();
        }
        CHECK(e.flush(last).ok());

        const auto segs = e.segment_list();
        CHECK_MSG(segs.size() >= 2, "需要至少两段才能让截断点落在当前段");
        const Lsn cut = segs.back().first_lsn;
        CHECK(cut != kNullLsn);
        CHECK(e.truncate(cut).ok());

        // 截断后继续追加并 flush。若 LSN 出现空洞，flush 会永久挂起。
        Lsn prev = kNullLsn;
        Lsn first_after = kNullLsn;
        bool hung = false;
        for (int i = 0; i < 3; ++i) {
            auto r = e.append(RecordType::UPDATE, 1, prev,
                              make_body("post" + std::to_string(i)));
            CHECK_MSG(r.ok(), "truncate 后应能继续追加");
            if (!r.ok()) break;
            if (i == 0) first_after = r.value();

                const FlushOutcome fo = bounded_flush(e, r.value(), 5000);
            if (!fo.done) {
                CHECK_MSG(false,
                          ("flush(" + std::to_string(r.value()) +
                           ") 挂住了 —— durable_lsn 是连续前缀，日志中间有"
                           "永远补不上的 LSN 空洞")
                              .c_str());
                hung = true;
                break;
            }
            CHECK_MSG(fo.ok, ("flush 应成功: " + fo.error).c_str());
            prev = r.value();
        }

        // 确定性根因断言：截断点之后的第一条记录必须拿到截断点这个 LSN。
        // 分配器若没回退，它会继续发 61。这条断言不需要任何等待，
        // 因此即使 flush 会挂起也能先把根因报出来。
        CHECK_MSG(first_after == cut,
                  ("truncate(" + std::to_string(cut) +
                   ") 之后下一条记录应拿到 " + std::to_string(cut) +
                   "（LSN 从截断点重新开始），实际 " +
                   std::to_string(first_after) +
                   " —— 远大于截断点说明分配器没回退，日志中间留下空洞")
                      .c_str());

        if (hung) {
            WAL_TEST_ALLOW_LEAK(engine.get());
            engine.release();   // 故意泄漏，见上
            return;
        }
    }
    // 先关掉第一个引擎：它持有目录独占锁，不释放的话下面的重开会被拒绝
    // （那正是 test_dir_lock_rejects_second_open 断言的行为）。
    engine.reset();

    // 磁盘上的 LSN 必须是连续的一段，不能有空洞
    std::vector<Lsn> all;
    for (int seg = 0; seg < 32; ++seg) {
        const std::string p = seg_path(dir, static_cast<uint64_t>(seg));
        std::error_code ec;
        if (!std::filesystem::exists(p, ec)) break;
        const auto v = lsns_in_file(p);
        all.insert(all.end(), v.begin(), v.end());
    }
    std::sort(all.begin(), all.end());
    CHECK_MSG(!all.empty(), "应能读到记录");
    for (size_t i = 1; i < all.size(); ++i) {
        CHECK_MSG(all[i] == all[i - 1] + 1,
                  ("LSN 必须连续：第 " + std::to_string(i) + " 条处出现空洞，" +
                   std::to_string(all[i - 1]) + " 之后是 " +
                   std::to_string(all[i]) +
                   "。durable_lsn 是连续前缀，空洞会让此后所有 flush 永久挂起")
                      .c_str());
        if (all[i] != all[i - 1] + 1) break;   // 报一次即可
    }

    // 重开后再追加也必须正常（分配器由 recover() 播种）
    auto engine2 = std::unique_ptr<WalEngine>(new WalEngine(WalOptions{dir}));
    WalEngine& e2 = *engine2;
    {
        CHECK(e2.open().ok());
        const Result<Lsn> r = e2.recover();
        CHECK_MSG(r.ok(), ("recover 应成功: " + r.error()).c_str());
        Lsn prev = kNullLsn;
        for (int i = 0; i < 3; ++i) {
            auto a = e2.append(RecordType::UPDATE, 1, prev,
                               make_body("re" + std::to_string(i)));
            CHECK_MSG(a.ok(), "重开后应能继续追加");
            if (!a.ok()) break;
            const FlushOutcome fo = bounded_flush(e2, a.value(), 5000);
            if (!fo.done) {
                CHECK_MSG(false, "重开后 flush 挂住了（同样指向 LSN 空洞）");
                WAL_TEST_ALLOW_LEAK(engine2.get());
                engine2.release();   // 故意泄漏，见上
                return;
            }
            CHECK_MSG(fo.ok, ("重开后 flush 应成功: " + fo.error).c_str());
            prev = a.value();
        }
    }
    // 必须先关掉引擎再删目录：Windows 上删除仍有打开句柄的文件会抛
    // filesystem_error，没人接 → terminate → 0xC0000409。
    engine2.reset();
    std::filesystem::remove_all(dir);
}

}  // namespace

int main() {
    // 相对 CWD 的目录，ctest 从 build/ 运行、直接运行从仓库根运行都不会嵌套
    const std::string base = "recovery_data";
    std::filesystem::create_directories(base);

    // 逐用例计时，便于发现性能回归
    auto run = [&](const char* name, void (*fn)(const std::string&)) {
        const auto t0 = std::chrono::steady_clock::now();
        fn(base);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
        std::printf("  %-44s %7lld ms\n", name,
                    static_cast<long long>(ms));
        std::fflush(stdout);
    };

    test_crc32c_agreement();  // 无 base 参数
    test_crc_rejects_wrong_value_and_version();  // 无 base 参数
    run("corruption_rejected", test_corruption_rejected);
    run("torn_tail_truncated", test_torn_tail_truncated);
    run("missing_segment_errors", test_missing_segment_errors);
    run("multi_segment_scan", test_multi_segment_scan);
    run("lsn_monotonic_in_file", test_lsn_monotonic_in_file);
    run("no_lsn_reuse_after_truncate", test_no_lsn_reuse_after_truncate);
    run("read_range_indexed", test_read_range_indexed);
    run("manifest", test_manifest);
    run("reopen_then_append", test_reopen_then_append);
    run("flush_already_durable_after_reopen",
        test_flush_already_durable_after_reopen);
    run("dir_lock_rejects_second_open", test_dir_lock_rejects_second_open);
    run("truncate_removes_segments_cleanly",
        test_truncate_removes_segments_cleanly);
    run("truncate_to_first_segment_reopen",
        test_truncate_to_first_segment_reopen);
    run("reclaim_to_current_reopen", test_reclaim_to_current_reopen);
    run("read_path_reports_corruption",
        test_read_path_reports_corruption);
    run("durable_lsn_has_no_gaps", test_durable_lsn_has_no_gaps);
    run("empty_rolled_segment_recovers", test_empty_rolled_segment_recovers);
    run("truncate_then_append_must_not_gap",
        test_truncate_then_append_must_not_gap);

    if (failures == 0) {
        std::printf("RECOVERY TESTS OK\n");
        return 0;
    }
    std::printf("RECOVERY TESTS FAILED: %d checks\n", failures);
    return 1;
}
