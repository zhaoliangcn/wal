// intentional_leak.h —— 让 LeakSanitizer 忽略「故意泄漏」的对象
//
// 崩溃恢复类测试必须在「事务/引擎仍然活跃」的状态下结束，才能测到 ATT
// 与 Undo 的真实语义：
//   · 正常析构 Transaction 会 abort（回滚 + 写 CLR/ABORT），把崩溃现场
//     变成一次普通回滚，断言随之失去意义；
//   · flush 已经挂住的引擎析构会走 stop_and_join()，而那个线程永远等不到
//     durable_lsn 前进，整个测试进程会卡死。
// 于是这些测试故意把对象留到进程结束。在 ASan/LSan 下这会被报成泄漏并让
// 测试失败（ubuntu-asan-ubsan 作业就是这样挂的）。
//
// 这里用 __lsan_ignore_object 只放过**点名**的对象，其余泄漏照常检测。
// 不要用 ASAN_OPTIONS=detect_leaks=0 一刀切 —— 那会把真泄漏一起放过。
#pragma once

// LSan 只随 Linux/macOS 的 ASan 运行时提供；Windows（MSVC / clang-cl）的
// ASan 没有 LeakSanitizer，也没有 <sanitizer/lsan_interface.h>。
#if !defined(_WIN32)
#  if defined(__SANITIZE_ADDRESS__)
#    define WAL_TEST_HAS_LSAN 1
#  elif defined(__has_feature)
#    if __has_feature(address_sanitizer)
#      define WAL_TEST_HAS_LSAN 1
#    endif
#  endif
#endif

#ifdef WAL_TEST_HAS_LSAN
#  include <sanitizer/lsan_interface.h>
#  define WAL_TEST_ALLOW_LEAK(ptr) \
      __lsan_ignore_object(static_cast<const void*>(ptr))
#else
#  define WAL_TEST_ALLOW_LEAK(ptr) ((void)(ptr))
#endif
