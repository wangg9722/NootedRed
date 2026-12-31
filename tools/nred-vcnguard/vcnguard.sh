#!/bin/bash
# nred-vcnguard — VCN0Dec 复位风暴收敛守护
#
# 背景（见 docs/freeze-2026-12-01-sticky-wedge.md）：
#   一次 VCN0Dec 挂死后，驱动的 pending stamp 队列在 FullAsicReset 之后不会被清理，
#   于是每次新提交都等一个永不 signal 的旧印章，形成 6~7 秒一次的复位风暴，
#   直到解码会话被销毁才停止。风暴期间 WindowServer 主线程阻塞在 Metal 提交流上，
#   120 秒无 checkin 就被 watchdog 杀掉。
#
# 本守护只做一件事：发现风暴苗头后，阻止"新的解码会话"继续提交——
# 即在隔离窗口内持续清掉 VTDecoderXPCService，使风暴无法自我续命。
# 不关闭 VCN、不改 boot-args、不动内核代码；隔离期结束自动恢复。
#
# 用法：
#   vcnguard.sh                 # 守护模式（log stream）
#   vcnguard.sh --replay FILE   # 回放模式：把 FILE 当作内核日志喂进状态机（用于验证）
#   vcnguard.sh --dry-run       # 只记录动作，不真的杀进程

set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin

WINDOW=${NRED_VCNGUARD_WINDOW:-120}      # 判定窗口（秒）
THRESHOLD=${NRED_VCNGUARD_THRESHOLD:-2}  # 窗口内挂死次数达到即进入隔离
QUARANTINE=${NRED_VCNGUARD_QUARANTINE:-300}  # 隔离时长（秒）
LOG=${NRED_VCNGUARD_LOG:-/var/log/nred-vcnguard.log}
DRYRUN=0
MODE=stream
REPLAY=

while [ $# -gt 0 ]; do
    case "$1" in
        --replay) MODE=replay; REPLAY="$2"; shift 2 ;;
        --dry-run) DRYRUN=1; shift ;;
        *) shift ;;
    esac
done

stamp() { date '+%Y-%m-%d %H:%M:%S'; }
log() { printf '%s %s\n' "$(stamp)" "$*" >>"$LOG"; }

# 内核日志行首时间 -> epoch；失败返回 0
to_epoch() {
    local ts
    ts=$(printf '%s' "$1" | cut -c1-19)
    date -j -f "%Y-%m-%d %H:%M:%S" "$ts" +%s 2>/dev/null || echo 0
}

hangs=()            # 窗口内的挂死 epoch
quarantine_until=0
tripped=0
kills=0
trip_at=0
escalated=0

kill_decoders() {
    local pids
    pids=$(pgrep -x VTDecoderXPCService 2>/dev/null | tr '\n' ' ')
    [ -z "$pids" ] && return 0
    if [ "$DRYRUN" = "1" ]; then
        log "DRYRUN would kill VTDecoderXPCService: $pids"
        return 0
    fi
    # shellcheck disable=SC2086
    kill -9 $pids 2>/dev/null
    kills=$((kills + 1))
    log "killed VTDecoderXPCService: $pids (total kills=$kills)"
}

# 隔离期内即使没有新日志也要周期性清理解码器
quarantine_ticker() {
    while :; do
        sleep 5
        [ "$(date +%s)" -lt "$quarantine_until" ] || break
        kill_decoders
    done
}

on_hang() {
    local line="$1" now idx
    now=$(to_epoch "$line")
    [ "$now" = "0" ] && now=$(date +%s)

    hangs+=("$now")
    # 丢弃窗口外的记录
    local kept=()
    for idx in "${hangs[@]}"; do
        [ $((now - idx)) -le "$WINDOW" ] && kept+=("$idx")
    done
    hangs=("${kept[@]}")

    local n=${#hangs[@]}

    # 隔离已经在跑，却仍有新的挂死（且距上次动作超过 30s）：说明清解码器不足以致停风暴。
    if [ "$trip_at" -gt 0 ] && [ $((now - trip_at)) -ge 30 ] && [ "$n" -ge "$THRESHOLD" ] \
        && [ "$now" -lt "$quarantine_until" ] && [ "$escalated" = "0" ]; then
        escalated=1
        log "ESCALATE: 隔离期第 $((now - trip_at))s 仍出现挂死，清理解码器未能止停风暴（该现场对内核侧收敛很关键）"
    fi

    if [ "$n" -ge "$THRESHOLD" ] && [ "$now" -ge "$quarantine_until" ]; then
        quarantine_until=$((now + QUARANTINE))
        tripped=$((tripped + 1))
        trip_at=$now
        log "TRIP #$tripped: ${n} 次 VCN0Dec 挂死在 ${WINDOW}s 内；进入 ${QUARANTINE}s 解码隔离"
        kill_decoders
        quarantine_ticker &
    fi
}

handle() {
    case "$1" in
        *VCN0Dec*"is hung"*) on_hang "$1" ;;
        *VCN0Dec*"event timeout"*)
            # 只计数，不重复触发；真正的判定用 is hung
            ;;
    esac
}

log "start mode=$MODE window=${WINDOW}s threshold=$THRESHOLD quarantine=${QUARANTINE}s dryrun=$DRYRUN"

if [ "$MODE" = "replay" ]; then
    [ -r "$REPLAY" ] || { log "replay file unreadable: $REPLAY"; exit 1; }
    while IFS= read -r line; do handle "$line"; done <"$REPLAY"
    log "replay done: hangs_seen=${#hangs[@]} trips=$tripped kills=$kills"
    exit 0
fi

# 流模式：内核日志实时
exec 3< <(/usr/bin/log stream --style compact \
    --predicate 'process == "kernel" AND eventMessage CONTAINS "VCN0Dec"' 2>/dev/null)

while IFS= read -r line <&3; do
    handle "$line"
done
log "log stream ended"
