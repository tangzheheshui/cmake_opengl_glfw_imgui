#!/usr/bin/env bash
# ============================================================
# bench_mt.sh —— Vulkan 多线程录制性能基准（V3-14/方案 C）
#
# 用法：scripts/bench_mt.sh [对象数] [线程数] [帧数]
#   默认 1000 鸭子 / 4 线程 / 240 帧
#
# 原理：RHI_STRESS=N 摆 N 只鸭子（单次解析 + 几何共享，纯 draw call 压力），
# RHI_FRAME_STATS=1 每 60 帧输出 [STATS] cull+sort / record（CPU 录制耗时）。
# 对比 RHI_MT=0（单线程录制）与 RHI_MT=<t>（线程池并行录制）的 record 均值。
# vsync 只限制 GPU 帧率，不影响 CPU 录制耗时，故结论以 record ms 为准。
#
# 重要：性能组必须 RHI_VK_VALIDATION=0 —— Khronos 验证层在 vkCmdBindDescriptorSets
# 等每笔命令上拿 shared_mutex，多线程录制被完全串行化（采样证实）。
# 正确性由 run_tests.py 的「多线程录制(画面一致)」像素对比保障，两者分开跑。
# ============================================================
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
EXE="${EXE:-$ROOT/build/app/Debug/my_app}"
N="${1:-1000}"
THREADS="${2:-4}"
FRAMES="${3:-240}"

if [[ ! -x "$EXE" ]]; then
    echo "SKIP: $EXE 不存在（先 cmake --build build --config Debug）"
    exit 1
fi

# 从日志提取 [STATS] record 均值（去掉首批 warmup，取后 2/3 样本平均）
avg_record() {
    local log="$1"
    grep -oE "record=[0-9.]+" "$log" | cut -d= -f2 | tail -n +2 | awk '{s+=$1; c++} END {if (c) printf "%.2f", s/c; else print "NA"}'
}
avg_fps() {
    local log="$1"
    grep -oE "cull\+sort=[0-9.]+" "$log" >/dev/null # no-op，占位
    # 帧率：按 [STATS] 出现频率估（60 帧/条目），用 exit 后总帧数换算太粗；
    # 这里只报 record（CPU 真实指标），fps 见下方说明
    echo "-"
}

run_case() {
    local label="$1"; shift
    local log; log=$(mktemp)
    env DYLD_LIBRARY_PATH=/opt/homebrew/lib RHI_BACKEND=vulkan RHI_VK_VALIDATION=1 \
        RHI_STRESS="$N" RHI_FRAME_STATS=1 RHI_EXIT_AFTER="$FRAMES" \
        "$@" "$EXE" > "$log" 2>&1
    local rc=$?
    local ms; ms=$(avg_record "$log")
    echo "$label record_avg=${ms}ms exit=$rc log=$log"
}

echo "== Vulkan 多线程录制基准：${N} 个对象 / ${FRAMES} 帧 =="
BASE_LOG=$(mktemp); MT_LOG=$(mktemp)

env DYLD_LIBRARY_PATH=/opt/homebrew/lib RHI_BACKEND=vulkan RHI_VK_VALIDATION=0 \
    RHI_STRESS="$N" RHI_FRAME_STATS=1 RHI_EXIT_AFTER="$FRAMES" \
    "$EXE" > "$BASE_LOG" 2>&1
BASE=$(avg_record "$BASE_LOG")

env DYLD_LIBRARY_PATH=/opt/homebrew/lib RHI_BACKEND=vulkan RHI_VK_VALIDATION=0 \
    RHI_STRESS="$N" RHI_FRAME_STATS=1 RHI_EXIT_AFTER="$FRAMES" \
    RHI_MT="$THREADS" "$EXE" > "$MT_LOG" 2>&1
MT=$(avg_record "$MT_LOG")

echo "单线程录制 (RHI_MT=0)   record = ${BASE} ms/帧"
echo "多线程录制 (RHI_MT=${THREADS})  record = ${MT} ms/帧"
if [[ "$BASE" != "NA" && "$MT" != "NA" && "$MT" != "0.00" ]]; then
    awk -v b="$BASE" -v m="$MT" 'BEGIN { printf "加速比 = %.2fx（录制段 CPU 耗时下降 %.0f%%）\n", b/m, (1-m/b)*100 }'
fi
echo "说明：record = 每帧 CPU 录制命令的耗时（剔除/排序另计）；"
echo "      vsync 下 fps 封顶 60，录制的并行收益体现在 record 与（无 vsync 时的）帧率上。"
