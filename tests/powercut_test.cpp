// powercut_test.cpp —— 断电级持久性验证（两进程、逐事件断电）
//
// 原理（配合 include/wal/wal_io.h 的「断电模拟层」）：
//
//   · 断电模拟：pwrite 只进影子页缓存（按路径键控的写序队列），fsync 才
//     真正落盘；预设的模拟事件（pwrite/fsync/truncate 全局计数）到达时
//     进程 _exit(70)——影子丢弃 = 未 fsync 的数据全部丢失，已 fsync 的
//     数据保留。这与断电的关键语义一致：write 成功 ≠ 持久。
//   · 两进程：断电必须发生在「另一个进程」里——影子在进程内存中，_exit
//     即丢弃；父进程随后以全新进程的身份重新打开目录，等价于重启。
//     子进程 = 本执行文件 + `child <crash_id>` 参数。
//   · 意图日志：子进程把事务的意向（W）与「commit() 已返回 Ok」（C）写进
//     一个**绕过模拟层**的旁路文件（CRT 句柄 + _commit/fsync），断电后
//     依然在磁盘上。C 是引擎对调用方持久性承诺的记录。
//   · 判据：对每一个断电点，重启后 recover() 必须成功，且——
//       - 任何页都不得出现 "AAAA"（abort 专属标记值：出现即未提交数据泄漏）
//       - 最后一条意图为 C 的页必须等于 C 的值（已提交数据绝不丢）
//       - 最后一条意图为 W（commit 在途被断电）的页，值只能是该意向值或
//         更早的已提交值（在途事务的结果本来就不确定，但绝不能出现第三种）
//
// ## 模型边界（解读结论必须知道，详见 wal_io.h 的偏差说明）
//
//   · 元数据操作（rename/unlink/truncate/目录项）在模型中立即持久——本测试
//     **证明不了**目录项持久性（POSIX 上引擎已调 fsync_dir；Windows 无
//     等价原语，属平台限制）。
//   · 无 torn write：整次写要么全在影子、要么完全不落盘。页级撕裂由
//     PageTrailer CRC 单独防御，段尾撕裂由段管理器单独防御。
//
// 事件总数在首次运行时由子进程自然完成测出；此后从 1 到总数逐点断电。
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "wal/buffer_pool.h"
#include "wal/wal_io.h"
#include "wal/checkpoint.h"
#include "wal/fault_injector.h"
#include "wal/transaction.h"
#include "wal/wal_engine.h"

using namespace wal;

#ifndef FAULT_INJECTOR
int main() {
    std::printf("POWERCUT TESTS SKIPPED "
                "(build with -DENABLE_FAULT_INJECTOR=ON)\n");
    return 0;
}
#else

namespace {

constexpr int kPages = 8;
constexpr int kTxns = 24;
constexpr int kExitCrash = 70;
const char* kInitial = "orig";   // 4 字节，与 update 的等长约束一致

// 4 字节定长提交值（update 的等长约束要求 old/new 等长）
std::string commit_value(int t) {
    char buf[8];
    std::snprintf(buf, sizeof(buf), "V%03d", t);
    return buf;
}

DataChange make_change(PageId page, const std::string& old_v,
                       const std::string& new_v) {
    DataChange c;
    c.page_id = page;
    c.offset_in_page = 0;
    c.old_value.assign(reinterpret_cast<const std::byte*>(old_v.data()),
                       reinterpret_cast<const std::byte*>(old_v.data()) +
                           old_v.size());
    c.new_value.assign(reinterpret_cast<const std::byte*>(new_v.data()),
                       reinterpret_cast<const std::byte*>(new_v.data()) +
                           new_v.size());
    return c;
}

// ---- 旁路意图日志（绕过断电模拟层，自身的持久性由显式 _commit 保证）----
class IntentLog {
public:
    explicit IntentLog(const std::string& path) {
#ifdef _WIN32
        fd_ = _open(path.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY,
                    _S_IREAD | _S_IWRITE);
#else
        fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
#endif
    }
    ~IntentLog() {
        if (fd_ >= 0) {
#ifdef _WIN32
            _close(fd_);
#else
            ::close(fd_);
#endif
        }
    }
    bool ok() const { return fd_ >= 0; }

    void write_line(const std::string& line) {
        if (fd_ < 0) return;
#ifdef _WIN32
        (void)_write(fd_, line.data(), static_cast<unsigned>(line.size()));
        (void)_commit(fd_);
#else
        (void)::write(fd_, line.data(), line.size());
        (void)::fsync(fd_);
#endif
    }
    // W：commit 之前记录意向；C：commit() 返回 Ok 之后确认
    void record_will(int page, const std::string& v) {
        write_line("W " + std::to_string(page) + " " + v + "\n");
    }
    void record_commit(int page, const std::string& v) {
        write_line("C " + std::to_string(page) + " " + v + "\n");
    }

    struct Entry {
        char kind;   // 'W' / 'C'
        int page;
        std::string value;
    };

    static std::vector<Entry> load(const std::string& path) {
        std::vector<Entry> out;
        std::FILE* f = std::fopen(path.c_str(), "rb");
        if (f == nullptr) return out;
        char line[128];
        while (std::fgets(line, sizeof(line), f) != nullptr) {
            if (line[0] != 'W' && line[0] != 'C') continue;
            int page = 0;
            char value[32] = {0};
            if (std::sscanf(line, "%c %d %15s", &line[0], &page, value) == 3) {
                out.push_back(Entry{line[0], page, value});
            }
        }
        std::fclose(f);
        return out;
    }

private:
    int fd_{-1};
};

// 子进程：跑工作负载，在第 crash_at 个模拟事件断电（或正常完成）。
int run_child(const std::string& base, uint64_t crash_at,
              const std::string& intent_path) {
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
    std::filesystem::create_directories(base, ec);

    // **先截断意图日志**：断电可能落在引擎初始化完成之前——那时上一轮
    // （或上一配置）残留的 C 记录会污染父进程核验，把「无检查点」的设计内
    // 拒绝误判成失败。
    {
        IntentLog reset(intent_path);
        if (!reset.ok()) return 2;
    }

    // 断电模拟必须先于引擎打开：目录锁、段文件、manifest、页文件的每一次
    // I/O 都要经过模型。
    wal::io::power_sim_enable(crash_at);

    WalEngine wal({base + "/wal"});
    if (!wal.open().ok()) {
        std::fprintf(stderr, "child: engine open failed\n");
        return 2;
    }
    auto store =
        std::unique_ptr<PageStore>(new FilePageStore(base + "/pages.dat"));
    BufferPool pool(std::move(store), BufferPoolOptions{8});

    // 初始页内容 + 起步检查点（recover 的硬前提）
    for (int p = 1; p <= kPages; ++p) {
        const auto ch =
            make_change(static_cast<PageId>(p), kInitial, kInitial);
        const auto lsn = wal.append(RecordType::UPDATE, 0, kNullLsn,
                                    encode_data_change(ch));
        if (!lsn.ok()) return 2;
        if (!wal.flush(lsn.value()).ok()) return 2;
        if (!apply_change(pool, ch, lsn.value(), false).ok()) return 2;
    }
    if (!pool.flush_dirty(wal).ok()) return 2;
    if (!create_checkpoint(wal, pool).ok()) return 2;

    IntentLog intent(intent_path);
    if (!intent.ok()) return 2;

    for (int t = 0; t < kTxns; ++t) {
        const PageId page = static_cast<PageId>(1 + (t % kPages));
        const bool will_abort = (t % 5 == 4);
        const std::string value = will_abort ? "AAAA" : commit_value(t);

        // 读-改-写：old_value 必须是页面**当前**值。写死初始值会让 abort
        // 的 undo 把陈旧 before-image 盖回同页早前已提交的值——那正是
        // transaction.h 明文禁止的无锁危险用法，不是引擎缺陷。
        std::string old_v(4, '\0');
        {
            const Result<Page*> pg = pool.fetch_page(page);
            if (!pg.ok()) return 2;
            old_v.assign(
                reinterpret_cast<const char*>(pg.value()->data.data()), 4);
            if (!pool.unpin_page(page).ok()) return 2;
        }
        auto tid = allocate_txn_id();
        if (!tid.ok()) return 2;
        Transaction txn(wal, pool, tid.value());
        if (!txn.begin().ok()) return 2;
        if (!txn.update(page, 0, old_v.data(), 4, value.data()).ok()) return 2;

        if (will_abort) {
            if (!txn.abort().ok()) return 2;
            if (t % 6 == 4) {
                if (!create_checkpoint(wal, pool).ok()) return 2;
            }
            continue;
        }

        intent.record_will(static_cast<int>(page), value);
        const Status st = txn.commit();
        if (!st.ok()) return 2;
        // commit 返回 Ok = 引擎已承诺持久。立即把承诺写进旁路日志（真实
        // I/O + _commit），随后的任何断电都抹不掉这条记录。
        intent.record_commit(static_cast<int>(page), value);
        if (t % 6 == 3) {
            if (!create_checkpoint(wal, pool).ok()) return 2;
        }
    }

    if (!create_checkpoint(wal, pool).ok()) return 2;

    // 工作负载完整跑完且未触发断电：报告事件总数，供父进程收敛
    std::FILE* f = std::fopen(intent_path.c_str(), "ab");
    if (f == nullptr) return 2;
    std::fprintf(f, "COMPLETE %llu\n",
                 static_cast<unsigned long long>(io::power_sim_event_count()));
    std::fclose(f);
    return 0;
}

// 父进程侧：以全新进程视角重启并核验一个断电点
void verify_after_crash(const std::string& data_dir,
                        const std::string& intent_path, uint64_t id,
                        int* failed) {
    const auto entries = IntentLog::load(intent_path);

    // 每页的期望：最后一条 C 的值；尾随 W 的页允许「意向值或更早已提交值」
    std::string expect[kPages];      // 最后确认的已提交值（无则 kInitial）
    std::string pending[kPages];     // 尾随 W 的意向值（空 = 无）
    bool confirmed[kPages] = {};
    for (const auto& e : entries) {
        const int idx = e.page - 1;
        if (idx < 0 || idx >= kPages) continue;
        if (e.kind == 'C') {
            expect[idx] = e.value;
            pending[idx].clear();
            confirmed[idx] = true;
        } else {   // 'W'
            pending[idx] = e.value;
        }
    }

    WalEngine wal({data_dir + "/wal"});
    const Status ost = wal.open();
    if (!ost.ok()) {
        std::fprintf(stderr, "crash %llu: reopen failed: %s\n",
                     static_cast<unsigned long long>(id),
                     ost.error().c_str());
        ++*failed;
        return;
    }
    auto store =
        std::unique_ptr<PageStore>(new FilePageStore(data_dir + "/pages.dat"));
    BufferPool pool(std::move(store), BufferPoolOptions{8});

    const auto rep = recover(wal, pool);
    if (!rep.ok()) {
        // 断电落在「初始检查点持久化之前」时，重开找不到检查点、恢复显式
        // 拒绝——这是设计内行为（L10）。此时意图日志必然还没有任何 C 记录
        // （WAL 连续前缀持久化：COMMIT durable 意味着更早的检查点 END 也
        // durable），引擎没有对任何调用方做过承诺，不算失败。
        const bool no_ckpt =
            rep.error().find("no checkpoint found") != std::string::npos;
        bool any_commit = false;
        for (const auto& e : entries) {
            if (e.kind == 'C') any_commit = true;
        }
        if (no_ckpt && !any_commit) return;
        std::fprintf(stderr, "crash %llu: recover failed: %s\n",
                     static_cast<unsigned long long>(id),
                     rep.error().c_str());
        ++*failed;
        return;
    }

    for (int p = 1; p <= kPages; ++p) {
        const Result<Page*> pg = pool.fetch_page(static_cast<PageId>(p));
        if (!pg.ok()) {
            std::fprintf(stderr, "crash %llu: page %d unreadable: %s\n",
                         static_cast<unsigned long long>(id), p,
                         pg.error().c_str());
            ++*failed;
            continue;
        }
        const std::string got(
            reinterpret_cast<const char*>(pg.value()->data.data()), 4);
        (void)pool.unpin_page(static_cast<PageId>(p));

        // 泄漏检查：AAAA 是 abort 专属标记，恢复后绝不可见
        if (got == "AAAA") {
            std::fprintf(stderr,
                         "crash %llu: LEAK page %d = \"AAAA\"（未提交数据"
                         "留在盘上）\n",
                         static_cast<unsigned long long>(id), p);
            ++*failed;
            continue;
        }
        const std::string committed =
            confirmed[p - 1] ? expect[p - 1] : std::string(kInitial);
        if (pending[p - 1].empty()) {
            // 无在途事务：页必须精确等于最后一次已提交值
            if (got != committed) {
                std::fprintf(stderr,
                             "crash %llu: page %d got \"%.4s\" want \"%s\""
                             "（已提交数据丢失）\n",
                             static_cast<unsigned long long>(id), p,
                             got.c_str(), committed.c_str());
                ++*failed;
            }
        } else {
            // commit 在途被断电：允许意向值（COMMIT 恰好已落盘）或更早
            // 已提交值（COMMIT 未落盘被 Undo），不允许第三种
            if (got != pending[p - 1] && got != committed) {
                std::fprintf(stderr,
                             "crash %llu: page %d got \"%.4s\" want "
                             "\"%s\"（已提交）或 \"%s\"（在途意向）\n",
                             static_cast<unsigned long long>(id), p,
                             got.c_str(), committed.c_str(),
                             pending[p - 1].c_str());
                ++*failed;
            }
        }
    }
}

int run_parent(const char* self_exe, const std::string& base) {
    const std::string intent_path = base + "/intent.txt";
    const std::string data_dir = base + "/workload";
    int checks_failed = 0;
    uint64_t total_events = 0;
    uint64_t crash_points = 0;

    for (uint64_t id = 1; id <= 100000; ++id) {
        std::string cmd = std::string("\"") + self_exe + "\" " + base +
                          " child " + std::to_string(id) + " " + intent_path;
#ifdef _WIN32
        cmd += " > nul 2>&1";
#else
        cmd += " > /dev/null 2>&1";
#endif
        const int rc = std::system(cmd.c_str());

        if (rc == 0) {
            // 正常完成：读出事件总数，测试收敛
            std::FILE* f = std::fopen(intent_path.c_str(), "rb");
            bool complete = false;
            if (f != nullptr) {
                char line[128];
                while (std::fgets(line, sizeof(line), f) != nullptr) {
                    unsigned long long n = 0;
                    if (std::sscanf(line, "COMPLETE %llu", &n) == 1) {
                        total_events = n;
                        complete = true;
                    }
                }
                std::fclose(f);
            }
            if (complete) {
                std::printf("  workload = %llu simulated events; %llu crash "
                            "points verified\n",
                            static_cast<unsigned long long>(total_events),
                            static_cast<unsigned long long>(crash_points));
                break;
            }
            std::fprintf(stderr, "child rc=0 without COMPLETE at id %llu\n",
                         static_cast<unsigned long long>(id));
            ++checks_failed;
            break;
        }

        if (rc == kExitCrash) {
            ++crash_points;
            verify_after_crash(data_dir, intent_path, id, &checks_failed);
            continue;
        }

        std::fprintf(stderr, "child abnormal exit %d at crash id %llu\n", rc,
                     static_cast<unsigned long long>(id));
        ++checks_failed;
        break;
    }

    if (total_events == 0) {
        std::fprintf(stderr,
                     "workload never completed — event accounting broken?\n");
        ++checks_failed;
    }
    if (checks_failed == 0) {
        std::printf("POWERCUT TESTS OK\n");
        return 0;
    }
    std::printf("POWERCUT TESTS FAILED: %d checks\n", checks_failed);
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string base =
        (argc > 1) ? argv[1] : std::string("powercut_data");
    if (argc > 3 && std::strcmp(argv[2], "child") == 0) {
        const uint64_t crash_at = std::strtoull(argv[3], nullptr, 10);
        return run_child(base + "/workload", crash_at, base + "/intent.txt");
    }
    return run_parent(argv[0], base);
}

#endif  // FAULT_INJECTOR
