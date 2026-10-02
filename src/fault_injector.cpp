// fault_injector.cpp —— 故障注入实现（仅 FAULT_INJECTOR 构建时生效）
#include "wal/fault_injector.h"

#include <mutex>
#include <set>

namespace wal {

namespace {
std::mutex g_mutex;
std::set<std::string>& armed_points() {
    static std::set<std::string> points;
    return points;
}
}  // namespace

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
