// fault_test.cpp —— 基于 FAULT_POINT 的崩溃恢复测试（需 ENABLE_FAULT_INJECTOR=ON）
// 逐个崩溃点注入，验证恢复后的行为符合 WAL 规则。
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
                         __FILE__, __LINE__, #cond, msg);        \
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

}  // namespace

int main() {
#ifdef FAULT_INJECTOR
    std::printf("FAULT_INJECTOR: enabled\n");
#else
    std::printf("FAULT_INJECTOR: disabled (build with -DENABLE_FAULT_INJECTOR=ON)\n");
#endif
    const std::string base = "fault_data";
    std::filesystem::create_directories(base);

    test_crash_before_write(base);
    test_crash_before_fsync(base);
    test_crash_after_fsync(base);
    test_crash_during_recovery(base);

    if (failures == 0) {
        std::printf("FAULT TESTS OK\n");
        return 0;
    }
    std::printf("FAULT TESTS FAILED: %d checks\n", failures);
    return 1;
}
