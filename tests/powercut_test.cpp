// powercut_test.cpp —— 断电级持久性验证（两进程、逐事件断电）
//
// 原理、工作负载与核验骨架见 tests/powercut_common.h（与 torn_test.cpp 共用
// 同一份，两个测试的结论才能互相参照）。本文件只负责「默认模型」的驱动：
// power_sim_enable(crash_at)，**不注入撕裂**——一次写要么完整留在影子、
// 要么完全不落盘。
//
// 断电模拟：pwrite 只进影子页缓存（按路径键控的写序队列），fsync 才真正
// 落盘；预设事件到达时子进程 _exit(70)，影子丢弃 = 未 fsync 的数据全部
// 丢失。判据见 common 头：允许显式失败，绝不允许静默丢失/静默半新半旧。
//
// 事件总数在首次运行时由子进程自然完成测出；此后从 1 到总数逐点断电。
#include <cstdio>
#include <cstring>
#include <string>

#ifndef FAULT_INJECTOR
int main() {
    std::printf("POWERCUT TESTS SKIPPED "
                "(build with -DENABLE_FAULT_INJECTOR=ON)\n");
    return 0;
}
#else

#include "powercut_common.h"

int main(int argc, char** argv) {
    using namespace waltest;
    const std::string base =
        (argc > 1) ? argv[1] : std::string("powercut_data");
    if (argc > 3 && std::strcmp(argv[2], "child") == 0) {
        return child_main(base, argc, argv);
    }
    ParentOptions opt;
    opt.spec = RunSpec{};         // 默认模型：无撕裂、目录项立即持久
    opt.policy = VerifyPolicy{};  // 显式损坏不算通过——本测试要求全可读
    return run_parent(argv[0], base, opt, "POWERCUT TESTS");
}

#endif  // FAULT_INJECTOR
