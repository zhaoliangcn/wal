cmake_minimum_required(VERSION 3.15)
project(wal_verify CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_compile_options(/utf-8 /W3)

get_filename_component(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

# 直接复用 build_verify 里已经构建好的静态库，避免重复编译生产源码
set(WAL_LIB_PATH "${REPO_ROOT}/build_verify/Release/wal.lib" CACHE FILEPATH
    "Path to the prebuilt wal static library")

if(NOT EXISTS "${WAL_LIB_PATH}")
    message(FATAL_ERROR "wal.lib not found: ${WAL_LIB_PATH}")
endif()

add_executable(wal_extra_test verify_extra.cpp)
target_include_directories(wal_extra_test PRIVATE "${REPO_ROOT}/include")
# 与 build_verify 的 wal 库保持一致：故障注入宏
target_compile_definitions(wal_extra_test PRIVATE FAULT_INJECTOR=1)
find_package(Threads REQUIRED)
target_link_libraries(wal_extra_test PRIVATE "${WAL_LIB_PATH}" Threads::Threads)
