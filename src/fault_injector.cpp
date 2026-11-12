// fault_injector.cpp —— 故障注入实现（仅 FAULT_INJECTOR 构建时生效）
#include "wal/fault_injector.h"

#include <atomic>
#include <mutex>
#include <set>

namespace wal {

namespace {
std::mutex g_mutex;
std::set<std::string>& armed_points() {
    static std::set<std::string> points;
    return points;
}
// 非致命 sync 失败开关。原子量：sync 在写线程热路径上，不能抢互斥锁。
std::atomic<bool> g_fail_syncs{false};
}  // namespace

void FaultInjector::fail_syncs() { g_fail_syncs.store(true, std::memory_order_release); }
void FaultInjector::disarm_syncs() { g_fail_syncs.store(false, std::memory_order_release); }
bool FaultInjector::consume_sync_failure() {
    return g_fail_syncs.load(std::memory_order_acquire);
}

void FaultInjector::arm(const std::string& name) {
    std::lock_guard<std::mutex> lock(g_mutex);
    armed_points().insert(name);
}

void FaultInjector::disarm(const std::string& name) {
    std::lock_guard<std::mutex> lock(g_mutex);
    armed_points().erase(name);
}

void FaultInjector::disarm_all() {
    std::lock_guard<std::mutex> lock(g_mutex);
    armed_points().clear();
}

bool FaultInjector::is_armed(const std::string& name) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return armed_points().count(name) > 0;
}

void FaultInjector::trigger_if_set(const char* name, const char* file,
                                   int line) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (armed_points().count(name) == 0) return;
        // 触发一次后自动解除，避免恢复循环中反复触发
        armed_points().erase(name);
    }
    throw FaultTriggered(name, file, line);
}

}  // namespace wal
