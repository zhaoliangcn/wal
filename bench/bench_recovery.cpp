// bench_recovery.cpp —— 恢复耗时随 WAL 长度与检查点位置变化
//
// 测量方法（两阶段，刻意不刷尾页）：
//   阶段 1 写入：跑 total-tail 个事务（期间按 interval 落周期检查点，末尾
//               总再落一次）→ 再跑 tail 个事务 → 不刷脏页直接关掉。
//               这就是一次「崩溃」：WAL 已持久（每个 commit 自己 fsync），
//               页缓存里的脏页丢了。
//   阶段 2 恢复：重新 open 并计时 recover()（find_last_checkpoint →
//               Analysis → Redo → Undo）。open 与 recover 分别计时——
//               它们是两笔独立的成本，混在一起会误判优化对象。
//
// 三组参数（都由 --txns 推导）：
//   A 组：tail 固定、总长递增 → 「日志总长」本身的成本（定位检查点 +
//        Analysis / Redo 的扫描）。
//   B 组：总长固定、tail 递增 → 单次检查点能把重放范围缩到多小。
//   C 组：总长固定、tail = 0、只变检查点间隔 → 检查点频率的真实收益。
//
// 页集取 128（装得进 256 帧缓存）：否则容量压力会不定时触发 flush_dirty，
// 把 recLSN 一遍遍清掉，redo 起点就成了「最近一次刷脏页」，检查点频率的
// 作用被完全掩盖（实测两组间隔给出同样的 redo 范围）。
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "bench/bench.h"
#include "bench/bench_common.h"
#include "bench/bench_fixture.h"
#include "wal/checkpoint.h"
#include "wal/redo.h"

namespace walbench {
namespace {

// 每个事务 8 条更新：事务大一些可以让「提交次数」（= fsync 次数）与
// 「记录数」拉开，恢复测量里前者是准备成本，后者才是被测量的量。
constexpr size_t kUpdatesPerTxn = 8;
constexpr size_t kUniverse = 128;

struct Case {
    const char* group;
    size_t total;     // 事务总数
    size_t tail;      // 最后一次检查点之后写入的事务数
    size_t interval;  // 周期检查点间隔；0 = 只在前段末尾落一次检查点
};

// 一次恢复测量的结果。
struct Run {
    double open_ms{0.0};
    double recover_ms{0.0};
    uint64_t wal_bytes{0};
    size_t segments{0};
    size_t redo_scanned{0};
    size_t redo_applied{0};
    size_t undo_records{0};
};

[[noreturn]] void die(const std::string& msg) {
    std::fprintf(stderr, "bench: %s\n", msg.c_str());
    std::exit(1);
}

// 阶段 1：写 WAL 并留检查点。
void seed(const Case& c, const std::string& dir, size_t pool_cap) {
    wal::WalEngine wal(wal::WalOptions{dir});
    const Status opened = wal.open();
    if (!opened.ok()) die("seed open failed: " + opened.error());

    wal::BufferPool pool(
        std::unique_ptr<wal::PageStore>(new wal::FilePageStore(dir + "/pages.dat")),
        wal::BufferPoolOptions{pool_cap});
    std::vector<std::vector<std::byte>> shadow(
        kUniverse + 1, std::vector<std::byte>(wal::kPageSize, std::byte{0}));

    Rng rng(0x5DEECE66Dull);
    uint64_t value = 1;
    auto write_some = [&](size_t n) {
        for (size_t i = 0; i < n; ++i) {
            const Status st =
                run_one_txn(wal, pool, nullptr, shadow, kUniverse,
                            kUpdatesPerTxn, &rng, &value, nullptr);
            if (!st.ok()) die("seed workload failed: " + st.error());
        }
    };
    auto checkpoint = [&]() {
        const Result<wal::Lsn> ckpt = wal::create_checkpoint(wal, pool);
        if (!ckpt.ok()) die("create_checkpoint failed: " + ckpt.error());
    };

    // tail > total 是参数错误，直接拒绝：size_t 下溢会让写入量变成一个
    // 天文数字，表现为「基准跑了半小时还没开始测量」。
    if (c.tail > c.total) die("recovery case: tail > total");

    // 前段（total-tail 个事务）：interval > 0 时每 interval 个事务落一次
    // 检查点，模拟真实部署的周期检查点；前段末尾**总是**再落一次。
    const size_t head = c.total - c.tail;
    size_t written = 0;
    while (written < head) {
        const size_t step = c.interval == 0
                                ? head - written
                                : std::min(c.interval, head - written);
        write_some(step);
        written += step;
        checkpoint();
    }
    // head == 0（tail == total）时上面循环不执行，仍需一个检查点，
    // 否则 recover() 会以「没有检查点」拒绝恢复。
    if (head == 0) checkpoint();

    write_some(c.tail);
    // **不刷脏页**：崩溃时页缓存里的内容就是没落盘，这正是要恢复的东西。
}

// 阶段 2：重新打开并计时恢复。
void recover_once(const std::string& dir, Run* out, size_t pool_cap) {
    const Clock::time_point t0 = Clock::now();
    wal::WalEngine wal(wal::WalOptions{dir});
    const Status opened = wal.open();
    const Clock::time_point t1 = Clock::now();
    if (!opened.ok()) die("recover open failed: " + opened.error());
    out->open_ms = ms_between(t0, t1);

    for (const wal::SegmentInfo& s : wal.segment_list()) {
        out->wal_bytes += s.valid_bytes;
    }
    out->segments = wal.segment_list().size();

    wal::BufferPool pool(
        std::unique_ptr<wal::PageStore>(new wal::FilePageStore(dir + "/pages.dat")),
        wal::BufferPoolOptions{pool_cap});

    const Clock::time_point t2 = Clock::now();
    const Result<wal::RecoveryReport> rep = wal::recover(wal, pool);
    const Clock::time_point t3 = Clock::now();
    if (!rep.ok()) die("recover failed: " + rep.error());

    out->recover_ms = ms_between(t2, t3);
    out->redo_scanned = rep.value().redo.scanned;
    out->redo_applied = rep.value().redo.applied;
    out->undo_records = rep.value().undo.records_undone;
}

}  // namespace

void run_recovery(const CommonOptions& opt, size_t txns) {
    std::printf("\n## recovery — 恢复耗时随 WAL 长度与检查点位置变化\n");
    std::printf("（tail = 最后一次检查点之后写入的事务数；两阶段测量，"
                "阶段 1 末尾不刷脏页；%zu 轮取中位数）\n", opt.repeat);

    if (txns < 8) die("recovery: --txns 至少 8（用于推导参数矩阵）");
    // 本场景要求页集装得进缓存（否则容量压力刷脏页会掩盖检查点效果），
    // 所以 --pool 必须大于页集大小。
    if (opt.pool_capacity <= kUniverse) {
        die("recovery: --pool 必须 > " + std::to_string(kUniverse) +
            "（页集要装进缓存，否则检查点效果被容量压力掩盖）");
    }

    // 参数矩阵由 --txns 推导：它是恢复场景的规模旋钮。
    // 在线场景受 --budget 限制，恢复场景不受——总长必须精确，否则曲线无意义。
    const size_t tail_fixed = txns / 8;
    const Case cases[] = {
        {"A", txns / 4, tail_fixed, 0},
        {"A", txns, tail_fixed, 0},
        {"A", txns * 4, tail_fixed, 0},
        {"B", txns, 0, 0},
        {"B", txns, txns / 4, 0},
        {"B", txns, txns, 0},
        {"C", txns, 0, txns / 8},
        {"C", txns, 0, txns / 32},
    };

    std::vector<std::vector<std::string>> rows;
    for (const Case& c : cases) {
        std::vector<double> open_ms;
        std::vector<double> recover_ms;
        std::vector<double> scanned;
        Run last;

        for (size_t rep = 0; rep < opt.repeat; ++rep) {
            const std::string dir =
                opt.data_dir + "/rec_" + std::string(c.group) + "_" +
                fmt_u(c.total) + "_" + fmt_u(c.tail) + "_" + fmt_u(c.interval) +
                "_r" + fmt_u(rep);
            std::string err;
            if (!wipe_dir(dir, &err)) die(err);

            seed(c, dir, opt.pool_capacity);
            Run r;
            recover_once(dir, &r, opt.pool_capacity);
            cleanup_dir(dir, opt.keep_files);

            open_ms.push_back(r.open_ms);
            recover_ms.push_back(r.recover_ms);
            scanned.push_back(static_cast<double>(r.redo_scanned));
            last = r;
        }

        rows.push_back({
            c.group,
            fmt_u(c.total),
            fmt_u(c.tail),
            c.interval == 0 ? std::string("-") : fmt_u(c.interval),
            fmt_size(last.wal_bytes),
            fmt_u(last.segments),
            fmt_d(median(open_ms), 0),
            fmt_d(median(recover_ms), 0) + " +/-" +
                fmt_d(spread_pct(recover_ms), 0) + "%",
            fmt_u(static_cast<uint64_t>(median(scanned))),
            fmt_u(last.redo_applied),
            fmt_u(last.undo_records),
        });
    }

    print_table({"grp", "txns", "tail", "ckpt_every", "wal", "segs", "open ms",
                 "recov ms", "redo_scan", "redo_apply", "undo"}, rows);

    std::printf(
        "注 1：open 与 recov 是两笔成本。open 要重建段目录并扫描最后一个段，\n"
        "      随最后一段长度线性增长；recov 里 find_last_checkpoint 还会\n"
        "      **从头扫描整份日志**找最后一条完整检查点（纯定位成本，\n"
        "      与重放范围无关，见 roadmap 2.3 的动机）。\n");
    std::printf(
        "注 2：redo_scan 是重放阶段扫过的 UPDATE/CLR 记录数。单个检查点**不会**\n"
        "      把 redo 起点抬到它自己附近——DPT 在刷脏页之前采集，且 page_lsn\n"
        "      不持久化，所有页的 recLSN 仍指向各自最早的那次更新。\n"
        "      只有周期检查点（C 组）才真正缩短重放：间隔越小，redo 越小。\n");
    std::printf(
        "注 3：undo 为 0 说明全部事务已提交（工作负载不产生 loser）；这组数字\n"
        "      衡量 Analysis + Redo，不含 Undo 的链遍历（那是 roadmap 2.3\n"
        "      的另一半）。\n");
}

}  // namespace walbench
