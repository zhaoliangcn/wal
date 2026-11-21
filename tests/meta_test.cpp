// meta_test.cpp —— 元数据丢失注入（roadmap 1.2）
//
// 前两个断电测试（powercut / torn）都把 rename / unlink 当作**立即持久**。
// 那是模型的一等偏差：POSIX 上目录项要 fsync_dir 才持久，Windows 上根本
// 没有等价原语（io::fsync_dir 返回 kUnsupported）。于是「引擎只在正确的
// 位置刷目录」这件事，此前零验证覆盖——漏刷一次不会报错，只会在真实断电
// 后表现为「清单说有的段不见了」或「rename 没生效」。
//
// 本测试把目录项操作纳入模型（见 wal_io.h「元数据丢失模式」）：
//   · 每个 create / rename / unlink 立即生效并记入所属目录的「未持久表」；
//   · 只有 fsync_dir 才清算这张表；
//   · 断电瞬间按**逆序撤销**所有未持久操作，磁盘上呈现「这些操作从未发生」。
//
// 工作负载与核验骨架仍复用 powercut_common.h（判据一致才能互相参照），
// 只把形状调成「必然产生目录项操作」：
//   · segment_capacity = 2 KB → 频繁段滚动（新段 create、清单 append、
//     边车 .idx 的 tmp→rename）；
//   · 每个检查点后 discard_before(durable_lsn) → 段文件 unlink +
//     「清单 rename 覆盖已存在目标」。
//
// 判据（VerifyPolicy::allow_explicit_corruption = true）：
//   · 允许显式失败——目录项丢失后引擎拒绝启动（例如清单列着不存在的段）
//     是符合「显式失败」哲学的行为；
//   · 绝不允许静默损坏——恢复成功却读出旧值/半新半旧、或未提交数据泄漏。
//
// 最坏情况模式（WAL_META_IGNORE_DIR_SYNC=1）：把 fsync_dir 一律当空操作，
// 用于量化「Windows kUnsupported（或调用方漏刷目录）」的后果。这条口径
// **不注册进 ctest**：它模拟的是平台无法保证的场景，结论要写成运维约束
// （部署到 POSIX，或接受目录项丢失时的重建流程），而不是「必须通过」。
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#ifndef FAULT_INJECTOR
int main() {
    std::printf("METADATA LOSS TESTS SKIPPED "
                "(build with -DENABLE_FAULT_INJECTOR=ON)\n");
    return 0;
}
#else

#include "powercut_common.h"

int main(int argc, char** argv) {
    using namespace waltest;
    const std::string base = (argc > 1) ? argv[1] : std::string("meta_data");
    if (argc > 3 && std::strcmp(argv[2], "child") == 0) {
        return child_main(base, argc, argv);
    }

    bool ignore_dir_sync = false;
    if (const char* e = std::getenv("WAL_META_IGNORE_DIR_SYNC")) {
        ignore_dir_sync = (std::strcmp(e, "0") != 0);
    }

    ParentOptions opt;
    opt.spec.meta.enabled = true;
    opt.spec.meta.ignore_dir_sync = ignore_dir_sync;
    // 2 KB 段容量：工作负载要跑出几十次段滚动与若干次回收，否则
    // rename/unlink 根本不会发生，测试会「通过」但什么都没测到。
    opt.spec.segment_capacity = 2048;
    opt.spec.exercise_discard = true;
    // 目录项丢失后引擎拒绝启动是设计内行为；静默丢数据仍然判失败。
    opt.policy.allow_explicit_corruption = true;

    if (ignore_dir_sync) {
        std::printf("!! WAL_META_IGNORE_DIR_SYNC=1: fsync_dir 全部视为空操作\n"
                    "   （Windows kUnsupported / 漏刷目录的最坏情况，"
                    "结论用于运维约束而非门禁）\n");
    }
    return run_parent(argv[0], base, opt, "METADATA LOSS TESTS");
}

#endif  // FAULT_INJECTOR
