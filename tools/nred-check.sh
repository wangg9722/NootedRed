#!/bin/bash
# work1 上机体检：等主机上线 → 汇总系统/kext/守卫属性/解码自测/VCN 挂死日志/崩溃记录。
# 用法：tools/nred-check.sh [host] [等待秒数]
set -u
HOST=${1:-work1}
WAIT=${2:-240}
SSH_OPTS="-o ConnectTimeout=5 -o StrictHostKeyChecking=accept-new -o BatchMode=yes"

say() { printf '\n=== %s ===\n' "$1"; }

say "等待 $HOST 上线（最多 ${WAIT}s）"
start=$(date +%s)
until ssh $SSH_OPTS "$HOST" true 2>/dev/null; do
  now=$(date +%s)
  if [ $((now - start)) -ge "$WAIT" ]; then
    echo "超时：${WAIT}s 内 $HOST 未响应 ssh"
    exit 2
  fi
  sleep 5
done
echo "已上线，用时 $(( $(date +%s) - start ))s"

say "系统 / 运行时长"
ssh $SSH_OPTS "$HOST" 'sw_vers -productVersion; uname -r; uptime'

say "已加载 NootedRed"
ssh $SSH_OPTS "$HOST" 'kmutil showloaded 2>/dev/null | grep -i nooted || true'

say "EFI 中 kext md5 与部署标记"
ssh $SSH_OPTS "$HOST" 'S() { echo 1991 | sudo -S -p "" "$@"; }; \
  S diskutil mount disk0s1 >/dev/null 2>&1; \
  K=/Volumes/EFI/EFI/OC/Kexts; \
  echo "kext_md5=$(md5 -q "$K/NootedRed.kext/Contents/MacOS/NootedRed" 2>/dev/null)"; \
  cat /Volumes/EFI/EFI/OC/nred-deployed.txt 2>/dev/null; \
  echo "backups:"; ls "$K" 2>/dev/null | grep NootedRed; \
  S diskutil unmount disk0s1 >/dev/null 2>&1 || true'

say "守卫 / VCN 属性"
ssh $SSH_OPTS "$HOST" 'ioreg -lw0 2>/dev/null | grep -E \
  "NRedDecodeGuard|NRedDecodeGuardMiss|NRedVCNUserApplied|NRedVCNRequested|NRedVCNEngine|NRedVCNLastHardwareInit|NRedVCNDeviceID" || true'

say "守卫缺失进程身份（若有 MissPid）"
ssh $SSH_OPTS "$HOST" 'PID=$(ioreg -lw0 2>/dev/null | sed -n "s/.*\"NRedDecodeGuardMissPid\" = \([0-9][0-9]*\).*/\1/p" | head -1); \
  if [ -n "${PID:-}" ]; then ps -p "$PID" -o pid,%cpu,comm 2>/dev/null || echo "pid $PID 已退出"; else echo "无 MissPid 记录"; fi'

say "VCN 挂死 / GPU 重启日志（近 25 分钟）"
ssh $SSH_OPTS "$HOST" 'echo 1991 | sudo -S -p "" log show --last 25m 2>/dev/null \
  | grep -iE "VCN0Dec|GPURestart|FenceNotRetired|decode guard" | tail -25 || true'

say "崩溃记录"
ssh $SSH_OPTS "$HOST" 'ls -t /Library/Logs/DiagnosticReports/Kernel-*.panic 2>/dev/null | head -3; \
  P=$(ls -t /Library/Logs/DiagnosticReports/Kernel-*.panic 2>/dev/null | head -1); \
  if [ -n "${P:-}" ]; then echo "-- $P"; grep -oE "userspace watchdog timeout.*|Panicked task.*" "$P" 2>/dev/null | head -3; fi'

say "硬解自测（20 帧）"
ssh $SSH_OPTS "$HOST" '[ -x ~/bin/vdec_mode ] && ~/bin/vdec_mode ~/nred-test/avc1080.mp4 20 2>&1 | tail -4 || echo "无 ~/bin/vdec_mode"'

say "完成"
