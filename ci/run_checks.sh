#!/usr/bin/env bash
# ci/run_checks.sh —— 本地一键检查矩阵（Windows Git Bash / Linux 均可运行）
#
# 用法：
#   ci/run_checks.sh            # 全矩阵：{Debug,Release}×{注入 ON,OFF} + ASan
#   ci/run_checks.sh fast       # 只跑 Debug × 注入 ON + ASan
#
# 每个组合：独立构建目录 → cmake 配置 → 全量构建 → ctest。
# 测试数据目录在每次运行前清理；构建目录复用（增量）。
# 任何一步失败立即汇总报告并以非零码退出。
#
# 说明：TSAN 不支持 Windows，需要 Linux；见 .github/workflows/ci.yml 的
# ubuntu-tsan 作业。
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

failures=()
declare -A done_runs

run_one() {
    local name="$1" build_dir="$2"; shift 2
    if [[ -n "${done_runs[$name]:-}" ]]; then return 0; fi
    done_runs[$name]=1
    echo "=============================================================="
    echo "== $name (build dir: $build_dir)"
    echo "=============================================================="
    # 清理上一轮测试残留的数据目录（相对路径落在仓库根）
    rm -rf *_data buffer_pool_data 2>/dev/null
    if ! cmake -S . -B "$build_dir" "$@" >/tmp/ci_${name}_cfg.log 2>&1; then
        echo "CONFIGURE FAILED: $name (see /tmp/ci_${name}_cfg.log)"
        failures+=("$name/configure")
        return 1
    fi
    if ! cmake --build "$build_dir" --config Debug -- -m \
            >/tmp/ci_${name}_build.log 2>&1; then
        echo "BUILD FAILED: $name (see /tmp/ci_${name}_build.log)"
        failures+=("$name/build")
        return 1
    fi
    if ! ctest --test-dir "$build_dir" -C Debug --output-on-failure \
            >/tmp/ci_${name}_ctest.log 2>&1; then
        echo "TESTS FAILED: $name (see /tmp/ci_${name}_ctest.log)"
        grep -E "Test #" /tmp/ci_${name}_ctest.log | grep -v Passed || true
        failures+=("$name/tests")
        return 1
    fi
    grep -E "tests passed" /tmp/ci_${name}_ctest.log | tail -1
}

mode="${1:-full}"

# 1. Debug × 注入 ON：主要功能与故障路径覆盖
run_one dbg_fi build_ci_dbg -DENABLE_FAULT_INJECTOR=ON

# 2. 注入 OFF：非注入构建必须照常编译并通过（fault_test 退化为轻量检查）
run_one dbg_nofi build_ci_nofi

if [[ "$mode" == "full" ]]; then
    # 3. Release × 注入 ON
    echo "=============================================================="
    echo "== rel_fi (build dir: build_ci_rel)"
    echo "=============================================================="
    rm -rf *_data buffer_pool_data 2>/dev/null
    if cmake -S . -B build_ci_rel -DENABLE_FAULT_INJECTOR=ON \
            >/tmp/ci_rel_fi_cfg.log 2>&1 \
       && cmake --build build_ci_rel --config Release -- -m \
            >/tmp/ci_rel_fi_build.log 2>&1 \
       && ctest --test-dir build_ci_rel -C Release --output-on-failure \
            >/tmp/ci_rel_fi_ctest.log 2>&1; then
        grep -E "tests passed" /tmp/ci_rel_fi_ctest.log | tail -1
    else
        echo "FAILED: rel_fi"
        failures+=("rel_fi")
    fi

    # 4. ASan（MSVC：/fsanitize=address；GCC/Clang：-fsanitize=address）
    run_one asan build_ci_asan -DENABLE_FAULT_INJECTOR=ON -DENABLE_ASAN=ON
fi

echo "=============================================================="
if [[ ${#failures[@]} -eq 0 ]]; then
    echo "ALL CHECKS PASSED"
    exit 0
fi
echo "FAILED (${#failures[@]}):"
for f in "${failures[@]}"; do echo "  - $f"; done
exit 1
