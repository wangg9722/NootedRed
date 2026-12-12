#!/bin/bash
# 一条命令把 work1 的现场拉回本机：采集器日志 + GPU 重启报告。
# ssh 不需要登录即可连接（sshd 开机即起），所以「挂死前的那一分钟」也能抓。
# 用法：tools/nred-pull-logs.sh [host]
set -u
HOST=${1:-work1}
OUT=docs/nred-logs-$(date '+%Y%m%d-%H%M%S')
mkdir -p "$OUT"
rsync -az --timeout=15 -e 'ssh -o ConnectTimeout=6' \
  "$HOST:/Users/hl-king/nred-logs/" "$OUT/" 2>/dev/null \
  || scp -q "$HOST:~/nred-logs/*" "$OUT/" 2>/dev/null
echo "拉回：$OUT"
ls -1 "$OUT" 2>/dev/null | head -20
echo "--- 最近事件 ---"
tail -8 "$OUT/events.log" 2>/dev/null
echo "--- 最近快照 ---"
tail -12 "$OUT/snap.log" 2>/dev/null
