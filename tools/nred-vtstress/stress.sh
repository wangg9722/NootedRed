#!/bin/bash
# stress: 高压循环 —— N 路并行，每路每隔 INTERVAL 秒做一次短解码（每次都是一次新解码会话 + VCN 固件重载）。
# 用途：把 ~1e-4/次 的初始化竞争在几十分钟内撞出来（基线见 README 的压测矩阵）。
# 日志：~/Library/Logs/nred-stress.log

SRC="${NRED_STRESS_SRC:-$HOME/Downloads/hevc_4k60P_main10_10bit_420_eos_r5c_1.mp4}"
WORKERS="${1:-6}"
INTERVAL="${2:-1}"
FRAMES="${3:-10}"
CHURN="${4:-0}"
S="$(cd "$(dirname "$0")" && pwd)/vtstress"
LOG="${NRED_STRESS_LOG:-$HOME/Library/Logs/nred-stress.log}"

[ -x "$S" ] || { echo "先运行 ./build.sh"; exit 1; }
[ -f "$SRC" ] || { echo "找不到片源: $SRC"; exit 1; }

echo "$(date '+%F %T') stress start workers=$WORKERS interval=$INTERVAL frames=$FRAMES churn=$CHURN" >>"$LOG"

for w in $(seq 1 "$WORKERS"); do
    (
        while true; do
            extra=""
            [ "$CHURN" -gt 0 ] 2>/dev/null && extra="--churn $CHURN"
            out="$("$S" "$SRC" --frames "$FRAMES" --quiet $extra 2>&1 | tail -1)"
            printf '%s w=%s %s\n' "$(date '+%F %T')" "$w" "$out" >>"$LOG"
            sleep "$INTERVAL"
        done
    ) &
done
wait
