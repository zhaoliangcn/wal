#pragma once
// fault_injector.h —— 编译期故障注入（FAULT_INJECTOR 宏启用）
// 用法：在关键写入路径插入 FAULT_POINT("wal_before_write")，
// 测试中 FaultInjector::arm("wal_before_write") 后触发时抛出异常模拟崩溃。
#include <stdexcept>
#include <string>

namespace wal {

class FaultInjector {
public:
    // 预埋一个故障点：下次经过该 FAULT_POINT 时触发
    static void arm(const std::string& name);
    // 解除
    static void disarm(const std::string& name);
    // 解除全部
    static void disarm_all();
    // FAULT_POINT 宏内部调用：命中已预埋点时抛 FaultTriggered
    static void trigger_if_set(const char* name, const char* file, int line);

    // 查询某点是否已预埋（测试断言用）
    static bool is_armed(const std::string& name);

    // ---- 非致命 sync 失败注入 ------------------------------------------
    //
    // 与 FAULT_POINT 的 fail-stop 语义不同：让 SegmentManager::sync 返回
    // Err 但**不杀死写线程**——写线程按真实的「fsync 失败」路径上报错误
    // 并继续运行。专门用于闭环验证「flush 失败 → 事务停在 pending 状态 →
    // 重试只重 flush 不重 append」；FAULT_POINT 触发即抛异常终止写线程，
    // 重试永远失败，测不了成功侧。
    static void fail_syncs();      // 开始：后续 sync 持续失败
    static void disarm_syncs();    // 停止
    // SegmentManager::sync 在加锁后调用；返回 true 表示本次 sync 应失败。
    static bool consume_sync_failure();

    struct FaultTriggered : std::runtime_error {
        FaultTriggered(const std::string& name, const char* file, int line)
            : std::runtime_error("FAULT_POINT triggered: " + name + " at " +
                                 file + ":" + std::to_string(line)),
              name(name) {}
        std::string name;
    };
};

}  // namespace wal

#ifdef FAULT_INJECTOR
#define FAULT_POINT(name) \
    ::wal::FaultInjector::trigger_if_set(name, __FILE__, __LINE__)
#else
#define FAULT_POINT(name) ((void)0)
#endif
