// bench/main.cpp —— wal_bench 入口
//
// 用法：
//   wal_bench [all|throughput|latency|concurrency|recovery]
//             [--txns N] [--dir PATH] [--pool N] [--seed N] [--keep]
//
// 这个目标**不注册进 ctest**：基准需要真实 fsync 与真实页文件，跑一遍是
// 分钟级的，而且结果依赖机器（磁盘、杀毒软件、文件系统）。把它塞进 CI
// 只会得到一堆没人看的数字，还会让 CI 变慢。
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "bench/bench.h"
#include "bench/bench_common.h"

namespace {

void usage() {
    std::printf(
        "wal_bench — WAL 引擎基准（不属于 ctest）\n"
        "\n"
        "用法: wal_bench [场景] [选项]\n"
        "\n"
        "场景:\n"
        "  all          依次跑全部场景（默认）\n"
        "  throughput   提交吞吐：事务大小 × 页热度\n"
        "  latency      单更新事务的 commit 延迟分位\n"
        "  concurrency  多写者组提交（1/2/4 写者）\n"
        "  recovery     恢复耗时：WAL 总长 × 检查点位置\n"
        "  append       append 热路径的锁开销（roadmap 2.2 评估；"
        "不建事务、不 fsync）\n"
        "\n"
        "选项:\n"
        "  --txns N     每组的事务数上限（默认 200；recovery 以它为规模基准推导；\n"
        "               append 场景只用它控制 E2 的事务数，E1 的样本量固定）\n"
        "  --budget MS  每个在线配置的测量时间上限，毫秒（默认 3000；0 = 不限）\n"
        "  --repeat N   每个配置重复轮数，取中位数（默认 3）\n"
        "  --dir PATH   数据目录（默认 bench_data）\n"
        "  --pool N     页缓存帧数（默认 256）\n"
        "  --seed N     随机种子（默认固定值，保证可复现）\n"
        "  --keep       保留数据目录，便于事后复查\n");
}

// 解析无符号整数，拒绝非数字与 0。
size_t parse_size(const char* text, const char* what) {
    char* end = nullptr;
    const unsigned long long v = std::strtoull(text, &end, 10);
    if (end == text || *end != '\0' || v == 0) {
        std::fprintf(stderr, "wal_bench: %s 需要正整数，收到 \"%s\"\n", what,
                     text);
        std::exit(2);
    }
    return static_cast<size_t>(v);
}

}  // namespace

int main(int argc, char** argv) {
    walbench::CommonOptions opt;
    std::string scenario = "all";
    size_t txns = 200;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto value = [&](const char* what) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "wal_bench: %s 缺少取值\n", what);
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--txns") {
            txns = parse_size(value("--txns"), "--txns");
        } else if (arg == "--dir") {
            opt.data_dir = value("--dir");
        } else if (arg == "--pool") {
            opt.pool_capacity = parse_size(value("--pool"), "--pool");
        } else if (arg == "--seed") {
            opt.seed = static_cast<uint64_t>(
                parse_size(value("--seed"), "--seed"));
        } else if (arg == "--budget") {
            // 0 是合法值（表示不限时），故不能复用 parse_size。
            char* end = nullptr;
            const char* text = value("--budget");
            const unsigned long long v = std::strtoull(text, &end, 10);
            if (end == text || *end != '\0') {
                std::fprintf(stderr, "wal_bench: --budget 需要非负整数，收到 \"%s\"\n",
                             text);
                return 2;
            }
            opt.budget_ms = static_cast<size_t>(v);
        } else if (arg == "--repeat") {
            opt.repeat = parse_size(value("--repeat"), "--repeat");
        } else if (arg == "--keep") {
            opt.keep_files = true;
        } else if (arg == "-h" || arg == "--help") {
            usage();
            return 0;
        } else if (!arg.empty() && arg[0] == '-') {
            std::fprintf(stderr, "wal_bench: 未知选项 %s\n", arg.c_str());
            return 2;
        } else {
            scenario = arg;
        }
    }

    walbench::print_environment(opt.data_dir);

    if (scenario == "all") {
        walbench::run_all(opt, txns);
    } else if (scenario == "throughput") {
        walbench::run_throughput(opt, txns);
    } else if (scenario == "latency") {
        walbench::run_latency(opt, txns);
    } else if (scenario == "concurrency") {
        walbench::run_concurrency(opt, txns);
    } else if (scenario == "recovery") {
        walbench::run_recovery(opt, txns);
    } else if (scenario == "append") {
        walbench::run_append(opt, txns);
    } else {
        std::fprintf(stderr, "wal_bench: 未知场景 %s（--help 查看可用场景）\n",
                     scenario.c_str());
        return 2;
    }
    return 0;
}
