#!/usr/bin/env bash
# ============================================================
# rhi_gate.sh —— RHI 回归门禁（F1；docs/6-测试验证与性能基准）
#
# 用法：
#   tools/rhi_gate.sh                # 双后端全门禁（默认构建路径）
#   APP_GL=... APP_VK=... tools/rhi_gate.sh
#
# 规则：每项 GL 与 VK 各跑一遍；VK 侧验证层 0 error 才算绿；
# 退出码非 0 即失败。CI/提交前调用。
# （命令行参数版：--backend/--exit-after/--pick-test/--viewports/--resize-at
#   取代了旧环境变量——旧变量已从 app 移除）
# ============================================================
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
APP_GL="${APP_GL:-$ROOT/build-gl/app/Debug/my_app}"
APP_VK="${APP_VK:-$ROOT/build/app/Debug/my_app}"
# MoltenVK loader：脚本自 export 会正常传给子进程（外层沙箱剥的是继承值）
export DYLD_LIBRARY_PATH="${DYLD_LIBRARY_PATH:-/opt/homebrew/lib}"

FAIL=0
run() {   # run <label> <bin> <args...>
    local label="$1"; local bin="$2"; shift 2
    if [[ ! -x "$bin" ]]; then
        echo "SKIP: $label（$bin 不存在）"; return
    fi
    local log; log=$(mktemp)
    "$bin" "$@" > "$log" 2>&1
    local rc=$?
    if [[ $rc -ne 0 ]]; then
        echo "FAIL: $label（exit=$rc，见 $log）"; FAIL=1; return
    fi
    # VK：验证层 error 视为失败（WARN 不拦）
    if [[ "$bin" == *build/app/* || "$bin" == *build-asan/* ]]; then
        if grep -qE "\[VK-VAL\].*ERROR|\[VK\] validation" "$log" && grep -qE "\[VK-VAL\].*ERROR" "$log"; then
            echo "FAIL: $label（验证层 error，见 $log）"; FAIL=1; return
        fi
    fi
    echo "PASS: $label"
}

echo "== GL 后端 =="
run "GL default"  "$APP_GL" --backend=opengl --exit-after=120
run "GL pick"     "$APP_GL" --backend=opengl --exit-after=120 --pick-test
run "GL viewports" "$APP_GL" --backend=opengl --exit-after=120 --viewports=4
run "GL resize"   "$APP_GL" --backend=opengl --exit-after=120 --resize-at=60

echo "== Vulkan 后端 =="
run "VK default"  "$APP_VK" --backend=vulkan --debug-log --exit-after=120
run "VK pick"     "$APP_VK" --backend=vulkan --debug-log --exit-after=120 --pick-test
run "VK viewports" "$APP_VK" --backend=vulkan --debug-log --exit-after=120 --viewports=4
run "VK resize"   "$APP_VK" --backend=vulkan --debug-log --exit-after=120 --resize-at=60
run "VK MT 一致"  "$APP_VK" --backend=vulkan --debug-log --exit-after=120 --stress=1000 --mt=4

echo "== 分层检查 =="
if cmake --build "$ROOT/build" --target check_layers > /dev/null 2>&1; then
    echo "PASS: check_layers"
else
    echo "FAIL: check_layers"; FAIL=1
fi

if [[ $FAIL -eq 0 ]]; then
    echo "ALL GREEN"
else
    echo "GATE FAILED"
    exit 1
fi
