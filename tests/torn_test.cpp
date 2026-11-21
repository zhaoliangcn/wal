// torn_test.cpp —— torn-write 注入测试（roadmap 1.1）
//
// 与 powercut_test 的唯一差别是故障模型：断电瞬间，在途写的前缀被**真正
// 落盘**，后缀保持磁盘原内容 —— 磁盘上出现「半新半旧的字节」，而不是
// 「整次写完全消失」。工作负载与核验骨架完全共用（powercut_common.h）。
//
// 为什么需要它：powercut 的模型边界是「无 torn write」，而页级撕裂目前只
// 有 PageTrailer CRC 的检测、段尾撕裂只有 torn-tail 截断，两者都缺少系统
// 性注入验证。撕裂是真实断电最常见的残骸形态（4KB 页写 / 记录写在传输中
// 被截断），不注入就永远测不到那条路径。
//
// 判据（见 common 的 VerifyPolicy）：
//   · **页级撕裂必须被修复**（roadmap 1.3 之后）：doublewrite staging 里有
//     完整镜像就原地修好，否则 redo 覆盖。页读不出来 = 失败。这是本用例
//     相对 1.1 时收紧的门禁——1.1 时它允许页撕裂显式报错，因为当时页文件
//     是唯一副本、撕裂确实不可恢复；
//   · 段头 / 记录 / 清单被撕裂时仍允许显式失败：引擎拒绝启动正是「显式
//     失败」哲学的正确行为，与页撕裂是两件事；
//   · 绝不允许静默损坏：恢复成功却读出半新半旧的值、已提交数据变回旧值、
//     未提交数据（AAAA）留在盘上。
//
// 覆盖方式：
//   · 主循环：随机前缀（由 seed 决定，同 seed 可复现），逐点断电；
//   · 边界扫描：对前若干个断电点，把前缀钉死在危险长度上重跑——撕裂恰好
//     落在「记录头 48 字节」「页尾块 4096」附近时最容易骗过校验。
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifndef FAULT_INJECTOR
int main() {
    std::printf("TORN WRITE TESTS SKIPPED "
                "(build with -DENABLE_FAULT_INJECTOR=ON)\n");
    return 0;
}
#else

#include "powercut_common.h"

int main(int argc, char** argv) {
    using namespace waltest;
    const std::string base = (argc > 1) ? argv[1] : std::string("torn_data");
    if (argc > 3 && std::strcmp(argv[2], "child") == 0) {
        return child_main(base, argc, argv);
    }

    // 换种子即可对同一批断电点换一组前缀长度，无需改代码。
    uint64_t seed = 0x7E5A11ull;
    if (const char* e = std::getenv("WAL_TORN_SEED")) {
        const uint64_t v = std::strtoull(e, nullptr, 10);
        if (v != 0) seed = v;
    }

    ParentOptions opt;
    opt.spec.torn.enabled = true;
    opt.spec.torn.seed = seed;
    opt.policy.allow_explicit_corruption = true;
    // 页撕裂不再豁免：doublewrite 之后它必须被自动修复（§12.6）。
    opt.policy.allow_page_corruption = false;

    // 边界前缀。1/2/3 打在记录头 magic 里；47/48/49 打在 48 字节记录头
    // 边界；4095/4096/4111/4112 打在 4096 页数据与 16 字节尾块的接缝上。
    opt.sweep_prefixes = {1,    2,    3,    4,    8,    16,   47,   48,   49,
                          96,   255,  256,  1024, 2048, 4095, 4096, 4111, 4112};
    // 在每个前缀下均匀取 10 个断电点：跨过初始化、首个提交、检查点与末尾，
    // 避免全落在「还没提交过任何事务」的建库阶段。
    opt.sweep_id_count = 10;

    std::printf("torn seed = %llu\n", static_cast<unsigned long long>(seed));
    return run_parent(argv[0], base, opt, "TORN WRITE TESTS");
}

#endif  // FAULT_INJECTOR
