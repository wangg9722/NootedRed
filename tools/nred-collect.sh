#!/bin/bash
# work1 上常驻采集：把 VCN / GPURestart / 守卫相关事件与属性快照持续写到
#   /Users/hl-king/nred-logs（本地，供 ssh 读）
#   /Volumes/EFI/nred-logs（ESP/FAT，机器挂死后从 nixos 直接读）
# 由 LaunchDaemon 开机启动，与是否登录无关。
DIR_LOCAL=/Users/hl-king/nred-logs
DIR_ESP=/Volumes/EFI/nred-logs
EVT=$DIR_LOCAL/events.log
SNAP=$DIR_LOCAL/snap.log
CAP=200000        # ESP 上每个文件最多保留 200KB
umask 022         # 让 root 写的日志对普通用户可读（挂死后用 ssh 直接取）
mkdir -p "$DIR_LOCAL"

# ESP 不主动挂载：只在它本来就挂着（/Volumes/EFI/nred-logs 已存在）时才顺带同步一份，
# 避免为了写日志去动系统盘。主副本始终在 ~/nred-logs。
esp_ready() { [ -d "$DIR_ESP" ]; }

rot_local() {  # 本地超过 2MB 就掐掉前半
  for f in "$EVT" "$SNAP"; do
    [ -f "$f" ] || continue
    sz=$(stat -f%z "$f" 2>/dev/null || echo 0)
    if [ "$sz" -gt 2000000 ]; then
      tail -c 500000 "$f" > "$f.tmp" && mv "$f.tmp" "$f"
    fi
  done
}

esp_sync() {
  esp_ready || return 0
  for f in "$EVT" "$SNAP"; do
    [ -f "$f" ] || continue
    tail -c "$CAP" "$f" > "$DIR_ESP/$(basename "$f")" 2>/dev/null
  done
}

echo "collector start $(date '+%F %T') uptime=$(uptime)" >> "$EVT"

# 内核事件流（只留与 GPU/解码相关的行，避免刷爆分区）
log stream --level debug --predicate \
  'eventMessage CONTAINS "VCN" OR eventMessage CONTAINS "GPURestart" OR eventMessage CONTAINS "decode guard" OR eventMessage CONTAINS "AMDRadeon" OR eventMessage CONTAINS "VTDecoder"' \
  >> "$EVT" 2>&1 &
STREAM_PID=$!

n=0
while :; do
  n=$((n + 1))
  {
    printf '\n== %s boot=%s up=%s\n' "$(date '+%H:%M:%S')" \
      "$(sysctl -n kern.boottime 2>/dev/null | sed 's/.*sec = \([0-9]*\).*/\1/')" \
      "$(uptime | sed 's/.*up //;s/,.*//')"
    ioreg -lw0 2>/dev/null | grep -E '"NRed(DecodeGuard|VCN|Legacy)' \
      | sed -E 's/^[[:space:]|]*([^ ]*) = /\1: /' | sed 's/[[:space:]]+/ /g'
    pgrep -fl VTDecoderXPCService 2>/dev/null | head -6
  } >> "$SNAP" 2>&1

  # GPU 重启报告（挂死现场）落地一份
  for g in /Library/Logs/DiagnosticReports/*.gpuRestart; do
    [ -f "$g" ] || continue
    b=$(basename "$g")
    if [ ! -f "$DIR_LOCAL/$b" ]; then
      cp "$g" "$DIR_LOCAL/$b" 2>/dev/null
    fi
  done

  rot_local
  # ESP 每 3 个周期同步一次，减少 FAT 写压力
  [ $((n % 3)) -eq 0 ] && esp_sync
  sleep 5
done
