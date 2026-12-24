#!/bin/bash
# 一键回归：数值断言 + 引擎冒烟。手动跑或被定时任务调用均可。
# 用法: scripts/regression_check.sh   （在仓库根目录或任意目录执行皆可）
# 退出码: 0=全部通过, 1=有失败项
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
PASS=0; FAIL=0

run_case() {  # run_case <名称> <命令...>
  local name="$1"; shift
  printf '%-42s' "[$name]"
  if "$@" >/tmp/regression_last.log 2>&1; then
    echo "PASS"; PASS=$((PASS+1))
  else
    echo "FAIL"; FAIL=$((FAIL+1))
    echo "---- 失败输出(尾部) ----"; tail -20 /tmp/regression_last.log; echo "-----------------------"
  fi
}

APP=build/app/Debug/my_app
PRESET=mac-clang
case "$(uname -s)" in
  Linux) PRESET=linux-gcc ;;
esac

# macOS 上 Vulkan loader（MoltenVK）在 homebrew 路径，VK 冒烟需要 DYLD 指过去
if [ -d /opt/homebrew/lib ] && [ ":${DYLD_LIBRARY_PATH:-}:" != *"/opt/homebrew/lib"* ]; then
  export DYLD_LIBRARY_PATH="/opt/homebrew/lib${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}"
fi

# 1) 构建（无 build 目录则全新 configure）
if [ ! -f "$APP" ] && [ ! -f build/CMakeCache.txt ]; then
  run_case "configure($PRESET)" cmake --preset "$PRESET"
fi
run_case "build(增量)" cmake --build build

# 2) 数值断言：蒙皮拉伸回归（解析真实 GLB 资产）
run_case "skin-stretch(蒙皮拉伸阈值)" python3 -I tests/model_skin_check.py

# 3) 引擎冒烟：骨骼动画跑 95 帧正常退出（验动画路径+析构+缓存落盘）
if [ -x "$APP" ]; then
  run_case "smoke-GL(anim 95帧)" "$APP" --anim-demo --anim --exit-after=95
  # 拾取自检（第 40 帧自动拾取）
  run_case "smoke-GL(pick自检)" "$APP" --anim-demo --pick-test --exit-after=45
  # Vulkan 后端冒烟（未启用时自动回退 GL，仍验不崩）
  run_case "smoke-VK(anim 95帧)" "$APP" --anim-demo --anim --backend=vulkan --exit-after=95
else
  echo "[skip] $APP 不存在，跳过引擎冒烟"
fi

echo
echo "回归结果: $PASS 通过, $FAIL 失败"
[ "$FAIL" -eq 0 ]
