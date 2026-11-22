// seg_index_test.cpp —— 每段稀疏索引（边车）测试
//
// 关注两件事：
//   1. 索引本身正确（编解码 / CRC / seek 定位）
//   2. **索引坏了不能变成读错误** —— 它是缓存，最坏后果只是变慢
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "wal/format.h"
#include "wal/segment_manager.h"
#include "wal/seg_index.h"
#include "wal/wal_engine.h"
#include "wal/wal_io.h"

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

// X1: 边车编解码往返
void test_sidecar_roundtrip(const std::string& base) {
    const std::string dir = base + "/si_rt";
    std::error_code ec;
    clean_dir(dir);
    std::filesystem::create_directories(dir, ec);

    const std::string path = dir + "/" + seg_index_filename(7);
    SegIndexEntries in;
    in.emplace_back(1, 32);
    in.emplace_back(300, 4096);
    in.emplace_back(900, 8192);

    std::string err;
    CHECK_MSG(seg_index_write(path, 7, in, 256, &err), "写边车应成功");
    CHECK_MSG(err.empty(), "写入不应有错误: " + err);

    SegIndexEntries out;
    uint32_t stride = 0;
    CHECK_MSG(seg_index_read(path, 7, &out, &stride, &err), "读边车应成功");
    CHECK_MSG(out.size() == 3, "条目数应一致");
    CHECK_MSG(out[1].first == 300 && out[1].second == 4096, "内容应一致");
    CHECK_MSG(stride == 256, "stride 应被保存");

    // 段号不匹配 → 拒绝（索引属于别的段）
    CHECK_MSG(!seg_index_read(path, 8, &out, &stride, &err),
              "段号不匹配的索引必须被拒绝");
}

// X2: seek 定位 —— 找 ≤ lsn 的最后一个条目
void test_seek(const std::string& base) {
    SegIndexEntries e;
    e.emplace_back(10, 100);
    e.emplace_back(20, 200);
    e.emplace_back(30, 300);

    uint64_t off = 0;
    CHECK_MSG(seg_index_seek(e, 5, &off) == false,
              "小于首条索引的 LSN 应返回 false（从段首扫）");
    CHECK_MSG(seg_index_seek(e, 10, &off) && off == 100, "精确命中");
    CHECK_MSG(seg_index_seek(e, 25, &off) && off == 200, "落在区间内");
    CHECK_MSG(seg_index_seek(e, 999, &off) && off == 300, "超出末尾取最后一条");
    CHECK_MSG(seg_index_seek({}, 5, &off) == false, "空索引返回 false");
}

// X3: 损坏的边车必须被拒绝，且绝不报「致命」
void test_corrupt_sidecar_rejected(const std::string& base) {
    const std::string dir = base + "/si_corrupt";
    std::error_code ec;
    clean_dir(dir);
    std::filesystem::create_directories(dir, ec);

    SegIndexEntries e;
    e.emplace_back(1, 32);
    e.emplace_back(300, 4096);
    const std::string path = dir + "/" + seg_index_filename(1);
    std::string err;
    CHECK(seg_index_write(path, 1, e, 256, &err));

    // 篡改一个字节（落在条目区）→ CRC 必须失配
    {
        std::vector<std::byte> raw;
        {
            std::ifstream f(path, std::ios::binary);
            CHECK(f.good());
            const std::vector<char> chars((std::istreambuf_iterator<char>(f)),
                                          std::istreambuf_iterator<char>());
            raw.resize(chars.size());
            if (!chars.empty()) {
                std::memcpy(raw.data(), chars.data(), chars.size());
            }
        }
        CHECK_MSG(!raw.empty(), "边车应非空");
        raw[sizeof(SegIndexHeader) + 3] =
            static_cast<std::byte>(raw[sizeof(SegIndexHeader) + 3] ^
                                   std::byte{0xFF});
        std::ofstream f(path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(raw.data()),
                static_cast<std::streamsize>(raw.size()));
    }
    SegIndexEntries out;
    uint32_t stride = 0;
    CHECK_MSG(!seg_index_read(path, 1, &out, &stride, &err),
              "内容被篡改的边车必须被拒绝");
    CHECK_MSG(!err.empty(), "应给出原因（供诊断）");

    // 截断 → 长度不符 → 拒绝
    {
        SegIndexEntries e2;
        e2.emplace_back(1, 32);
        e2.emplace_back(300, 4096);
        CHECK(seg_index_write(path, 1, e2, 256, &err));
        const int fd = io::open_rw(path.c_str());
        CHECK(fd >= 0);
        io::truncate(fd, sizeof(SegIndexHeader) + 4);   // 半个条目
        io::close(fd);
    }
    CHECK_MSG(!seg_index_read(path, 1, &out, &stride, &err),
              "被截断的边车必须被拒绝");

    // 空文件 → 拒绝
    {
        const int fd = io::open_rw(path.c_str());
        CHECK(fd >= 0);
        io::truncate(fd, 0);
        io::close(fd);
    }
    CHECK_MSG(!seg_index_read(path, 1, &out, &stride, &err),
              "空边车必须被拒绝");

    // 不存在的文件 → 拒绝（且不崩溃）
    CHECK_MSG(!seg_index_read(dir + "/nope.idx", 1, &out, &stride, &err),
              "不存在的边车必须返回 false 而不是崩溃");
}

// X4: 段滚动后应产生边车，且重启后仍可用于点查
//
// 这是索引的真正目的：重启后历史段的点查不再从段首扫。
void test_sidecar_survives_restart(const std::string& base) {
    const std::string dir = base + "/si_restart";
    std::error_code ec;
    clean_dir(dir);

    // 段容量必须远大于 kSegIndexStride(256) 条记录，否则每段只有 1 条索引项，
    // 索引等于没有——测试就测不出它是否被用上了。
    // 每条约 136 字节 → 256KB 段约装 1900 条 → 每段约 7 个索引项。
    WalOptions o;
    o.dir = dir;
    o.segment_capacity = 256 * 1024;
    std::vector<Lsn> lsns;
    {
        // 必须让第一个引擎析构后再开第二个：目录独占锁（见 dir_lock.h）
        // 会在同一目录上拒绝第二个实例。
        WalEngine wal(o);
        CHECK(wal.open().ok());
        for (int i = 0; i < 6000; ++i) {
            auto r = wal.append(RecordType::UPDATE, 1,
                                lsns.empty() ? kNullLsn : lsns.back(),
                                sbytes("payload-" + std::to_string(i) +
                                       std::string(80, 'x')));
            CHECK(r.ok());
            lsns.push_back(r.value());
        }
        CHECK(wal.flush(lsns.back()).ok());

        const size_t nseg = wal.segment_list().size();
        CHECK_MSG(nseg >= 3, "应滚动出多段，实际 " + std::to_string(nseg));

        // 已关闭的段应有边车，且每段应有多个索引项（否则索引无意义）
        for (uint64_t s = 0; s + 1 < nseg; ++s) {
            SegIndexEntries e;
            uint32_t stride = 0;
            std::string err;
            const std::string p = dir + "/" + seg_index_filename(s);
            CHECK_MSG(seg_index_read(p, s, &e, &stride, &err),
                      "段 " + std::to_string(s) + " 应有可用边车");
            CHECK_MSG(e.size() >= 3,
                      "段 " + std::to_string(s) + " 应有多个索引项，实际 " +
                          std::to_string(e.size()));
        }
    }

    // 重启：点查早期记录必须仍正确（这才是索引的价值所在）
    {
        WalEngine wal2(o);
        CHECK(wal2.open().ok());
        for (size_t i : {size_t(0), size_t(1), size_t(137), size_t(2000),
                         size_t(5500), lsns.size() - 1}) {
            const auto r = wal2.scan(lsns[i], lsns[i] + 1);
            CHECK_MSG(r.ok(), "点查 lsn " + std::to_string(lsns[i]) +
                                  " 应成功");
            CHECK_MSG(r.value().size() == 1,
                      "点查应恰好返回 1 条记录");
            if (!r.value().empty()) {
                CHECK_MSG(r.value()[0].header.lsn == lsns[i],
                          "返回的应是请求的那条记录");
            }
        }
        // 范围读也必须完整（跨多段）
        const auto rr = wal2.scan(lsns[500], lsns[5500]);
        CHECK_MSG(rr.ok(), "跨段范围读应成功");
        if (!rr.ok()) {
            std::fprintf(stderr, "range read error: %s\n", rr.error().c_str());
        } else {
            CHECK_MSG(rr.value().size() == 5000, "范围读应返回 5000 条");
        }

        // 索引必须**真的被用上**，而不只是恰好结果正确。
        //
        // 这是性能优化，禁用它不会改变任何返回值——所以只能靠读放大统计
        // 来观测。若这里 hits == 0，说明点查仍在从段首扫，Undo 的随机
        // 点查还是 O(段大小)。
        const auto st = wal2.read_stats();
        CHECK_MSG(st.hist_index_hits > 0,
                  "重启后点查应命中历史段索引（hits=" +
                      std::to_string(st.hist_index_hits) + "）");
    }
}

// X5: 边车损坏绝不能让 read_range 失败 —— 必须回退全扫
void test_corrupt_sidecar_does_not_break_reads(const std::string& base) {
    const std::string dir = base + "/si_fallback";
    std::error_code ec;
    clean_dir(dir);

    WalOptions o;
    o.dir = dir;
    o.segment_capacity = 256 * 1024;
    std::vector<Lsn> lsns;
    {
        WalEngine wal(o);
        CHECK(wal.open().ok());
        for (int i = 0; i < 6000; ++i) {
            auto r = wal.append(RecordType::UPDATE, 1,
                                lsns.empty() ? kNullLsn : lsns.back(),
                                sbytes("p" + std::to_string(i) +
                                       std::string(80, 'y')));
            CHECK(r.ok());
            lsns.push_back(r.value());
        }
        CHECK(wal.flush(lsns.back()).ok());
    }

    // 破坏所有边车
    int destroyed = 0;
    for (uint64_t s = 0; s < 20; ++s) {
        const std::string p = dir + "/" + seg_index_filename(s);
        if (!std::filesystem::exists(p)) continue;
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        f << "garbage-not-an-index";
        ++destroyed;
    }
    CHECK_MSG(destroyed > 0, "应至少破坏一个边车");

    // 重启：读取必须**全部正确**，只是变慢
    {
        WalEngine wal2(o);
        CHECK_MSG(wal2.open().ok(), "边车损坏不应阻止启动");
        const auto rr = wal2.scan(lsns[10], lsns[5490]);
        CHECK_MSG(rr.ok(), "边车损坏不应让读取失败");
        CHECK_MSG(rr.value().size() == 5480,
                  "边车损坏也不得改变读取结果");
        const auto one = wal2.scan(lsns[100], lsns[101]);
        CHECK_MSG(one.ok() && one.value().size() == 1, "点查仍须正确");
    }
}

}  // namespace

int main(int argc, char** argv) {
    const std::string base = (argc > 1) ? argv[1] : std::string("segidx_data");

    struct Case {
        const char* name;
        void (*fn)(const std::string&);
    };
    const Case cases[] = {
        {"sidecar_roundtrip", test_sidecar_roundtrip},
        {"seek", test_seek},
        {"corrupt_sidecar_rejected", test_corrupt_sidecar_rejected},
        {"sidecar_survives_restart", test_sidecar_survives_restart},
        {"corrupt_sidecar_does_not_break_reads",
         test_corrupt_sidecar_does_not_break_reads},
    };

    for (const Case& c : cases) {
        const int before = failures;
        c.fn(base);
        std::printf("  %-38s %s\n", c.name,
                    failures == before ? "ok" : "FAILED");
    }

    if (failures != 0) {
        std::fprintf(stderr, "SEG INDEX TESTS FAILED: %d checks\n", failures);
        return 1;
    }
    std::printf("SEG INDEX TESTS OK\n");
    return 0;
}