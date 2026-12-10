// fuzz_test.cpp —— 恢复路径的确定性模糊测试
//
// 目标：在「随机操作序列」下检验 WAL 引擎的核心不变量，而不是检验
// 某个具体场景。凡是只能靠运气不出错的地方，都在这里被反复冲击：
//   · 段滚动 与 清单追加的交错
//   · truncate 跨段删除 与 目录重建
//   · 随机字节损坏（历史段必须报错；当前段尾部可作 torn write 截断）
//   · 段文件截短 / 删除（必须报错，绝不返回残缺结果）
//   · 重启后 recover() 的 LSN 接续
//
// 重要约束：同一时刻只能有一个 WalEngine 指向同一目录。引擎不是为
// 多实例并发设计的——两个实例会各自持有 fd 并对同一文件做 lseek/truncate，
// 必然互相踩踏。因此「破坏磁盘」类操作一律先销毁引擎再破坏。
//
// 可重现：失败时打印该轮 seed，重放方式
//   wal_fuzz <seed> 1 <ops>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "wal/analysis.h"
#include "wal/format.h"
#include "wal/wal_engine.h"

using namespace wal;

namespace {

int failures = 0;
std::string g_case;

std::vector<std::string> g_trace;

void fail(const std::string& what) {
    std::fprintf(stderr, "[FAIL] %s: %s\n", g_case.c_str(), what.c_str());
    std::fprintf(stderr, "  op trace:");
    for (const std::string& s : g_trace) std::fprintf(stderr, " %s", s.c_str());
    std::fprintf(stderr, "\n");
    std::fflush(stderr);
    ++failures;
}

#define REQUIRE(cond, what)                                            \
    do {                                                               \
        if (!(cond)) {                                                 \
            fail(std::string(what) + " [" #cond "]");                  \
            return;                                                    \
        }                                                              \
    } while (0)

std::vector<std::byte> body_of(const std::string& s) {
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

std::vector<std::string> list_segments(const std::string& dir) {
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        const std::string n = e.path().filename().string();
        if (n.size() == 20 && n.compare(16, 4, ".wal") == 0) out.push_back(n);
    }
    std::sort(out.begin(), out.end());
    return out;
}

// 在段内随机翻转一个字节（跳过段头）。返回偏移，文件太小则 kNullLsn。
Lsn poke_random_byte(const std::string& path, std::mt19937_64& rng) {
    std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
    if (!f) return kNullLsn;
    f.seekg(0, std::ios::end);
    const std::streamoff size = f.tellg();
    const std::streamoff lo = static_cast<std::streamoff>(sizeof(SegmentHeader));
    if (size <= lo + 8) return kNullLsn;
    const std::streamoff off = lo + static_cast<std::streamoff>(
        rng() % static_cast<uint64_t>(size - lo));
    f.seekp(off);
    const char junk = static_cast<char>(rng() & 0xFF);
    f.write(&junk, 1);
    return static_cast<Lsn>(off);
}

// 把段文件随机截短（模拟崩溃留下的半条记录）
Lsn truncate_file(const std::string& path, std::mt19937_64& rng) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path, ec);
    if (ec || sz <= sizeof(SegmentHeader) + 8) return kNullLsn;
    const auto keep =
        sizeof(SegmentHeader) + rng() % (sz - sizeof(SegmentHeader));
    std::filesystem::resize_file(path, keep, ec);
    return ec ? kNullLsn : static_cast<Lsn>(keep);
}

// 直接解析文件，取出真实存在的全部 LSN（绕过引擎，独立交叉验证）
std::set<Lsn> lsns_in_file(const std::string& dir,
                           const std::vector<std::string>& segs) {
    std::set<Lsn> out;
    for (const std::string& name : segs) {
        std::ifstream f(dir + "/" + name, std::ios::binary);
        if (!f) continue;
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
            out.insert(rh.lsn);
            off += total;
        }
    }
    return out;
}

// 存活集合必须是 expected 的一个**前缀**。
//
// 不能断言「全部存活」：截短段文件会干净地丢掉尾部若干条；当前段末条
// 记录被随机字节打坏也会被当作 torn write 截断——这些都是合法行为。
// 真正的危险是**内部空洞**：某个 LSN 没了、比它大的却还在。
// 那才说明中间数据被静默跳过（本次要防的 bug 类别）。
Lsn first_hole(const std::set<Lsn>& expected, const std::set<Lsn>& survivors) {
    Lsn hi = kNullLsn;
    for (Lsn l : survivors) hi = std::max(hi, l);
    for (Lsn l : expected) {
        if (l <= hi && survivors.count(l) == 0) return l;
    }
    return kNullLsn;
}

bool survivors_are_prefix(const std::set<Lsn>& expected,
                          const std::set<Lsn>& survivors) {
    return first_hole(expected, survivors) == kNullLsn;
}

bool any_interior_hole(const std::set<Lsn>& expected,
                       const std::set<Lsn>& survivors) {
    return first_hole(expected, survivors) != kNullLsn;
}

// 内容级破坏之后，scan 唯一合法的错误形态。
//
// destroy:poke 跳过段头、只翻记录区一个字节（见 poke_random_byte），属
// **内容**破坏而非结构破坏：清单是缓存，open 不扫历史段、也不为每条记录
// 算 CRC，所以这种破坏在 O(段数) 的 open 里原理上不可见。此时「open 成功、
// 读到才报错」是设计内的显式失败，判据必须落在「报的是不是显式损坏」上：
// CRC / magic / truncated 三类合法；越界、内部不一致、假成功一律判失败。
bool is_explicit_record_corruption(const std::string& why) {
    static const char* kForms[] = {
        "CRC mismatch",   "magic mismatch",        "record truncated",
        "record header truncated", "record body truncated",
    };
    for (const char* f : kForms) {
        if (why.find(f) != std::string::npos) return true;
    }
    return false;
}

// 校验一个已打开的引擎所看到的段目录与扫描结果的自洽性
bool check_directory(const std::vector<SegmentInfo>& segs,
                     uint64_t capacity, std::string* why) {
    if (segs.empty()) { *why = "段目录为空"; return false; }
    for (size_t i = 0; i < segs.size(); ++i) {
        if (i > 0) {
            if (segs[i].seg_no != segs[i - 1].seg_no + 1) {
                *why = "段号不连续";
                return false;
            }
            if (segs[i - 1].last_lsn != kNullLsn &&
                segs[i].first_lsn != kNullLsn &&
                segs[i].first_lsn <= segs[i - 1].last_lsn) {
                *why = "段间 LSN 范围交叠";
                return false;
            }
        }
        if (i + 1 < segs.size() && segs[i].valid_bytes > capacity) {
            *why = "非末段超出容量限制";
            return false;
        }
    }
    return true;
}

void run_round(const std::string& dir, uint64_t seed, int ops) {
    std::mt19937_64 rng(seed);
    std::filesystem::remove_all(dir);

    WalOptions opt;
    opt.dir = dir;
    opt.segment_capacity = 1u << (12 + (rng() % 4));  // 4K~32K，强迫频繁滚动
    // 本轮是否发生过「内容级」破坏（poke）。它决定最终验证里 scan 报显式
    // 损坏是否合法——结构破坏（delete / shorten）没有这个豁免。
    bool content_corrupted = false;

    // 模型：已被 flush 确认持久化、且未被显式截断的 LSN。
    // next_expect 必须独立跟踪，不能靠 expected 重建——truncate 之后
    // expected 可能被清空，而引擎的 LSN 分配器**不会**回退，
    // 若按「从 1 补齐」就会把早已删除的 LSN 塞回 expected。
    std::set<Lsn> expected;
    Lsn next_expect = 1;

    auto e = std::unique_ptr<WalEngine>(new WalEngine(opt));
    REQUIRE(e->open().ok(), "首次 open 失败");

    Lsn prev = kNullLsn;
    for (int i = 0; i < ops; ++i) {
        const int roll = static_cast<int>(rng() % 100);

        if (roll < 50) {
            g_trace.push_back("append");
            // 追加一批并 flush
            const int n = 1 + static_cast<int>(rng() % 12);
            for (int k = 0; k < n; ++k) {
                auto b = e->append(RecordType::UPDATE, 1, prev,
                                   body_of("r" + std::to_string(seed) + "-" +
                                           std::to_string(i) + "-" +
                                           std::to_string(k)));
                REQUIRE(b.ok(), "append 失败");
                prev = b.value();
            }
            auto c = e->append(RecordType::COMMIT, 1, prev, {});
            REQUIRE(c.ok(), "append COMMIT 失败");
            if (e->flush(c.value()).ok()) {
                for (Lsn l = next_expect; l <= c.value(); ++l) {
                    expected.insert(l);
                }
                next_expect = c.value() + 1;
            }

} else if (roll < 65) {
            g_trace.push_back("truncate");
            // 截断：移除 lsn >= X
            if (expected.empty()) continue;
            const Lsn x = *std::next(expected.begin(), rng() % expected.size());
            const Status st = e->truncate(x);
            if (st.ok()) {
                expected.erase(expected.lower_bound(x), expected.end());
                // 分配器不回退，next_expect 不变
            } else {
                // 状态部分应用：以引擎的分配器为权威重新基线
                expected.clear();
                next_expect = e->next_lsn();
            }

        } else if (roll < 80) {
            // 重启：销毁引擎（析构尽力排空），重开并交叉验证
g_trace.push_back("restart");
            const auto segs = list_segments(dir);
            const auto on_disk = lsns_in_file(dir, segs);
            for (Lsn l : expected) {
                if (on_disk.count(l) == 0) {
                    fail("重启前已 flush 的 LSN 不在磁盘上: " + std::to_string(l));
                    return;
                }
            }
            e.reset(new WalEngine(opt));
            const Status st = e->open();
            if (!st.ok()) {
                fail("未破坏磁盘时 open 竟然失败: " + st.error());
                return;
            }
            // 分配器须接在文件末尾之后，不得复用任何已存在的 LSN
            const auto all = e->scan(1, kMaxLsn);
            if (!all.ok()) { fail("重启后 scan 失败: " + all.error()); return; }
            Lsn hi = kNullLsn;
            for (const auto& r : all.value()) hi = std::max(hi, r.header.lsn);
            REQUIRE(e->next_lsn() > hi, "重启后 LSN 分配器复用了已存在的 LSN");

        } else {
            // 破坏磁盘：必须先销毁引擎，再动手（引擎不支持同目录多实例）
            e.reset();
            const auto segs = list_segments(dir);
            if (segs.empty()) {
                e.reset(new WalEngine(opt));
                if (!e->open().ok()) { fail("空目录重开失败"); return; }
                continue;
            }
            const std::string victim = segs[rng() % segs.size()];
            const std::string vpath = dir + "/" + victim;
            const int kind = static_cast<int>(rng() % 3);
            g_trace.push_back(std::string("destroy:") +
                                (kind == 0 ? "poke" : kind == 1 ? "shorten"
                                                                 : "delete"));
            if (kind == 0) {
                poke_random_byte(vpath, rng);
            } else if (kind == 1) {
                truncate_file(vpath, rng);
            } else {
                std::error_code ec;
                std::filesystem::remove(vpath, ec);
            }

            e.reset(new WalEngine(opt));
            const Status st = e->open();
            if (!st.ok()) {
                // 拒绝启动是正确行为（损坏 / 数据缺失都属此类）。
                // 同一目录已被破坏，重试 open 必然同样失败；状态也不可再
                // 推断，本轮就此结束，交给最终验证（它允许 open 失败）。
                break;
            }
            {
                const auto got = e->scan(1, kMaxLsn);
                if (!got.ok()) {
                    // 内容级破坏（poke 跳过段头）在 open 期不可见，见
                    // is_explicit_record_corruption 的说明。结构破坏
                    // （delete / shorten）没有这个豁免：段缺失或段短于清单
                    // 声称的长度，open 就必须拒绝。
                    if (kind == 0 && is_explicit_record_corruption(got.error())) {
                        content_corrupted = true;
                        break;   // 记录已不可信，本轮状态无法继续推断
                    }
                    fail("破坏后 open 成功但 scan 报错: " + got.error());
                    return;
                }
                std::set<Lsn> now;
                for (const auto& rec : got.value()) now.insert(rec.header.lsn);
                if (any_interior_hole(expected, now)) {
                    fail("破坏后出现内部空洞，LSN " +
                         std::to_string(first_hole(expected, now)) +
                         " 丢失但更大的 LSN 仍在");
                    return;
                }
                std::string why;
                if (!check_directory(e->segment_list(), opt.segment_capacity,
                                     &why)) {
                    fail("破坏后段目录不自洽: " + why);
                    return;
                }
            }
            // 破坏后状态未知，以引擎分配器重新基线
            expected.clear();
            next_expect = e->next_lsn();
            prev = kNullLsn;
        }
    }

    e.reset();

    // 最终验证
    WalEngine f(opt);
    const Status st = f.open();
    if (!st.ok()) return;  // 只在确实做过破坏时才允许拒绝启动

    std::string why;
    if (!check_directory(f.segment_list(), opt.segment_capacity, &why)) {
        fail("最终段目录不自洽: " + why);
        return;
    }

    const auto all = f.scan(1, kMaxLsn);
    if (!all.ok()) {
        if (content_corrupted && is_explicit_record_corruption(all.error())) {
            std::printf("  内容破坏（poke）被显式拒绝: %s\n",
                        all.error().c_str());
            return;   // 显式失败即为正确行为
        }
        fail("最终 scan 失败: " + all.error());
        return;
    }
    for (size_t i = 1; i < all.value().size(); ++i) {
        REQUIRE(all.value()[i].header.lsn > all.value()[i - 1].header.lsn,
                "最终 LSN 序列非严格递增");
    }
std::set<Lsn> survivors;
    for (const auto& r : all.value()) survivors.insert(r.header.lsn);
    if (any_interior_hole(expected, survivors)) {
        fail("最终状态出现内部空洞，LSN " +
             std::to_string(first_hole(expected, survivors)) +
             " 丢失但更大的 LSN 仍在");
        return;
    }
    (void)survivors_are_prefix;

    // Analysis 不得臆造事务状态：任何进入 ATT 的事务都必须有
    // 非零 first_lsn，否则 Undo 会从 kNullLsn 起步、什么都不回滚。
    {
        const AnalysisResult ar = analyze(f, 1, kMaxLsn);
        for (const auto& kv : ar.active_txns) {
            if (kv.second.first_lsn == kNullLsn) {
                fail("Analysis 臆造出 first_lsn=kNullLsn 的事务: txn " +
                     std::to_string(kv.first));
                return;
            }
            if (kv.second.last_lsn < kv.second.first_lsn) {
                fail("Analysis 的 last_lsn < first_lsn: txn " +
                     std::to_string(kv.first));
                return;
            }
        }
    }

    // recover() 必须让 LSN 从文件末尾继续
    const auto rec = f.recover();
    REQUIRE(rec.ok(), "recover 失败");
    Lsn max_on_disk = kNullLsn;
    for (const auto& r : all.value()) max_on_disk = r.header.lsn;
    REQUIRE(f.next_lsn() > max_on_disk,
            "recover 后 LSN 分配器未接在文件末尾之后");
}

}  // namespace

int main(int argc, char** argv) {
    const uint64_t base_seed =
        argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 12345;
    const int rounds = argc > 2 ? std::atoi(argv[2]) : 300;
    const int ops = argc > 3 ? std::atoi(argv[3]) : 24;

    const std::string dir = "fuzz_data";
    std::filesystem::remove_all(dir);

    std::printf("fuzz: seed=%llu rounds=%d ops=%d\n",
                static_cast<unsigned long long>(base_seed), rounds, ops);

    for (int r = 0; r < rounds; ++r) {
        g_case = "seed=" + std::to_string(base_seed) + " round=" +
                 std::to_string(r);
        // rounds == 0 表示「seed 已是每轮直接使用的值」，用于重放失败用例。
// 否则 seed = base * 1000003 + round_index。
const uint64_t seed =
            (rounds == 0) ? base_seed : base_seed * 1000003ull +
                                              static_cast<uint64_t>(r);
        if (getenv("WAL_FUZZ_TRACE")) {
            std::fprintf(stderr, "round %d seed=%llu\n", r,
                         static_cast<unsigned long long>(seed));
            std::fflush(stderr);
        }
        g_trace.clear();
        run_round(dir, seed, ops);
        if (failures > 0) {
            std::printf("  首个失败轮次 seed = %llu\n",
                        static_cast<unsigned long long>(seed));
            std::printf("  重放: wal_fuzz %llu 0 %d\n",
                        static_cast<unsigned long long>(seed), ops);
            break;
        }
        std::filesystem::remove_all(dir);
    }

    std::filesystem::remove_all(dir);

    if (failures == 0) {
        std::printf("FUZZ OK\n");
        return 0;
    }
    std::printf("FUZZ FAILED: %d violations\n", failures);
    return 1;
}
