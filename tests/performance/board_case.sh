#!/bin/sh
# 板端性能测试脚本：准备本次运行、采样资源，并保存业务输出日志。
# 仅在真实板端运行：记录本次进程的 /proc 数据，正常退出保留 Pipeline 汇总。
# 参数：已部署应用目录、绝对配置路径。由 host benchmark.py 在独立临时目录调用。
set -eu
app_dir=$1
config=$2
case_dir=$3
cd "$app_dir"
app_pid=
export AI_BENCHMARK_SECONDS=${4:-30}
export AI_BENCHMARK_WARMUP=${5:-5}
finish() {
    if [ -n "$app_pid" ] && kill -0 "$app_pid" 2>/dev/null; then
        kill -TERM "$app_pid" 2>/dev/null || true
        sleep 1
        kill -KILL "$app_pid" 2>/dev/null || true
    fi
}
trap finish EXIT HUP INT TERM
./ai_stream_demo --config "$config" > "$case_dir/pipeline.txt" 2>&1 &
app_pid=$!
echo "$app_pid" > "$case_dir/app.pid"
echo "CLK_TCK $(getconf CLK_TCK 2>/dev/null || echo unavailable)"
echo "CPU_COUNT $(awk '/^cpu[0-9]/ {n++} END {print n}' /proc/stat)"
echo "APP_PID $app_pid"
while kill -0 "$app_pid" 2>/dev/null; do
    echo "SAMPLE $(cut -d ' ' -f 1 /proc/uptime)"
    # 保留原始累计 tick，host 用相邻采样差计算 CPU，避免 top 各版本口径差异。
    head -n 1 /proc/stat
    cat "/proc/$app_pid/stat" 2>/dev/null || true
    sed -n '/^VmRSS:/p; /^VmHWM:/p; /^Threads:/p' "/proc/$app_pid/status" 2>/dev/null || true
    for sensor in /sys/class/thermal/thermal_zone*/temp; do
        [ ! -r "$sensor" ] || echo "TEMP $sensor $(cat "$sensor")"
    done
    for load in /sys/kernel/debug/rknpu/load /sys/kernel/debug/rkrga/load; do
        if [ -r "$load" ]; then
            echo "LOAD $load"
            cat "$load"
        fi
    done
    sleep 1
done
set +e
wait "$app_pid"
result=$?
app_pid=
echo "APP_EXIT $result"
exit "$result"
