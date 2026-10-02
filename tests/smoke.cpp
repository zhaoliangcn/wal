// smoke.cpp —— 基础读写冒烟测试：append → flush → scan → reopen recover
#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "wal/wal_engine.h"

using namespace wal;

namespace {

std::vector<std::byte> make_body(const std::string& s) {
    std::vector<std::byte> body(s.size());
    std::memcpy(body.data(), s.data(), s.size());
    return body;
}

std::string body_to_string(const std::vector<std::byte>& body) {
    return std::string(reinterpret_cast<const char*>(body.data()), body.size());
}

int failures = 0;
#define CHECK(cond)                                              \
    do {                                                         \
        if (!(cond)) {                                           \
            std::fprintf(stderr, "CHECK failed at %s:%d: %s\n",  \
                         __FILE__, __LINE__, #cond);             \
            ++failures;                                          \
        }                                                        \
    } while (0)

void test_basic_roundtrip(const std::string& dir) {
    std::filesystem::remove_all(dir);

    Lsn lsn1 = 0, lsn2 = 0, commit_lsn = 0;
    {
        WalEngine engine({dir});
        Status st = engine.open();
        CHECK(st.ok());

        auto r1 = engine.append(RecordType::BEGIN, 1, kNullLsn, {});
        CHECK(r1.ok());
        lsn1 = r1.value();

        auto r2 = engine.append(RecordType::UPDATE, 1, lsn1,
                                make_body("hello wal"));
        CHECK(r2.ok());
        lsn2 = r2.value();

        auto r3 = engine.append(RecordType::COMMIT, 1, lsn2, {});
        CHECK(r3.ok());
        commit_lsn = r3.value();

        // 组提交：等待 commit record 持久化
        st = engine.flush(commit_lsn);
        CHECK(st.ok());
        CHECK(engine.durable_lsn() >= commit_lsn);
    }  // engine 析构：残余尽力刷盘

    // 重新打开扫描验证
    {
        WalEngine engine({dir});
        Status st = engine.open();
        CHECK(st.ok());

        auto recs = engine.scan(lsn1, commit_lsn + 1);
        CHECK(recs.ok());
        CHECK(recs.value().size() == 3);

        const auto& v = recs.value();
        CHECK(v[0].header.type == static_cast<uint32_t>(RecordType::BEGIN));
        CHECK(v[1].header.type == static_cast<uint32_t>(RecordType::UPDATE));
        CHECK(v[2].header.type == static_cast<uint32_t>(RecordType::COMMIT));
        CHECK(body_to_string(v[1].body) == "hello wal");
        // LSN 严格递增
        CHECK(v[0].header.lsn < v[1].header.lsn);
        CHECK(v[1].header.lsn < v[2].header.lsn);
    }

    // 恢复：LSN 分配器从文件末尾继续，全局单调
    {
        WalEngine engine({dir});
        Status st = engine.open();
        CHECK(st.ok());
        auto r = engine.recover();
        CHECK(r.ok());
        auto r4 = engine.append(RecordType::NOP, 0, kNullLsn, {});
        CHECK(r4.ok());
        CHECK(r4.value() > commit_lsn);
        st = engine.flush(r4.value());
        CHECK(st.ok());
    }
}

void test_truncate(const std::string& dir) {
    std::filesystem::remove_all(dir);
    WalEngine engine({dir});
    CHECK(engine.open().ok());

    auto r1 = engine.append(RecordType::BEGIN, 1, kNullLsn, {});
    auto r2 = engine.append(RecordType::UPDATE, 1, r1.value(),
                            make_body("to be truncated"));
    CHECK(engine.flush(r2.value()).ok());

    // 截断掉第二条记录
    Status st = engine.truncate(r2.value());
    CHECK(st.ok());

    auto recs = engine.scan(r1.value(), kMaxLsn);
    CHECK(recs.ok());
    CHECK(recs.value().size() == 1);  // 只剩 BEGIN
}
}  // namespace

int main() {
    test_basic_roundtrip("smoke_data/roundtrip");
    test_truncate("smoke_data/truncate");

    if (failures == 0) {
        std::printf("SMOKE OK\n");
        return 0;
    }
    std::printf("SMOKE FAILED: %d checks\n", failures);
    return 1;
}
