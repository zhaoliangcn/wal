cmake_minimum_required(VERSION 3.15)
project(wal_engine CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)  # 严格 C++17，不启用 GNU 扩展

if(NOT MSVC)
    add_compile_options(-Wall -Wextra -Wpedantic)
    # SSE4.2 for CRC32C
    add_compile_options(-msse4.2)
else()
    # 源文件为 UTF-8（含中文注释），强制 MSVC 按 UTF-8 解析
    add_compile_options(/utf-8 /W4)
endif()

# 可选 sanitizer
option(ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(ENABLE_TSAN "Enable ThreadSanitizer" OFF)
if(ENABLE_ASAN)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()
if(ENABLE_TSAN)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
endif()

# 故障注入：默认关闭；开启后关键写入路径的 FAULT_POINT 生效并抛出 option()
option(ENABLE_FAULT_INJECTOR "Enable fault injection points" OFF)

# 核心库
add_library(wal
    src/format.cpp
    src/wal_io.cpp
    src/manifest.cpp
    src/dir_lock.cpp
    src/seg_index.cpp
    src/segment_manager.cpp
    src/flush_coordinator.cpp
    src/wal_engine.cpp
    src/analysis.cpp
    src/buffer_pool.cpp
    src/data_record.cpp
    src/redo.cpp
    src/transaction.cpp
    src/checkpoint.cpp
    src/retention.cpp
    src/txn_registry.cpp
    src/wal_shipper.cpp
    src/lock_manager.cpp
    src/fault_injector.cpp
)
target_include_directories(wal PUBLIC include)
if(ENABLE_FAULT_INJECTOR)
    # PUBLIC：测试需要调用 FaultInjector::arm，故定义需传递到消费者
    target_compile_definitions(wal PUBLIC FAULT_INJECTOR)
endif()
find_package(Threads REQUIRED)
target_link_libraries(wal PUBLIC Threads::Threads)

# 冒烟 / 驱动程序
add_executable(wal_smoke tests/smoke.cpp)
target_link_libraries(wal_smoke PRIVATE wal)

# 恢复正确性测试（CRC 损坏 / 缺失段 / torn write / LSN 顺序 / 稀疏索引）
add_executable(wal_recovery_test tests/recovery_test.cpp)
target_link_libraries(wal_recovery_test PRIVATE wal)

# 崩溃注入测试（需 ENABLE_FAULT_INJECTOR=ON 才有实际覆盖）
add_executable(wal_fault_test tests/fault_test.cpp)
target_link_libraries(wal_fault_test PRIVATE wal)

# 断电级持久性验证（两进程逐事件断电，需 ENABLE_FAULT_INJECTOR=ON）
add_executable(wal_powercut_test tests/powercut_test.cpp)
target_link_libraries(wal_powercut_test PRIVATE wal)

# ARIES Analysis 阶段测试
add_executable(wal_analysis_test tests/analysis_test.cpp)
target_link_libraries(wal_analysis_test PRIVATE wal)

# 页缓存测试（WAL-before-page / recLSN / sync）
add_executable(wal_buffer_pool_test tests/buffer_pool_test.cpp)
target_link_libraries(wal_buffer_pool_test PRIVATE wal)

# ARIES Redo / Undo 测试（含 CLR 语义与 DPT 接入）
add_executable(wal_redo_test tests/redo_test.cpp)
target_link_libraries(wal_redo_test PRIVATE wal)

# 事务层测试（WAL-before-page 顺序 / commit 持久化 / abort 回滚）
add_executable(wal_txn_test tests/transaction_test.cpp)
target_link_libraries(wal_txn_test PRIVATE wal)

# 检查点与 DPT 落盘测试（跨重启恢复 + 异步检查点）
add_executable(wal_ckpt_test tests/checkpoint_test.cpp)
target_link_libraries(wal_ckpt_test PRIVATE wal)

# 锁与并发测试（行锁冲突 / 死锁避免 / 并发正确性）
add_executable(wal_lock_test tests/lock_test.cpp)
target_link_libraries(wal_lock_test PRIVATE wal)

# 稀疏索引（边车）测试
add_executable(wal_segindex_test tests/seg_index_test.cpp)
target_link_libraries(wal_segindex_test PRIVATE wal)

# 非事务线程 append/flush，以及 CV worker 的持锁约束（见 docs 8.1.5）
add_executable(wal_bgthread_test tests/bgthread_test.cpp)
target_link_libraries(wal_bgthread_test PRIVATE wal)

# 条件变量 worker 触发因素的独立四形状二分（不依赖 WAL，便于跨工具链复现）
add_executable(wal_cvworker_probe tests/cvworker_probe.cpp)

# WAL 保留策略（段回收 / 四维截断）
add_executable(wal_retention_test tests/retention_test.cpp)
target_link_libraries(wal_retention_test PRIVATE wal)

# WAL shipper：复制消费者，水位决定保留策略能否回收
add_executable(wal_shipper_test tests/shipper_test.cpp)
target_link_libraries(wal_shipper_test PRIVATE wal)
add_test(NAME shipper COMMAND wal_shipper_test ship_data)

# 恢复路径确定性模糊测试。可用环境变量 WAL_FUZZ_SEED 重放失败用例
add_executable(wal_fuzz_test tests/fuzz_test.cpp)
target_link_libraries(wal_fuzz_test PRIVATE wal)

enable_testing()
add_test(NAME smoke    COMMAND wal_smoke)
add_test(NAME recovery COMMAND wal_recovery_test)
add_test(NAME fault    COMMAND wal_fault_test)
add_test(NAME powercut COMMAND wal_powercut_test powercut_data)
add_test(NAME analysis   COMMAND wal_analysis_test)
add_test(NAME bufferpool COMMAND wal_buffer_pool_test)
add_test(NAME redo     COMMAND wal_redo_test)
add_test(NAME txn      COMMAND wal_txn_test)
add_test(NAME ckpt     COMMAND wal_ckpt_test)
add_test(NAME lock     COMMAND wal_lock_test)
add_test(NAME segindex COMMAND wal_segindex_test)
add_test(NAME bgthread COMMAND wal_bgthread_test)
add_test(NAME cvprobe  COMMAND wal_cvworker_probe 200)
add_test(NAME retention COMMAND wal_retention_test)
add_test(NAME fuzz     COMMAND wal_fuzz_test 20240617 120 24)
# 模糊测试也覆盖 Analysis：随机日志扫描后不得臆造事务状态