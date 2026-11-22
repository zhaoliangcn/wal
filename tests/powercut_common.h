// powercut_common.h —— 断电 / 撕裂测试的共享构件
//
// powercut_test.cpp（默认模型）与 torn_test.cpp（注入撕裂）共用同一份
// 工作负载与核验骨架。两者必须测**同一件事**，只在两处分叉：
//   · 故障模型：power_sim_enable  vs  power_sim_enable_torn；
//   · 判据宽严：VerifyPolicy::allow_explicit_corruption。
// 共享的理由很实际——若工作负载各写一份，两边的结论就无法互相参照。
//
// 判据的哲学（与项目「显式失败」一致）：
//   · **允许**显式失败：页 CRC 失败、段头/记录 CRC 失败、manifest 损坏后
//     拒绝启动。引擎报错退出是正确行为，不是测试失败。
//   · **绝不允许**静默损坏：恢复成功却读出半新半旧的值、或已提交数据
//     悄悄变回旧值、或未提交数据（AAAA）出现在盘上。
// 撕裂注入要抓的正是后者——显式失败已被 powercut 覆盖，静默损坏没有。
#pragma once

#ifdef FAULT_INJECTOR

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "wal/buffer_pool.h"
#include "wal/checkpoint.h"
#include "wal/transaction.h"
#include "wal/wal_engine.h"
#include "wal/wal_io.h"

namespace waltest {

using namespace wal;   // 仅在本命名空间内，不污染包含方

constexpr int kPages = 8;
constexpr int kTxns = 24;
constexpr int kExitCrash = 70;
inline constexpr const char* kInitial = "orig";   // 4 字节，与等长更新一致

// 4 字节定长提交值（update 的等长约束要求 old/new 等长）
inline std::string commit_value(int t) {
    char buf[8];
    std::snprintf(buf, sizeof(buf), "V%03d", t);
    return buf;
}

inline DataChange make_change(PageId page, const std::string& old_v,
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

// 故障模型的选择。默认（全 false）= 与 powercut_test 引入时完全一致。
struct TornSpec {
    bool enabled{false};
    uint64_t seed{1};
    size_t fixed_prefix{0};   // >0 = 钉死前缀长度（边界扫描）
};

// 元数据丢失模型（roadmap 1.2）。enabled 时 rename / unlink / 新建文件都
// 记入「未持久目录项表」，只有 fsync_dir 才清算；断电时逆序撤销。
struct MetaSpec {
    bool enabled{false};
    // 把 fsync_dir 一律当空操作：量化「Windows kUnsupported / 漏刷目录」
    // 的最坏后果（设计上不属于「必须通过」的口径，见 meta_test.cpp）。
    bool ignore_dir_sync{false};
};

// 一次子进程运行的完整规格：故障模型 + 工作负载形状。
//
// 工作负载形状也必须显式传下去，否则「父进程以为在测滚动/回收，子进程
// 其实只跑了单段」这种半新半旧的状态没人能发现。
struct RunSpec {
    TornSpec torn;
    MetaSpec meta;
    // 单段字节容量（0 = 引擎默认 64MB）。meta 模式用小容量强制段滚动，
    // 才能覆盖「新段创建 + 清单追加 + 边车 rename」。
    uint64_t segment_capacity{0};
    // 每个检查点之后做一次段回收（discard_before）——这是唯一会触发
    // unlink 与「清单 rename 覆盖已存在目标」的路径。
    bool exercise_discard{false};
};

// 子进程：跑工作负载，在第 crash_at 个模拟事件断电（或正常完成）。
// 返回 0 = 正常跑完（已把事件总数写进意图日志），kExitCrash = 断电。
inline int run_child(const std::string& base, uint64_t crash_at,
                     const std::string& intent_path, const RunSpec& spec) {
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
    if (spec.meta.enabled) {
        wal::io::power_sim_enable_meta(crash_at, spec.meta.ignore_dir_sync);
    } else if (spec.torn.enabled) {
        wal::io::power_sim_enable_torn(crash_at, spec.torn.seed,
                                       spec.torn.fixed_prefix);
    } else {
        wal::io::power_sim_enable(crash_at);
    }

    WalOptions wopt;
    wopt.dir = base + "/wal";
    wopt.segment_capacity = spec.segment_capacity;
    WalEngine wal(wopt);
    if (!wal.open().ok()) {
        std::fprintf(stderr, "child: engine open failed\n");
        return 2;
    }
    auto store =
        std::unique_ptr<PageStore>(new FilePageStore(base + "/pages.dat"));
    BufferPool pool(std::move(store), BufferPoolOptions{8});

    // 回收是唯一会产生 unlink + 「清单 rename 覆盖已存在目标」的操作。
    // 水位取「刚做完检查点后的 durable LSN」：检查点已刷完脏页、ATT/DPT
    // 自包含，比它更老的整段对它没有用处。
    auto maybe_reclaim = [&](const char* why) -> bool {
        if (!spec.exercise_discard) return true;
        const Lsn wm = wal.durable_lsn();
        if (wm <= 1) return true;
        const auto r = wal.discard_before(wm);
        if (!r.ok()) {
            // 回收失败不静默跳过：静默会让「工作负载其实没覆盖 unlink」
            // 这件事伪装成通过。
            std::fprintf(stderr, "child: discard_before(%llu) failed at %s: %s\n",
                         static_cast<unsigned long long>(wm), why,
                         r.error().c_str());
            return false;
        }
        return true;
    };

    // 初始页内容 + 起步检查点（recover 的硬前提）
    for (int p = 1; p <= kPages; ++p) {
        const auto ch = make_change(static_cast<PageId>(p), kInitial, kInitial);
        const auto lsn = wal.append(RecordType::UPDATE, 0, kNullLsn,
                                    encode_data_change(ch));
        if (!lsn.ok()) return 2;
        if (!wal.flush(lsn.value()).ok()) return 2;
        if (!apply_change(pool, ch, lsn.value(), false).ok()) return 2;
    }
    if (!pool.flush_dirty(wal).ok()) return 2;
    if (!create_checkpoint(wal, pool).ok()) return 2;
    if (!maybe_reclaim("init")) return 2;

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
                if (!maybe_reclaim("abort-ckpt")) return 2;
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
            if (!maybe_reclaim("txn-ckpt")) return 2;
        }
    }

    if (!create_checkpoint(wal, pool).ok()) return 2;
    if (!maybe_reclaim("final")) return 2;

    // 工作负载完整跑完且未触发断电：报告事件总数，供父进程收敛
    std::FILE* f = std::fopen(intent_path.c_str(), "ab");
    if (f == nullptr) return 2;
    std::fprintf(f, "COMPLETE %llu\n",
                 static_cast<unsigned long long>(io::power_sim_event_count()));
    std::fclose(f);
    return 0;
}

struct VerifyPolicy {
    // torn 模式置 true：允许「显式损坏」——页/段/清单校验失败后引擎报错。
    // 无论是否允许，静默的半新半旧一律判失败。
    bool allow_explicit_corruption{false};
    // **页级撕裂是否豁免**。doublewrite 落地后 torn 用例必须置 false：
    // 页撕裂要么被 staging 镜像修复、要么被 redo 覆盖，再出现「页读不出来」
    // 就是缺陷（§12.6）。与上一项分开是有意的——撕裂落在段头 / 清单 / 记录
    // 中部时，引擎显式拒绝启动仍然是正确行为，不该让这条门禁误伤它。
    bool allow_page_corruption{true};
};

struct Stats {
    uint64_t crash_points{0};
    uint64_t recover_ok{0};
    uint64_t recover_no_checkpoint{0};
    uint64_t recover_explicit_corruption{0};
    // 显式损坏再按来源分开：页撕裂 vs 其它（段头 / 记录 / 清单）。
    // 这个区分是结论的关键——页撕裂后无法重做是**已知限制**（redo 是
    // 物理部分覆盖，必须先读旧页），而 WAL 记录中部损坏会丢掉已提交
    // 数据，那是缺陷。两者混在一起报「显式损坏 39 次」说明不了任何事。
    uint64_t recover_explicit_page{0};
    uint64_t recover_explicit_other{0};
    uint64_t open_explicit_corruption{0};
    uint64_t pages_verified{0};
    uint64_t pages_unreadable{0};
    // 由 doublewrite staging 修复回来的页数（§12.6）。撕裂注入下必须 > 0，
    // 否则「零显式损坏」可能只是没走到修复路径——两个数字要一起看。
    uint64_t pages_repaired{0};
};

// 错误文本是否明确指向「数据损坏」（= 项目设计内的显式失败）。
// 刻意只认这几种措辞：若引擎用别的错误（内部断言、越界、IO 失败）退出，
// 那是缺陷，不该被"允许显式失败"这条豁免掉。
inline bool is_explicit_corruption(const std::string& err) {
    static const char* kMarkers[] = {
        "is corrupt",          // FilePageStore 的页损坏
        "checksum mismatch",   // 页尾块 CRC
        "CRC mismatch",        // 段记录 CRC
        "magic mismatch",      // 段头 / 记录 magic
        "cannot be trusted",   // 页损坏的补充说明
        "segment header",      // 段头不合法
    };
    for (const char* m : kMarkers) {
        if (err.find(m) != std::string::npos) return true;
    }
    return false;
}

// 错误是否来自页槽位校验（而非段 / 清单）。FilePageStore 的措辞是
// "page N is corrupt: trailer magic/checksum mismatch"。
inline bool is_page_corruption(const std::string& err) {
    return err.find("is corrupt") != std::string::npos &&
           err.find("page ") != std::string::npos;
}

// 父进程侧：以全新进程视角重启并核验一个断电点
inline void verify_after_crash(const std::string& data_dir,
                               const std::string& intent_path, uint64_t id,
                               const VerifyPolicy& policy, Stats* stats,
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
    bool any_commit = false;
    for (const auto& e : entries) {
        if (e.kind == 'C') any_commit = true;
    }

    WalEngine wal({data_dir + "/wal"});
    const Status ost = wal.open();
    if (!ost.ok()) {
        // 断电落在引擎建目录/建清单的过程中：open 显式拒绝是设计内行为。
        // 但若调用方已收到过 commit 承诺，打不开就是真丢失。
        //
        // torn 模式例外：撕裂可能把段头 / 清单的校验和打坏，open 报
        // 「CRC mismatch / header 不合法」并拒绝启动 —— 这是「显式失败」
        // 而非静默损坏，符合项目哲学，单独计数。**其他**错误（内部断言、
        // 越界）绝不豁免。
        if (policy.allow_explicit_corruption &&
            is_explicit_corruption(ost.error())) {
            ++stats->open_explicit_corruption;
            return;
        }
        if (policy.allow_explicit_corruption && !any_commit) return;
        std::fprintf(stderr, "crash %llu: reopen failed: %s\n",
                     static_cast<unsigned long long>(id),
                     ost.error().c_str());
        ++*failed;
        return;
    }
    FilePageStore* fstore = new FilePageStore(data_dir + "/pages.dat");
    auto store = std::unique_ptr<PageStore>(fstore);
    BufferPool pool(std::move(store), BufferPoolOptions{8});

    // 修复计数在**所有** return 分支上都要累加（恢复失败前可能已经修过页），
    // 用 RAII 而不是在每个 return 前手写。
    //
    // **必须声明在 pool 之后**：RAII 逆序析构，若声明在前面，它的析构会跑在
    // `pool`（→ `FilePageStore`）已经释放之后，`repaired_pages()` 就是在读
    // 已释放对象。这个错误在 Release 下只是偶尔段错误（刚释放的内存往往还
    // 可读），ASan 下必现 heap-use-after-free。
    struct RepairTally {
        const FilePageStore* store;
        Stats* stats;
        ~RepairTally() {
            if (store != nullptr && stats != nullptr) {
                stats->pages_repaired += store->repaired_pages();
            }
        }
    } tally{fstore, stats};

    const auto rep = recover(wal, pool);
    if (!rep.ok()) {
        // 断电落在「初始检查点持久化之前」时，重开找不到检查点、恢复显式
        // 拒绝——这是设计内行为（L10）。此时意图日志必然还没有任何 C 记录
        // （WAL 连续前缀持久化：COMMIT durable 意味着更早的检查点 END 也
        // durable），引擎没有对任何调用方做过承诺，不算失败。
        const bool no_ckpt =
            rep.error().find("no checkpoint found") != std::string::npos;
        if (no_ckpt && !any_commit) {
            ++stats->recover_no_checkpoint;
            return;
        }
        // torn 模式：撕裂可能把页/段/清单的校验和打坏，引擎据此显式报错
        // 拒绝恢复——这是正确的「显式失败」，不算失败。但**有已提交记录
        // 却以别的原因失败**是真缺陷。
        if (policy.allow_explicit_corruption &&
            is_explicit_corruption(rep.error())) {
            ++stats->recover_explicit_corruption;
            if (is_page_corruption(rep.error())) {
                ++stats->recover_explicit_page;
                if (!policy.allow_page_corruption) {
                    std::fprintf(stderr,
                                 "crash %llu: 页撕裂未被 doublewrite 修复"
                                 "（§12.6 门禁）: %s\n",
                                 static_cast<unsigned long long>(id),
                                 rep.error().c_str());
                    ++*failed;
                }
            } else {
                ++stats->recover_explicit_other;
            }
            return;
        }
        std::fprintf(stderr, "crash %llu: recover failed: %s\n",
                     static_cast<unsigned long long>(id),
                     rep.error().c_str());
        ++*failed;
        return;
    }
    ++stats->recover_ok;

    for (int p = 1; p <= kPages; ++p) {
        const Result<Page*> pg = pool.fetch_page(static_cast<PageId>(p));
        if (!pg.ok()) {
            // torn 模式：槽位被撕裂 → 页尾块 CRC 失败。这正是设计内的
            // 显式失败（绝不允许静默补零或半新半旧）。必须是「损坏」类
            // 错误才豁免；其他错误照旧判失败。
            if (policy.allow_explicit_corruption &&
                is_explicit_corruption(pg.error())) {
                ++stats->pages_unreadable;
                if (!policy.allow_page_corruption) {
                    std::fprintf(stderr,
                                 "crash %llu: page %d 读不出且未被 doublewrite "
                                 "修复（§12.6 门禁）: %s\n",
                                 static_cast<unsigned long long>(id), p,
                                 pg.error().c_str());
                    ++*failed;
                }
                continue;
            }
            std::fprintf(stderr, "crash %llu: page %d unreadable: %s\n",
                         static_cast<unsigned long long>(id), p,
                         pg.error().c_str());
            ++*failed;
            continue;
        }
        const std::string got(
            reinterpret_cast<const char*>(pg.value()->data.data()), 4);
        (void)pool.unpin_page(static_cast<PageId>(p));
        ++stats->pages_verified;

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

// ---- 驱动（父进程）-------------------------------------------------------

struct ParentOptions {
    // 故障模型 + 工作负载形状。子进程必须拿到与父进程**完全一致**的一份，
    // 否则父进程以为在测滚动/回收、子进程其实跑的是另一套。
    RunSpec spec;
    VerifyPolicy policy;
    // 非空时，从主循环的断电点里**均匀取** sweep_id_count 个，按每个前缀
    // 长度各跑一遍——钉死前缀做边界扫描（撕裂落在哪里最危险，单靠随机
    // 前缀覆盖不到）。均匀取点而不是取前 N 个：前若干个事件全在引擎
    // 初始化阶段（还没有任何已提交事务），那样扫完只验证了「建库时被
    // 撕裂」，覆盖不到提交路径。
    std::vector<size_t> sweep_prefixes;
    size_t sweep_id_count{8};
};

// 子进程命令行尾部用**自描述的 key=value**，不用位置参数。
//
// 位置参数一旦错位就会静默测错东西：roadmap 1.1 实际踩过一次——把 argv[4]
// （意图日志路径）当成 torn seed 读，得到 0，于是 argv[5] 的 seed 被当成
// fixed_prefix 夹到 n-1，所有断电点都只撕裂最后 1 字节，测试全绿但什么都
// 没测到。key=value 让「以后增删字段」不会移动已有字段的含义。
inline std::string spec_args(const RunSpec& s) {
    return "torn=" + std::to_string(s.torn.enabled ? 1 : 0) +
           " seed=" + std::to_string(s.torn.seed) +
           " prefix=" + std::to_string(s.torn.fixed_prefix) +
           " meta=" + std::to_string(s.meta.enabled ? 1 : 0) +
           " ignoredirsync=" + std::to_string(s.meta.ignore_dir_sync ? 1 : 0) +
           " cap=" + std::to_string(s.segment_capacity) +
           " discard=" + std::to_string(s.exercise_discard ? 1 : 0);
}

inline bool read_kv(const char* arg, const char* key, uint64_t* out) {
    const size_t n = std::strlen(key);
    if (std::strncmp(arg, key, n) != 0 || arg[n] != '=') return false;
    *out = std::strtoull(arg + n + 1, nullptr, 10);
    return true;
}

inline void parse_spec_args(int argc, char** argv, RunSpec* s) {
    for (int i = 5; i < argc; ++i) {   // [1]=base [2]=child [3]=id [4]=intent
        uint64_t v = 0;
        if (read_kv(argv[i], "torn", &v)) {
            s->torn.enabled = v != 0;
        } else if (read_kv(argv[i], "seed", &v)) {
            s->torn.seed = (v == 0) ? 1 : v;
        } else if (read_kv(argv[i], "prefix", &v)) {
            s->torn.fixed_prefix = static_cast<size_t>(v);
        } else if (read_kv(argv[i], "meta", &v)) {
            s->meta.enabled = v != 0;
        } else if (read_kv(argv[i], "ignoredirsync", &v)) {
            s->meta.ignore_dir_sync = v != 0;
        } else if (read_kv(argv[i], "cap", &v)) {
            s->segment_capacity = v;
        } else if (read_kv(argv[i], "discard", &v)) {
            s->exercise_discard = v != 0;
        }
    }
}

// 起一个子进程跑工作负载。
inline int run_one_child(const char* self_exe, const std::string& base,
                         uint64_t id, const RunSpec& spec) {
    std::string cmd = std::string("\"") + self_exe + "\" " + base + " child " +
                      std::to_string(id) + " " + base + "/intent.txt " +
                      spec_args(spec);
#ifdef _WIN32
    cmd += " > nul 2>&1";
    return std::system(cmd.c_str());
#else
    cmd += " > /dev/null 2>&1";
    const int status = std::system(cmd.c_str());
    // POSIX 的 system() 返回的是 wait status，不是子进程退出码。
    // 子进程 _exit(70) 在父进程看来是 17920（70 << 8）；若把它直接与
    // kExitCrash 比较，每一次**预期断电**都会被判成「异常退出」，于是
    // 断电点计数恒为 0、恢复校验一次都不跑。Windows CRT 的 system()
    // 直接返回退出码，所以这个差异只在 POSIX 上暴露（CI 的断电模拟
    // 只在 Windows 上跑，缺陷因此长期隐藏）。
    if (status == -1) return -1;                  // fork/exec 未起来
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    // 被信号杀死的是真崩溃，保留「异常退出」语义（128+N 不等于 70）。
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return status;
#endif
}

// 子进程入口的公共解析：argc/argv 来自 main。
inline int child_main(const std::string& base, int argc, char** argv) {
    const uint64_t crash_at = std::strtoull(argv[3], nullptr, 10);
    RunSpec spec;
    parse_spec_args(argc, argv, &spec);
    return run_child(base + "/workload", crash_at, base + "/intent.txt", spec);
}

inline void print_stats(const Stats& s) {
    std::printf("  %llu crash points\n", static_cast<unsigned long long>(s.crash_points));
    std::printf("    recover ok %llu | no-ckpt %llu | open-explicit %llu\n",
                static_cast<unsigned long long>(s.recover_ok),
                static_cast<unsigned long long>(s.recover_no_checkpoint),
                static_cast<unsigned long long>(s.open_explicit_corruption));
    std::printf("    recover-explicit %llu (page %llu, other %llu)\n",
                static_cast<unsigned long long>(s.recover_explicit_corruption),
                static_cast<unsigned long long>(s.recover_explicit_page),
                static_cast<unsigned long long>(s.recover_explicit_other));
    std::printf("    pages verified %llu | unreadable %llu | dwb repaired %llu\n",
                static_cast<unsigned long long>(s.pages_verified),
                static_cast<unsigned long long>(s.pages_unreadable),
                static_cast<unsigned long long>(s.pages_repaired));
}

// 主驱动。返回 0 = 全部核验通过。
//
// 收敛方式：逐点断电直到某个 id 的子进程**正常跑完**（crash_at 超过事件
// 总数），此时从 COMPLETE 行读出总数。无需先跑一遍测总数。
inline int run_parent(const char* self_exe, const std::string& base,
                      const ParentOptions& opt, const char* banner) {
    const std::string intent_path = base + "/intent.txt";
    const std::string data_dir = base + "/workload";
    Stats stats;
    int checks_failed = 0;
    uint64_t total_events = 0;

    // 复现单个失败点：WAL_SWEEP_IDS="12,47" 只跑列出的断电点。
    // 没有它，复现一次失败要重跑全部数百个点（本机每个点都要跑完整工作负载，
    // 是分钟级），实际结果就是「没人去复现」。
    std::vector<uint64_t> only;
    if (const char* e = std::getenv("WAL_SWEEP_IDS")) {
        const char* p = e;
        while (*p != '\0') {
            const unsigned long long v = std::strtoull(p, const_cast<char**>(&p), 10);
            if (v != 0) only.push_back(v);
            while (*p == ',' || *p == ' ') ++p;
        }
    }

    std::printf("%s\n", banner);
    for (uint64_t id = 1; id <= 100000; ++id) {
        if (!only.empty() && id > *std::max_element(only.begin(), only.end())) break;
        if (!only.empty() &&
            std::find(only.begin(), only.end(), id) == only.end()) {
            continue;
        }
        const int rc = run_one_child(self_exe, base, id, opt.spec);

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
            if (complete) break;
            std::fprintf(stderr, "child rc=0 without COMPLETE at id %llu\n",
                         static_cast<unsigned long long>(id));
            ++checks_failed;
            break;
        }

        if (rc == kExitCrash) {
            ++stats.crash_points;
            verify_after_crash(data_dir, intent_path, id, opt.policy, &stats,
                               &checks_failed);
            continue;
        }

        std::fprintf(stderr, "child abnormal exit %d at crash id %llu\n", rc,
                     static_cast<unsigned long long>(id));
        ++checks_failed;
        break;
    }

    if (total_events == 0 && only.empty()) {
        std::fprintf(stderr,
                     "workload never completed — event accounting broken?\n");
        ++checks_failed;
    }

    // 边界扫描：钉死前缀长度，在均匀分布的一组断电点上重跑。
    if (!opt.sweep_prefixes.empty() && opt.sweep_id_count > 0 &&
        total_events > 2) {
        std::vector<uint64_t> ids;
        for (size_t i = 0; i < opt.sweep_id_count; ++i) {
            // 把 1..total 切成 sweep_id_count+1 段，取段末——保证覆盖到
            // 靠后的点（最后一个 id 是 total 附近）。
            ids.push_back(1 + (total_events - 1) * (i + 1) /
                                  (opt.sweep_id_count + 1));
        }
        for (const size_t prefix : opt.sweep_prefixes) {
            uint64_t done = 0;
            for (const uint64_t id : ids) {
                RunSpec s = opt.spec;
                s.torn.enabled = true;
                s.torn.fixed_prefix = prefix;
                const int rc = run_one_child(self_exe, base, id, s);
                if (rc == 0) continue;   // 该 id 恰好没断电（事件变少）
                if (rc != kExitCrash) {
                    std::fprintf(stderr,
                                 "sweep prefix=%zu: child abnormal exit %d at "
                                 "id %llu\n",
                                 prefix, rc,
                                 static_cast<unsigned long long>(id));
                    ++checks_failed;
                    continue;
                }
                ++stats.crash_points;
                ++done;
                verify_after_crash(data_dir, intent_path, id, opt.policy,
                                   &stats, &checks_failed);
            }
            std::printf("  sweep prefix=%-5zu -> %llu crash points\n", prefix,
                        static_cast<unsigned long long>(done));
        }
    }

    std::printf("  workload = %llu simulated events\n",
                static_cast<unsigned long long>(total_events));
    print_stats(stats);

    if (checks_failed == 0) {
        std::printf("%s OK\n", banner);
        return 0;
    }
    std::printf("%s FAILED: %d checks\n", banner, checks_failed);
    return 1;
}

}  // namespace waltest

#endif  // FAULT_INJECTOR

