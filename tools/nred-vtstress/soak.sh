#!/bin/bash
# soak: 低频长跑压测 —— 每 INTERVAL 秒做一次短解码突发，模拟日常「新解码会话上线」的时序。
# 单次突发很轻（20 帧 4K），但一天下来会制造上千次会话初始化，专门用来撞那类罕见的初始化竞争。
# 日志：~/Library/Logs/nred-soak.log（每行一次突发结果），配合 com.nred.forensics 在挂死时抓现场。

SRC="${1:-$HOME/Downloads/hevc_4k60P_main10_10bit_420_eos_r5c_1.mp4}"
INTERVAL="${2:-240}"
FRAMES="${3:-20}"
S="$(cd "$(dirname "$0")" && pwd)/vtstress"
LOG="${NRED_SOAK_LOG:-$HOME/Library/Logs/nred-soak.log}"

[ -x "$S" ] || { echo "先运行 ./build.sh"; exit 1; }
[ -f "$SRC" ] || { echo "找不到片源: $SRC"; exit 1; }

while true; do
    out="$("$S" "$SRC" --frames "$FRAMES" --quiet 2>&1 | tail -1)"
    printf '%s boot=%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$(sysctl -n kern.boottime | awk '{gsub(",","",$4); print $4}')" "$out" >>"$LOG"
    # 只留最近 500 行
    tail -n 500 "$LOG" >"${LOG}.tmp" && mv "${LOG}.tmp" "$LOG"
    sleep "$INTERVAL"
done
