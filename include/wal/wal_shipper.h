#pragma once
// wal_shipper.h —— WAL 复制消费者（shipper）
//
// ## 它补上了 retention.h 里的哪一个洞
//
// `retention.h` 把「复制水位 / 备份水位」列为四个回收维度中的两个，却只能由
// 外部**报告**水位 —— 报告的人必须存在，否则那两个维度是「未知」，而
// 「未知 ≠ 无需求」（见 retention.h 文件头）。本文件提供那个报告的人：一个
// 从 WAL 尾部读取记录、交给下游处理、并据此推进水位的消费者。
//
// ## 三条语义，逐条都是正确性而不是功能
//
// **1. 只发已持久化的记录。**
// `pump()` 的上界是 `wal.durable_lsn()`，不是 `next_lsn()`。若把还没落盘的
// 记录发出去并推进水位，本地随后崩溃就会丢掉「从库已确认」的数据 ——
// 复制协议最不能容忍的一类不一致，而且没有任何报错。
//
// **2. 水位只在下游确认之后才推进，且永远连续。**
// `sink` 对第 N 条返回错误时，水位停在 N-1；下次 `pump()` 从 N 重新开始。
// 跳过任何一条都会让从库出现永久空洞，而空洞在从库上看起来和正常数据一样。
//
// **3. 水位单调不减，且必须注册后才推进。**
// 启动时先 `register_consumer()`，这样保留策略从一开始就知道「有消费者」。
// 反过来（先推进再注册）会留下一个「未注册却可以回收」的窗口。
//
// ## 为什么是同步 pump 而不是后台线程
//
// 后台线程的生命周期、停机握手、异常传播都要额外一套机制，而这个组件的正确性
// 完全取决于「什么时候推进水位」这一个时序。同步 `pump()` 让它可被确定性测试：
// 想要后台跑，调用方自己套一层循环即可。
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

#include "wal/format.h"
#include "wal/retention.h"
#include "wal/result.h"
#include "wal/wal_engine.h"

namespace wal {

// 把一条记录交给下游（从库 / 备份工具）。
//
// 返回非 OK 表示「这条我没能处理」。此时水位**不会**推进到它之后，
// 下次 pump 会从这条重来 —— 所以返回错误必须是真的处理不了，
// 而不是「这条不重要，跳过」。
using ShipSink = std::function<Status(const WalRecord&)>;

class WalShipper {
public:
    struct Options {
        // 单次 pump() 最多处理多少条。给下游留出喘息机会，也限制单次持锁时间。
        size_t max_batch{256};
        // 注册进 RetentionRegistry 用的名字。重启后用同名注册即可接替。
        std::string name{"shipper"};
        // 从哪个 LSN 开始发。通常是 1；接入已有系统时传上次确认到的 LSN+1。
        Lsn start_after{kNullLsn};
        // 是否自动注册 / 注销 kReplication 消费者。默认 true。
        bool manage_registration{true};
    };

    WalShipper(WalEngine& wal, RetentionRegistry& registry, ShipSink sink,
               Options opts);

    // 注册消费者。必须在 pump() 之前调用。
    Status start();
    Status stop();

    // 处理当前可读到的记录，最多 max_batch 条。
    //
    // 上界是 durable_lsn()：未落盘的记录一律不发（见文件头语义 1）。
    // 返回本次**确认送达**后的水位；kNullLsn 表示一条也没推进
    // （例如没有新记录，或第一条就被 sink 拒绝）。
    Result<Lsn> pump();

    // 反复 pump 直到 confirmed 达到 target，或出错。
    Status pump_until(Lsn target, int timeout_ms);

    // 已确认送达的最高 LSN（kNullLsn = 一条也没发出去过）。
    Lsn confirmed_lsn() const;
    // 已送达的记录总数（用于统计与测试）。
    uint64_t records_shipped() const;
    // 最近一次 sink 返回的错误，空表示没有。
    std::string last_error() const;
    // 卡在第一条送不出去的记录上（sink 反复拒绝）。
    bool stalled() const;

private:
    WalEngine& wal_;
    RetentionRegistry& registry_;
    ShipSink sink_;
    Options opts_;

    mutable std::mutex mutex_;
    Lsn confirmed_{kNullLsn};
    uint64_t shipped_{0};
    std::string last_error_;
    bool started_{false};
};

}  // namespace wal