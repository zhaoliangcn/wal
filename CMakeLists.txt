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
    # clang-cl 也走 MSVC 分支，但它与 cl 的差别在 intrinsics：cl 允许在
    # 任何 arch 下内联 `_mm_crc32_u64`，clang-cl 要求显式开启 SSE4.2，
    # 否则 crc32c.h 直接编译失败（"requires target feature 'crc32'"）。
    # 从零配置一个 clang-cl 构建就会踩到，故按编译器 ID 补上。
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        add_compile_options(-msse4.2)
        # 注：这里曾需要 -Wno-non-pod-varargs，因为测试的 CHECK_MSG 宏把
        # std::string 直接传给 fprintf 的 `...`（非平凡类型变参是 UB，
        # clang 直接报错）。该宏已统一改为先落成 const char*
        # （std::string(msg).c_str()），不再需要抑制。
    endif()
endif()

# 可选 sanitizer
# **不要在这里用 add_link_options 加 -fsanitize**：clang-cl / MSVC 的链接器是
# link.exe 风格的，会把 `-fsanitize=address,undefined` 当成一个待打开的文件
# 而报 `could not open '/fsanitize=address'`。插桩选项一律走下面按编译器
# 分支的 target_*_options（ENABLE_ASAN 在 core 库上以 PUBLIC 传播）。
option(ENABLE_TSAN "Enable ThreadSanitizer" OFF)
if(ENABLE_TSAN)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
endif()

# 故障注入：默认关闭；开启后关键写入路径的 FAULT_POINT 生效并抛出 option()
option(ENABLE_FAULT_INJECTOR "Enable fault injection points" OFF)
# AddressSanitizer（MSVC: /fsanitize=address；GCC/Clang: -fsanitize=address）。
# PUBLIC：连同测试目标一起插桩。TSAN 不支持 Windows，见 ci 工作流的 ubuntu 作业。
option(ENABLE_ASAN "Enable AddressSanitizer" OFF)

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
    src/backup.cpp
    src/archive.cpp
    src/segment_reader.cpp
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

if(ENABLE_ASAN)
    if(MSVC)
        # MSVC ASan 要求禁用增量链接；Debug 运行时 (/MDd) 自 VS 17.6 起支持
        target_compile_options(wal PUBLIC /fsanitize=address)
        target_link_options(wal PUBLIC /fsanitize=address /INCREMENTAL:NO)
    else()
        target_compile_options(wal PUBLIC -fsanitize=address
                                           -fno-omit-frame-pointer -g)
        target_link_options(wal PUBLIC -fsanitize=address)
    endif()
endif()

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

# torn-write 注入（断电瞬间把在途写按前缀落盘）。与 powercut 共用
# tests/powercut_common.h 的工作负载，只在故障模型与判据宽严上分叉。
add_executable(wal_torn_test tests/torn_test.cpp)
target_link_libraries(wal_torn_test PRIVATE wal)

# 元数据丢失注入（目录项 create/rename/unlink 可丢，fsync_dir 才清算）。
# 与 powercut/torn 共用 tests/powercut_common.h 的工作负载与判据。
add_executable(wal_meta_test tests/meta_test.cpp)
target_link_libraries(wal_meta_test PRIVATE wal)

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

# 长稳压测（roadmap 4.3）：4 写线程 + 周期检查点 + 周期回收 + shipper 复制。
#
# ctest 里注册的是**短跑**（20s）：它验证工具本身、判据与恢复收尾都在工作，
# 顺带在每次 CI 里压一遍并发/回收路径。24h 验收用同一条命令行把 seconds 加长、
# 并加上 rate 限速（避免一天写掉几百 GB）：
#   wal_soak_test soak_data 86400 rate=50 ckpt_ms=5000 reclaim_ms=2000
add_executable(wal_soak_test tests/soak_test.cpp)
target_link_libraries(wal_soak_test PRIVATE wal)

# soak 的**判据本身**也要被测：归因逻辑（引擎慢 / 机器慢）一旦写错，CI 要么
# 把机器抖动当缺陷红着复跑、要么把真回退静默放过，两种都不会报错。这个目标
# 只跑纯计算，不需要引擎、不需要 /proc，毫秒级。
add_executable(wal_soak_verdict_test tests/soak_verdict_test.cpp)

# 恢复路径确定性模糊测试。可用环境变量 WAL_FUZZ_SEED 重放失败用例
add_executable(wal_fuzz_test tests/fuzz_test.cpp)
target_link_libraries(wal_fuzz_test PRIVATE wal)

# 备份 / 校验 / 恢复（roadmap 3.4 的 M1：离线备份）
#
# 工具本身不进 ctest（它要的是真实目录与真实命令行），判据由 wal_backup_test
# 覆盖——测试直接调同一套 API，避免「测的是 CLI 还是库」两套口径。
add_executable(wal_admin tools/wal_admin.cpp)
target_link_libraries(wal_admin PRIVATE wal)

add_executable(wal_backup_test tests/backup_test.cpp)
target_link_libraries(wal_backup_test PRIVATE wal)
add_test(NAME backup COMMAND wal_backup_test backup_data)

# 按段归档 + kBackup 水位（roadmap 3.4 的 M2）
add_executable(wal_archive_test tests/archive_test.cpp)
target_link_libraries(wal_archive_test PRIVATE wal)
add_test(NAME archive COMMAND wal_archive_test archive_data)

# PITR：恢复到指定 LSN。判据落到「该 LSN 时刻的影子逐字节一致」，
# 含一条「目标落在事务中间 ⇒ 必须 undo」的用例。
add_executable(wal_pitr_test tests/pitr_test.cpp)
target_link_libraries(wal_pitr_test PRIVATE wal)
add_test(NAME pitr COMMAND wal_pitr_test pitr_data)

# 在线备份：边写边备。判据是「快照点精确」——恢复后等于 end_lsn 时刻的影子。
add_executable(wal_online_backup_test tests/online_backup_test.cpp)
target_link_libraries(wal_online_backup_test PRIVATE wal)
add_test(NAME online_backup COMMAND wal_online_backup_test online_data)

# 增量备份：只拷基线末段及其后的 WAL，页由基线提供、redo 补齐。
# 判据是「基线+增量恢复后与最终影子逐字节一致」，并单独卡住「末段必须整段
# 重拷」这条边界（只拷 base_last_seg+1 起的段会静默丢记录）。
add_executable(wal_incremental_backup_test tests/incremental_backup_test.cpp)
target_link_libraries(wal_incremental_backup_test PRIVATE wal)
add_test(NAME incremental_backup
         COMMAND wal_incremental_backup_test incremental_data)

# 清单边界一致性（roadmap 4.2 里「open 成功但 scan 报错」的根因回归）
#
# 清单路径下 open() 只读清单、不读段内容；读路径原先又以**文件大小**当历史段
# 扫描上界——两者取的不是同一个数，于是外部截短/追加会被报成引擎损坏，且
# 「open 接受却读不出」这条不变量被破坏。本用例钉住：短于清单必须拒绝、
# 超出清单的尾部必须被忽略、两种情况下读出的记录都要与基线逐条一致。
add_executable(wal_manifest_boundary_test tests/manifest_boundary_test.cpp)
target_link_libraries(wal_manifest_boundary_test PRIVATE wal)
add_test(NAME manifest_boundary COMMAND wal_manifest_boundary_test mb_data)

# 基准（不是测试，**不注册进 ctest**）。
#
# 为什么单独一个目标：基准要的是真实 fsync 与真实页文件，跑一遍是分钟级，
# 且数字依赖机器（磁盘、文件系统、杀毒的实时扫描），放进 CI 只会拖慢流水线
# 并产生没人看的数字。它只做编译期检查（CI 会构建，但不运行）。
option(ENABLE_BENCH "Build wal_bench benchmark target (not part of ctest)" ON)
if(ENABLE_BENCH)
    add_executable(wal_bench
        bench/main.cpp
        bench/bench_workload.cpp
        bench/bench_recovery.cpp
        bench/bench_append.cpp
    )
    # 基准用 "bench/..." 形式包含自己的头文件，故把仓库根加入搜索路径
    target_include_directories(wal_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(wal_bench PRIVATE wal)
endif()

enable_testing()
add_test(NAME smoke    COMMAND wal_smoke)
add_test(NAME recovery COMMAND wal_recovery_test)
add_test(NAME fault    COMMAND wal_fault_test)
add_test(NAME powercut COMMAND wal_powercut_test powercut_data)
add_test(NAME torn     COMMAND wal_torn_test torn_data)
add_test(NAME metadata COMMAND wal_meta_test meta_data)
# 三个注入套件的用时由工作负载规模决定，不是常数：它们对**每一个**断电点
# 重跑一次完整工作负载（子进程），点数是实测出来的，会随负载增长。
# 实测（2026-12-10，Release）：metadata 用 2 KB 段容量换频繁段滚动，产出
# 371 个断电点；torn 除主循环 289 点外还有 18 个边界前缀 × 10 点；powercut
# 290 点。单点 7–20 s（越靠后的点要跑越远的负载），全量 44–74 分钟（三个
# 套件并行时的墙钟）——远超 ctest 默认的 1500 s，会被判成「Timeout」，而
# Timeout 的语义是失败。这里给足 3 h，让慢就是慢。
set_tests_properties(powercut torn metadata PROPERTIES TIMEOUT 10800)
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
# soak 判据的归因表：不依赖引擎，秒级，失败信息直接指明是哪一行用例
add_test(NAME soakverdict COMMAND wal_soak_verdict_test)
# 长稳压测的短跑：判据见 tests/soak_test.cpp 文件头。20s 是刻意选的——
# 短到能进 CI，长到足以让段滚动、回收与检查点各发生几十次。
add_test(NAME soak     COMMAND wal_soak_test soak_data 20 ckpt_ms=1500 reclaim_ms=700)
# 模糊测试也覆盖 Analysis：随机日志扫描后不得臆造事务状态
# ---------------------------------------------------------------------------
# ASan 运行时 DLL 随测试目标一起输出。
#
# MSVC 的 /fsanitize=address 依赖 clang_rt.asan*_dynamic-x86_64.dll，而
# ctest 不继承开发环境 PATH——缺 DLL 的表现为所有测试 0xc0000135（本机
# 实际踩过）。从 CMAKE_CXX_COMPILER 所在目录复制对应版本的 DLL。
if(ENABLE_ASAN AND MSVC)
    get_filename_component(_asan_dll_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
    file(GLOB _asan_dlls "${_asan_dll_dir}/clang_rt.asan*_dynamic-x86_64.dll")
    if(_asan_dlls)
        set(_wal_test_targets
            wal_smoke wal_recovery_test wal_fault_test wal_powercut_test
            wal_torn_test wal_meta_test
            wal_analysis_test wal_buffer_pool_test wal_redo_test
            wal_txn_test wal_ckpt_test wal_lock_test wal_segindex_test
            wal_bgthread_test wal_cvworker_probe wal_retention_test
            wal_shipper_test wal_fuzz_test wal_soak_test
            wal_backup_test wal_admin wal_archive_test wal_pitr_test
            wal_online_backup_test wal_incremental_backup_test
            wal_soak_verdict_test)
        if(ENABLE_BENCH)
            list(APPEND _wal_test_targets wal_bench)
        endif()
        foreach(_t ${_wal_test_targets})
            add_custom_command(TARGET ${_t} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        ${_asan_dlls} $<TARGET_FILE_DIR:${_t}>)
        endforeach()
    endif()
endif()
