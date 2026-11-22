// soak_verdict_test.cpp —— soak 吞吐判据归因逻辑的表驱动测试
//
// 为什么要有它：归因逻辑（「引擎慢」还是「机器慢」）是 soak 唯一会**降级**
// 的判据——它一旦写错，CI 要么把机器抖动当缺陷红着复跑，要么把真回退
// 静默放过。两种错都不会给出任何提示，只能靠把已验证的场景钉成表。
//
// 表里的数字来自实测（详见 tests/soak_test.cpp 文件头 C 与提交 29a757a）：
//   基线 1.00 / 1.01          → 通过
//   3 路抢占压到底 0.63        → 告警（他人进程拿走 1.4 核）
//   注入累积退化 0.53          → 失败（CPU 没少）
//   CPUQuota=150% 1.06        → 通过
#include "soak_verdict.h"

#include <cstdio>
#include <string>
#include <vector>

using soak_verdict::Decision;
using soak_verdict::Evidence;
using soak_verdict::Reason;
using soak_verdict::Supply;
using soak_verdict::Verdict;

namespace {

int g_failures = 0;

void check(bool ok, const std::string& msg) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", msg.c_str());
    if (!ok) ++g_failures;
}

const char* verdict_name(Verdict v) {
    switch (v) {
        case Verdict::pass: return "pass";
        case Verdict::warn: return "warn";
        case Verdict::fail: return "fail";
    }
    return "?";
}

const char* reason_name(Reason r) {
    switch (r) {
        case Reason::none: return "none";
        case Reason::cpu_taken_elsewhere: return "cpu_taken_elsewhere";
        case Reason::engine_slower: return "engine_slower";
        case Reason::cpu_lost_unexplained: return "cpu_lost_unexplained";
    }
    return "?";
}

struct Case {
    const char* name;
    Evidence ev;
    Verdict want;
    Reason want_reason;
};

// Supply 的字段顺序：cpu_core, other_core, steal_core, throttle_ms, iowait_core
Supply make(double cpu, double other, double steal = 0.0, double throttle = 0.0,
            double iowait = 0.0) {
    Supply s;
    s.cpu_core = cpu;
    s.other_core = other;
    s.steal_core = steal;
    s.throttle_ms = throttle;
    s.iowait_core = iowait;
    return s;
}

Evidence ev(double ratio, Supply head, Supply tail) {
    Evidence e;
    e.tps_ratio = ratio;
    e.head = head;
    e.tail = tail;
    e.windows = 19;
    return e;
}

}  // namespace

int main() {
    const std::vector<Case> cases = {
        // ---- 实测场景（四个方向都必须能复现）----------------------------
        {"基线 1.00：供给持平 → 通过",
         ev(1.00, make(2.25, 0.87), make(2.27, 0.87)), Verdict::pass,
         Reason::none},

        {"3 路抢占 0.63：他人拿走 1.85 核 → 告警",
         ev(0.63, make(2.28, 0.87), make(1.28, 2.72)), Verdict::warn,
         Reason::cpu_taken_elsewhere},

        {"注入累积退化 0.53：CPU 2.32 → 2.52 → 失败（引擎慢）",
         ev(0.53, make(2.32, 0.87), make(2.52, 0.90)), Verdict::fail,
         Reason::engine_slower},

        {"CPUQuota=150% 限流但 1.06：比值达标记就通过（限流只解释，不豁免）",
         ev(1.06, make(2.00, 0.50, 0.0, 0.0), make(2.10, 0.50, 0.0, 70.0)),
         Verdict::pass, Reason::none},

        // ---- 「机器把 CPU 拿走」的三条通道 ------------------------------
        {"配额按住：吞吐 0.60、限流 10 → 700 ms/窗口 → 告警",
         ev(0.60, make(2.00, 0.40, 0.0, 10.0), make(1.40, 0.40, 0.0, 700.0)),
         Verdict::warn, Reason::cpu_taken_elsewhere},

        {"宿主 steal 单独解释：他人持平、steal +1.0 核 → 告警",
         ev(0.62, make(2.00, 0.30), make(1.00, 0.30, 1.0)), Verdict::warn,
         Reason::cpu_taken_elsewhere},

        // ---- 守恒线：损失必须被解释满，不能被「伴随噪声」蒙过去 ----------
        {"他人只涨 0.40 核（< 0.8 × 损失 1.0）→ 失败，不许降级",
         ev(0.60, make(2.20, 0.20), make(1.20, 0.60)), Verdict::fail,
         Reason::cpu_lost_unexplained},

        {"他人涨 0.79 核（差 1% 到守恒线）→ 失败",
         ev(0.60, make(2.20, 0.20), make(1.20, 0.99)), Verdict::fail,
         Reason::cpu_lost_unexplained},

        {"他人涨 0.81 核（刚过守恒线）→ 告警",
         ev(0.60, make(2.20, 0.20), make(1.20, 1.01)), Verdict::warn,
         Reason::cpu_taken_elsewhere},

        {"steal 只算一次：他人 +0.1、steal +0.2 不足以解释 0.5 核损失 → 失败",
         ev(0.60, make(2.00, 0.30, 0.0), make(1.50, 0.40, 0.20)),
         Verdict::fail, Reason::cpu_lost_unexplained},

        // ---- 「CPU 没少」的两种形态 --------------------------------------
        {"CPU 只掉到 87.5%（未达 85% 判据）→ 失败（引擎慢）",
         ev(0.60, make(2.00, 0.20), make(1.75, 0.20)), Verdict::fail,
         Reason::engine_slower},

        {"CPU 不掉、他人也不掉：吞吐掉一半 → 失败（引擎慢）",
         ev(0.50, make(2.00, 0.50), make(2.00, 0.20)), Verdict::fail,
         Reason::engine_slower},
    };

    std::printf("==== soak 判据归因：%zu 个用例 ====\n", cases.size());
    for (const Case& c : cases) {
        const Decision d = soak_verdict::decide(c.ev);
        const bool ok = d.verdict == c.want && d.reason == c.want_reason;
        char buf[256];
        std::snprintf(buf, sizeof(buf), "%s（期望 %s/%s，实得 %s/%s）", c.name,
                      verdict_name(c.want), reason_name(c.want_reason),
                      verdict_name(d.verdict), reason_name(d.reason));
        check(ok, buf);
    }

    // ---- 性质检查：全机 iowait 不参与归因 -------------------------------
    //
    // 这是 29a757a 的一处真缺陷：判据曾拿「全机 iowait 上升」一票否决告警
    // 分支，于是**邻居**的磁盘负载会把本仓的跑判成失败，文案还写「线程被
    // I/O 阻塞」。iowait 是整机口径，只该展示，不该判。
    {
        Evidence base = ev(0.55, make(2.20, 0.20, 0.0, 0.0, 0.10),
                           make(1.10, 0.20, 0.0, 0.0, 0.10));
        Evidence noisy = base;
        noisy.tail.iowait_core = 3.90;  // 邻居把整机 iowait 拉满
        const Decision a = soak_verdict::decide(base);
        const Decision b = soak_verdict::decide(noisy);
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "全机 iowait 从 0.10 涨到 3.90 核不改变判定（%s/%s）",
                      verdict_name(a.verdict), reason_name(a.reason));
        check(a.verdict == b.verdict && a.reason == b.reason, buf);

        // 同时确认这个场景本身是「失败」——否则上面这条比对是空的。
        check(a.verdict == Verdict::fail &&
                  a.reason == Reason::cpu_lost_unexplained,
              "CPU 少了且无人占用：仍判失败（idle iowait 不能当挡箭牌）");
    }

    // ---- 性质检查：explained_loss 不吃负数 ------------------------------
    {
        const Evidence e = ev(0.60, make(2.00, 0.50, 0.30),
                              make(1.00, 0.20, 0.10));
        check(soak_verdict::explained_loss(e) == 0.0,
              "供给变多时 explained_loss 为 0（不能拿「机器更快」抵账）");
        check(!soak_verdict::cpu_short(ev(1.0, make(0.0, 0.0), make(0.0, 0.0))),
              "首段 CPU 为 0 时不算「CPU 少了」（无分母可比）");
    }

    std::printf("\nRESULT: %s（%d 个用例失败）\n",
                g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
