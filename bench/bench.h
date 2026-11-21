#pragma once
// bench.h —— 基准场景入口
//
// 五个场景对应 design-c++17.md §11.3 / §11.4 要求的指标：
//   throughput   : 吞吐随「事务内记录数」与「页热度」变化
//   latency      : 单条小事务的 commit 延迟分布（P50/P99）
//   concurrency  : 多写者下组提交的摊销效果（txn/s vs 写者数）
//   recovery     : 恢复耗时随 WAL 长度与「最后一次检查点之后的日志量」变化
//   append       : append 热路径的锁开销（§11.4；不建事务、不 fsync，
//                  靠诊断开关做 A/B，**不进 run_all**——它每次都会打警告）
//
// 每个场景都自己建目录、自己收尾；失败直接以非零码退出，不吞错误。
#include <cstdint>
#include <string>

namespace walbench {

struct CommonOptions {
    // 基准数据目录。默认落仓库根（.gitignore 的 *_data/ 已覆盖）。
    std::string data_dir{"bench_data"};
    uint64_t seed{0x5DEECE66Dull};
    // 页缓存帧数。默认 256 与 BufferPoolOptions 的默认值一致。
    size_t pool_capacity{256};
    // 每个配置的测量时间上限（毫秒）。0 = 不限，跑满 --txns。
    //
    // 为什么需要它：每次提交都要 fsync，而不同卷的 fsync 差两个数量级
    // （本项目实测：系统 SSD ≈1ms，仓库所在机械/虚拟盘 ≈55ms）。没有上限
    // 时，同一套默认参数在一台机器上跑 30 秒，在另一台上跑 20 分钟。
    // 到上限即停止采样，实际样本数会打在结果里——读者据此判断分位数可信度。
    size_t budget_ms{3000};
    // 每个配置重复几轮，取中位数。1 = 不重复。
    //
    // 为什么默认 3：本机实测同一配置复跑的吞吐差异可达 ±30%（外部干扰：
    // 杀毒扫描、后台 IO）。单轮数字无法支撑「优化 5% 就从这里看出来」这类
    // 判断，而中位数 + 极差能让人一眼看出这次测量有没有分辨力。
    size_t repeat{3};
    // 保留数据目录，便于事后用 wal_analysis 之类的工具复查。
    bool keep_files{false};
};

// txns: 每次测量的已提交事务数（越大越稳，代价是耗时线性增长）。
void run_throughput(const CommonOptions& opt, size_t txns);
void run_latency(const CommonOptions& opt, size_t txns);
void run_concurrency(const CommonOptions& opt, size_t txns);
void run_recovery(const CommonOptions& opt, size_t txns);
// append 热路径的锁开销（roadmap 2.2 的评估）。txns 在本场景折算成
// txns*512 条 append —— 它不建事务、不 fsync，与其它场景的口径不同。
void run_append(const CommonOptions& opt, size_t txns);

// 按顺序跑全部场景（共用一个数据目录根，每场景内部再分目录）。
void run_all(const CommonOptions& opt, size_t txns);

}  // namespace walbench
