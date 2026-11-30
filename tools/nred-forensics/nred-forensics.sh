#!/bin/bash
# nred-forensics: 在 GPU 挂死/看门狗超时的瞬间抓取现场，而不是等 panic 之后只剩尸检。
# 触发源：/Library/Logs/DiagnosticReports 下新出现的 *.spin / *.gpuRestart / *.panic。
# 输出：/var/log/nred-forensics/<时间戳>/，保留最近 10 份。
# 需要 root（spindump/sample 对 root 进程有权限要求）。

set -u

OUT="${NRED_FORENSICS_OUT:-/var/log/nred-forensics}"
WATCH="${NRED_FORENSICS_WATCH:-/Library/Logs/DiagnosticReports}"
KEEP=10

mkdir -p "$OUT/live"

# panic 不会 flush 内核日志缓冲，所以必须实时把 VCN / 复位相关内核日志落到磁盘，
# 否则挂死当刻的最后 1 分钟内核时间线会永久丢失。
LIVE_LOG="$OUT/live/kernel-live.log"
log stream --predicate 'process == "kernel" AND (eventMessage CONTAINS "VCN" OR eventMessage CONTAINS "GPURestart" OR eventMessage CONTAINS "timeout" OR eventMessage CONTAINS "FenceNotRetired" OR eventMessage CONTAINS "Failed to allocate")' \
    --style compact >>"$LIVE_LOG" 2>/dev/null &
LIVE_PID=$!
trap 'kill "$LIVE_PID" 2>/dev/null' EXIT

last="$(ls -t "$WATCH"/*.spin "$WATCH"/*.gpuRestart "$WATCH"/*.panic 2>/dev/null | head -1)"

while true; do
    new="$(ls -t "$WATCH"/*.spin "$WATCH"/*.gpuRestart "$WATCH"/*.panic 2>/dev/null | head -1)"
    if [ -n "$new" ] && [ "$new" != "$last" ]; then
        last="$new"
        ts="$(date +%Y%m%d-%H%M%S)"
        d="$OUT/$ts"
        mkdir -p "$d"

        printf '%s\n' "$new" >"$d/trigger.txt"
        date >"$d/date.txt"
        uptime >"$d/uptime.txt"
        nvram -p 2>/dev/null | grep -E '^boot-args' >"$d/boot-args.txt"
        kextstat >"$d/kextstat.txt" 2>/dev/null
        ioreg -lw0 >"$d/ioreg.txt" 2>/dev/null
        ioreg -c IOAccelerator -lw0 >"$d/ioaccelerator.txt" 2>/dev/null
        ps -Ao pid,ppid,pcpu,pmem,stat,etime,comm >"$d/ps.txt" 2>/dev/null
        ps -Ao pid,ppid,pcpu,stat,etime,comm | grep -iE "VTDecoder|WindowServer|com.apple.WebKit" >"$d/ps-gpu.txt" 2>/dev/null

        # 卡死现场最缺的就是这两个进程的调用栈（同名的解码器有多个，必须按 pid 抓）
        sample WindowServer 3 1 -file "$d/ws.sample.txt" >/dev/null 2>&1
        n=0
        for pid in $(pgrep -f VTDecoderXPCService 2>/dev/null | head -3); do
            sample "$pid" 3 1 -file "$d/vtdecode-$pid.sample.txt" >/dev/null 2>&1
            n=$((n + 1))
        done

        log show --last 8m --predicate 'process == "kernel"' --style compact >"$d/kernel-8m.txt" 2>/dev/null
        log show --last 8m --predicate 'eventMessage CONTAINS "vcn" OR eventMessage CONTAINS "VCN" OR eventMessage CONTAINS "GPURestart"' \
            --style compact >"$d/vcn-8m.txt" 2>/dev/null
        # 实时落盘的内核日志尾（含 panic 前最后一分钟，log show 取不到的部分）
        cp "$LIVE_LOG" "$d/kernel-live.log" 2>/dev/null

        # 只留最近 KEEP 份
        ls -1dt "$OUT"/*/ 2>/dev/null | tail -n +$((KEEP + 1)) | while read -r old; do rm -rf "$old"; done
    fi
    # 实时日志控制在 20MB 以内
    if [ -f "$LIVE_LOG" ] && [ "$(stat -f%z "$LIVE_LOG" 2>/dev/null || echo 0)" -gt 20971520 ]; then
        tail -n 20000 "$LIVE_LOG" >"$LIVE_LOG.tmp" 2>/dev/null && mv "$LIVE_LOG.tmp" "$LIVE_LOG"
    fi
    sleep 2
done
