#!/bin/bash
# 在 work1 上安装开机自启的采集器（LaunchDaemon），并把探针脚本放到位。
# 用法：tools/nred-install-collect.sh [host]
set -eu
HOST=${1:-work1}
S="ssh -o ConnectTimeout=6 -o StrictHostKeyChecking=accept-new $HOST"
[ -f tools/nred-collect.sh ] || { echo "请在仓库根目录执行"; exit 1; }

$S 'mkdir -p ~/nred/bin'
scp -q tools/nred-collect.sh tools/nred-probe-init.sh $HOST:~/nred/bin/
$S 'S() { echo 1991 | sudo -S -p "" "$@"; }; \
  S chmod +x ~/nred/bin/nred-collect.sh ~/nred/bin/nred-probe-init.sh; \
  S cp ~/nred/bin/nred-collect.sh /usr/local/bin/nred-collect.sh; \
  S chmod +x /usr/local/bin/nred-collect.sh; \
  printf "%s\n" \
"<?xml version=\"1.0\" encoding=\"UTF-8\"?>" \
"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">" \
"<plist version=\"1.0\"><dict>" \
"  <key>Label</key><string>com.nred.collect</string>" \
"  <key>ProgramArguments</key><array><string>/bin/bash</string><string>/usr/local/bin/nred-collect.sh</string></array>" \
"  <key>RunAtLoad</key><true/>" \
"  <key>KeepAlive</key><true/>" \
"  <key>StandardOutPath</key><string>/Users/hl-king/nred-logs/daemon.out</string>" \
"  <key>StandardErrorPath</key><string>/Users/hl-king/nred-logs/daemon.err</string>" \
"</dict></plist>" > /tmp/com.nred.collect.plist; \
  S cp /tmp/com.nred.collect.plist /Library/LaunchDaemons/com.nred.collect.plist; \
  S chown root:wheel /Library/LaunchDaemons/com.nred.collect.plist; \
  S chmod 644 /Library/LaunchDaemons/com.nred.collect.plist; \
  S launchctl bootout system/com.nred.collect 2>/dev/null; \
  S launchctl bootstrap system /Library/LaunchDaemons/com.nred.collect.plist; \
  S launchctl kickstart -k system/com.nred.collect; \
  sleep 2; echo "daemon:"; S launchctl print system/com.nred.collect 2>/dev/null | grep -E "state|last exit" | head -3'
echo "采集器已安装；日志：~/nred-logs/{events,snap}.log 与 ESP:/nred-logs"
