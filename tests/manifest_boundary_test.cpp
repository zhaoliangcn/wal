// manifest_boundary_test.cpp —— 清单声明的 valid_bytes 必须同时约束 open()
//                            与读路径（roadmap 4.2 的「open 成功但 scan 报错」）
//
// 背景：清单路径下 open() 只读清单、不读段内容（O(段数) 启动），而
// read_range 原先以**文件大小**作历史段的扫描上界。两者取的不是同一个数，
// 于是「清单说 4000 字节、磁盘是 3900 或 4064」时会分裂：
//   · 文件更短 → open 接受，读到尾部报 "record truncated"
//   · 文件更长 → open 接受，读到清单之外的垃圾报 "record magic mismatch"
// 两种都把**外部破坏**报成引擎的数据损坏，且把缺失推迟给调用方。
//
// 判据（每条都必须成立）：
//   1. 干净库：open + scan 得到基线记录集（条数与每条 body 的 CRC 一致）
//   2. 段比清单短（真实数据缺失）→ open 必须**拒绝**，错误信息点名段文件
//   3. 段比清单长（外部追加垃圾）→ open 成功，scan 必须成功且结果与基线
//      逐条一致 —— 超出 valid_bytes 的字节不属于这段日志，应被忽略
//   4. 两种篡改都不得改变「open 成功 ⇒ 能读出来」这条不变量
//
// 第 2 条是收紧：宁可拒绝启动（显式失败），也不接受一个读不全的段目录。
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "wal/crc32c.h"
#include "wal/format.h"
#include "wal/manifest.h"
#include "wal/segment_manager.h"
#include "wal/wal_engine.h"

using namespace wal;

namespace {

int failures = 0;

#define CHECK(cond)                                             \
    do {                                                        \
        if (!(cond)) {                                          \
            std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", \
                         __FILE__, __LINE__, #cond);            \
            ++failures;                                         \
        }                                                       \
    } while (0)

#define CHECK_MSG(cond, msg)                                        \
    do {                                                            \
        if (!(cond)) {                                              \
            std::fprintf(stderr, "CHECK failed at %s:%d: %s (%s)\n", \
                         __FILE__, __LINE__, #cond,                  \
                         std::string(msg).c_str());                  \
            ++failures;                                             \
        }                                                           \
    } while (0)

constexpr uint64_t kSegCap = 4096;
constexpr int kRecords = 40;
constexpr size_t kBodyBytes = 200;

// 写满多个段再关闭：只有**已关闭**的段才会进清单，所以必须产生 ≥2 段。
void build_wal(const std::string& wdir) {
    WalOptions o;
    o.dir = wdir;
    o.segment_capacity = kSegCap;
    WalEngine eng(o);
    const Status st = eng.open();
    CHECK_MSG(st.ok(), "setup open: " + st.error());
    std::vector<std::byte> body(kBodyBytes, std::byte{0x5A});
    for (int i = 0; i < kRecords; ++i) {
        body[0] = static_cast<std::byte>(i & 0xFF);   // 每条可区分
        const Result<Lsn> r = eng.append(RecordType::UPDATE, 1, kNullLsn, body);
        CHECK_MSG(r.ok(), "setup append: " + r.error());
        if (!r.ok()) return;
        const Status f = eng.flush(r.value());
        CHECK_MSG(f.ok(), "setup flush: " + f.error());
    }
}

// 记录集的指纹：条数 + 每条 body 的 CRC32C 序列。只比条数挡不住「读到
// 错位数据」这类错，必须落到字节。
struct Fingerprint {
    size_t count{0};
    std::vector<uint32_t> crcs;
    bool match(const Fingerprint& o) const {
        return count == o.count && crcs == o.crcs;
    }
};

Fingerprint fingerprint(const std::string& wdir) {
    Fingerprint fp;
    WalOptions o;
    o.dir = wdir;
    o.segment_capacity = kSegCap;
    WalEngine eng(o);
    const Status st = eng.open();
    CHECK_MSG(st.ok(), "fingerprint open: " + st.error());
    if (!st.ok()) return fp;
    const Result<std::vector<WalRecord>> recs = eng.scan(1, kMaxLsn);
    CHECK_MSG(recs.ok(), "fingerprint scan: " + recs.error());
    if (!recs.ok()) return fp;
    fp.count = recs.value().size();
    for (const WalRecord& r : recs.value()) {
        fp.crcs.push_back(crc32c(r.body.data(), r.body.size()));
    }
    return fp;
}

bool load_manifest(const std::string& wdir, std::vector<ManifestEntry>* out) {
    std::string err;
    return manifest_load(wdir + "/" + manifest_filename(), out, &err);
}

std::string seg_path(const std::string& wdir, uint64_t seg_no) {
    return wdir + "/" + SegmentManager::segment_filename(seg_no);
}

}  // namespace

int main(int argc, char** argv) {
    const std::string base = (argc > 1) ? argv[1] : std::string("mb_data");
    std::error_code ec;
    std::filesystem::remove_all(base, ec);

    // ---- 场景 1：干净库基线 ----------------------------------------------
    const std::string clean = base + "/clean/wal";
    std::filesystem::create_directories(clean, ec);
    build_wal(clean);
    const Fingerprint baseline = fingerprint(clean);
    std::printf("baseline: %zu records\n", baseline.count);
    CHECK_MSG(baseline.count == static_cast<size_t>(kRecords),
              "基线记录数应为 " + std::to_string(kRecords) + "，实际 " +
                  std::to_string(baseline.count));

    std::vector<ManifestEntry> men;
    CHECK_MSG(load_manifest(clean, &men), "清单应可载入");
    std::printf("manifest: %zu entries (closed segments)\n", men.size());
    // 40 条 × (48 头 + 200 body) ≈ 9.9 KB / 4096 → 至少 2 段；清单覆盖
    // 除当前段外的全部，故至少有 1 条。
    CHECK_MSG(men.size() >= 1, "需要至少一个已关闭段才能测清单边界");

    if (men.empty()) {
        std::printf("MANIFEST BOUNDARY TESTS FAILED: setup\n");
        return 1;
    }

    // ---- 场景 2：段比清单短 → open 必须拒绝 -----------------------------
    const std::string short_dir = base + "/short/wal";
    std::filesystem::create_directories(base + "/short", ec);
    std::filesystem::copy(clean, short_dir,
                          std::filesystem::copy_options::recursive, ec);
    CHECK_MSG(!ec, "拷贝干净库失败: " + ec.message());
    const ManifestEntry& first = men.front();
    const uint64_t claimed = first.valid_bytes;
    const std::filesystem::path sp = seg_path(short_dir, first.seg_no);
    std::filesystem::resize_file(sp, claimed - 100, ec);
    CHECK_MSG(!ec, "截短段失败: " + ec.message());
    {
        WalOptions o;
        o.dir = short_dir;
        o.segment_capacity = kSegCap;
        WalEngine eng(o);
        const Status st = eng.open();
        std::printf("shortened segment: open() = %s%s\n",
                    st.ok() ? "OK" : "REJECTED",
                    st.ok() ? "" : (" : " + st.error()).c_str());
        CHECK_MSG(!st.ok(),
                  "段比清单声称的 valid_bytes 短 = 真实数据缺失，open 必须拒绝");
        CHECK_MSG(!st.ok() &&
                      st.error().find("shorter than manifest") !=
                          std::string::npos,
                  "拒绝理由必须点明「短于清单」而不是笼统的错误");
    }

    // ---- 场景 3：段比清单长 → open + scan 都必须成功，且与基线一致 ------
    const std::string long_dir = base + "/long/wal";
    std::filesystem::create_directories(base + "/long", ec);
    std::filesystem::copy(clean, long_dir,
                          std::filesystem::copy_options::recursive, ec);
    CHECK_MSG(!ec, "拷贝干净库失败: " + ec.message());
    {
        std::ofstream f(seg_path(long_dir, first.seg_no),
                        std::ios::binary | std::ios::app);
        // 64 字节 > 记录头 48：足以让「按 fsize 扫」读到一条假的记录头
        const std::vector<char> junk(64, 'J');
        f.write(junk.data(), static_cast<std::streamsize>(junk.size()));
        f.close();
        CHECK_MSG(f.good() || f.eof(), "追加垃圾字节失败");
    }
    {
        WalOptions o;
        o.dir = long_dir;
        o.segment_capacity = kSegCap;
        WalEngine eng(o);
        const Status st = eng.open();
        std::printf("grown segment: open() = %s%s\n", st.ok() ? "OK" : "REJECTED",
                    st.ok() ? "" : (" : " + st.error()).c_str());
        CHECK_MSG(st.ok(), "清单之外的尾部字节不应让 open 失败");
        if (st.ok()) {
            // 第 4 条不变量：open 接受了，就必须能读出来
            const Result<std::vector<WalRecord>> recs = eng.scan(1, kMaxLsn);
            std::printf("grown segment: scan() = %s%s\n",
                        recs.ok() ? "OK" : "ERR",
                        recs.ok() ? "" : (" : " + recs.error()).c_str());
            CHECK_MSG(recs.ok(),
                      "超出 valid_bytes 的尾部字节必须被忽略，而不是当成损坏");
            if (recs.ok()) {
                Fingerprint got;
                got.count = recs.value().size();
                for (const WalRecord& r : recs.value()) {
                    got.crcs.push_back(crc32c(r.body.data(), r.body.size()));
                }
                CHECK_MSG(got.match(baseline),
                          "读出的记录必须与基线逐条一致（条数 " +
                              std::to_string(got.count) + " vs " +
                              std::to_string(baseline.count) + "）");
            }
        }
    }

    if (failures == 0) {
        std::printf("MANIFEST BOUNDARY TESTS OK\n");
        return 0;
    }
    std::printf("MANIFEST BOUNDARY TESTS FAILED: %d checks\n", failures);
    return 1;
}
