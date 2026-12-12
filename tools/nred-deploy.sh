#!/bin/sh
# nred-deploy.sh — 在目标机（macOS 或 Linux/NixOS）本机运行的 EFI 部署 / boot-args 管理脚本
#
# 用法：
#   ./nred-deploy.sh status
#   ./nred-deploy.sh args --add "-NRedNoSubmitGuard"
#   ./nred-deploy.sh args --del "-NRedNoSubmitGuard"
#   ./nred-deploy.sh args --reset                    # 恢复成 base（不带任何附加参数）
#   ./nred-deploy.sh deploy --kext /tmp/xxx/NootedRed.kext [--label 719c5ae]
#
# 环境变量：NRED_SUDO_PASS（默认 1991）、NRED_ESP_DEV（macOS 默认 disk0s1）、
#          NRED_ESP_DEV_LINUX（默认 /dev/nvme0n1p1）
#
# 规则：
#  - config.plist 始终由 config.plist.nred-base + nred-bootargs-extra.txt 生成，只改 boot-args 那一行
#  - 每次改动前把当前 config 备份为 config.plist.bak-<时间戳>
#  - 换 kext 前把当前 kext 备份为 NootedRed.kext.<md5>
#  - 结束前 sync 并卸载 ESP
set -e

ESP_MAC=${NRED_ESP_DEV:-disk0s1}
ESP_LINUX=${NRED_ESP_DEV_LINUX:-/dev/nvme0n1p1}
SUDO_PASS=${NRED_SUDO_PASS:-1991}
OSK=$(uname -s)

s() { if [ "$(id -u)" = 0 ]; then "$@"; else printf '%s\n' "$SUDO_PASS" | sudo -S -p "" "$@"; fi; }

hash_of() {
  if command -v md5sum >/dev/null 2>&1; then md5sum "$1" | cut -d' ' -f1; else md5 -q "$1"; fi
}

mount_esp() {
  if [ "$OSK" = Darwin ]; then
    MP=/Volumes/EFI
    s diskutil mount "$ESP_MAC" >/dev/null 2>&1 || true
  else
    MP=/tmp/esp
    s mkdir -p "$MP"
    mountpoint -q "$MP" 2>/dev/null || s mount -t vfat "$ESP_LINUX" "$MP"
  fi
  OC="$MP/EFI/OC"
  [ -d "$OC" ] || { echo "错误：找不到 $OC"; exit 1; }
  KEXTS="$OC/Kexts"
  BASE="$OC/config.plist.nred-base"
  EXTRA="$OC/nred-bootargs-extra.txt"
}

unmount_esp() {
  s sync
  if [ "$OSK" = Darwin ]; then
    s diskutil unmount "$ESP_MAC" >/dev/null 2>&1 && echo "ESP 已卸载" || echo "警告：ESP 卸载失败"
  else
    if mountpoint -q "$MP"; then s umount "$MP" && echo "ESP 已卸载"; fi
  fi
}

ensure_base() {
  if [ ! -f "$BASE" ]; then
    s cp "$OC/config.plist" "$BASE"
    echo "已建立 base 快照：$BASE"
  fi
  [ -f "$EXTRA" ] || s touch "$EXTRA"
}

base_string_line() {
  awk '/<key>boot-args<\/key>/{f=1;next} f&&/<string>/{print;exit}' "$BASE"
}

apply_args() {
  bline=$(base_string_line)
  [ -n "$bline" ] || { echo "错误：base 里找不到 boot-args"; exit 1; }
  extras=$( [ -s "$EXTRA" ] && tr '\n' ' ' < "$EXTRA" || true )
  extras=$(printf '%s' "$extras" | sed -e 's/^ *//' -e 's/ *$//')
  newline=$(printf '%s\n' "$bline" | awk -v add="$extras" '{
      i=index($0,"<string>"); j=index($0,"</string>");
      pre=substr($0,1,i+7); inner=substr($0,i+8,j-i-8); suf=substr($0,j);
      if (add=="") print pre inner suf; else print pre inner " " add suf;
    }')
  printf '%s\n' "$bline" > /tmp/nred-bline.old
  printf '%s\n' "$newline" > /tmp/nred-bline.new
  TS=$(date +%Y%m%d-%H%M%S)
  s cp "$OC/config.plist" "$OC/config.plist.bak-$TS"
  awk -v old="$bline" -v new="$newline" '{ if ($0==old) { print new; next } print }' "$BASE" > /tmp/nred-config.new
  lines_base=$(wc -l < "$BASE"); lines_new=$(wc -l < /tmp/nred-config.new)
  [ "$lines_base" = "$lines_new" ] || { echo "错误：生成的行数不一致"; exit 1; }
  diff /tmp/nred-bline.old /tmp/nred-bline.new | sed -n '3p' >/dev/null || true
  s cp /tmp/nred-config.new "$OC/config.plist"
  echo "boot-args 附加参数: ${extras:-（无）}"
  echo "config=$(hash_of "$OC/config.plist")  备份=config.plist.bak-$TS"
}

cmd_args() {
  ensure_base
  case "$1" in
    --add)
      [ -n "$2" ] || { echo "用法：args --add \"-Xxx\""; exit 1; }
      if grep -qx -- "$2" "$EXTRA" 2>/dev/null; then echo "已存在：$2"; else s sh -c "printf '%s\n' '$2' >> '$EXTRA'"; fi
      apply_args ;;
    --del)
      [ -n "$2" ] || { echo "用法：args --del \"-Xxx\""; exit 1; }
      if [ -s "$EXTRA" ]; then
        s sh -c "grep -vx -- '$2' '$EXTRA' > /tmp/nred-extra.new || true; cp /tmp/nred-extra.new '$EXTRA'"
      fi
      apply_args ;;
    --reset)
      s sh -c ": > '$EXTRA'"
      apply_args ;;
    *) echo "用法：args --add|--del ARG | --reset"; exit 1 ;;
  esac
  echo "--- 当前 boot-args ---"
  s awk '/<key>boot-args<\/key>/{f=1;next} f&&/<string>/{print;exit}' "$OC/config.plist"
}

cmd_deploy() {
  KSRC=$1; LABEL=${2:-}
  [ -d "$KSRC" ] || { echo "错误：$KSRC 不存在"; exit 1; }
  [ -f "$KSRC/Contents/MacOS/NootedRed" ] || { echo "错误：$KSRC 里没有 Contents/MacOS/NootedRed"; exit 1; }
  NEW=$(hash_of "$KSRC/Contents/MacOS/NootedRed")
  if [ -d "$KEXTS/NootedRed.kext" ]; then
    CUR=$(hash_of "$KEXTS/NootedRed.kext/Contents/MacOS/NootedRed")
    if [ "$CUR" = "$NEW" ]; then
      s sh -c "printf 'kext=%s\ngit=%s\ntime=%s\n' '$NEW' '${LABEL:--}' \"\$(date '+%Y-%m-%d %H:%M:%S')\" > '$OC/nred-deployed.txt'"
      echo "已是该版本，无需替换：kext=$NEW ${LABEL:+git=$LABEL}"
      return 0
    fi
  fi
  NEED_KB=$(du -s "$KSRC" | awk '{print $1}')
  FREE_KB=$(df -k "$MP" | awk 'NR==2{print $4}')
  if [ -d "$KEXTS/NootedRed.kext" ]; then
    CUR=$(hash_of "$KEXTS/NootedRed.kext/Contents/MacOS/NootedRed")
    if [ ! -d "$KEXTS/NootedRed.kext.$CUR" ]; then
      if [ "$FREE_KB" -lt $((NEED_KB + 2048)) ]; then
        echo "警告：ESP 剩余 ${FREE_KB}K，不足备份 ${NEED_KB}K，跳过备份"
      else
        s cp -R "$KEXTS/NootedRed.kext" "$KEXTS/NootedRed.kext.$CUR" \
          && echo "已备份当前 kext：NootedRed.kext.$CUR" \
          || echo "警告：备份失败（剩余 ${FREE_KB}K），继续部署"
        FREE_KB=$(df -k "$MP" | awk 'NR==2{print $4}')
      fi
    fi
  fi
  if [ "$FREE_KB" -lt $((NEED_KB + 1024)) ]; then
    echo "错误：ESP 剩余 ${FREE_KB}K 不足以放入新 kext（需 ${NEED_KB}K）"
    echo "请先清理 $KEXTS 下的旧 NootedRed.kext.* 备份"
    exit 1
  fi
  s rm -rf "$KEXTS/NootedRed.kext"
  s cp -R "$KSRC" "$KEXTS/NootedRed.kext"
  OUTFILE="$OC/nred-deployed.txt"
  s sh -c "printf 'kext=%s\ngit=%s\ntime=%s\n' '$NEW' '${LABEL:--}' \"\$(date '+%Y-%m-%d %H:%M:%S')\" > '$OUTFILE'"
  echo "部署完成：kext=$NEW ${LABEL:+git=$LABEL}"
}

cmd_status() {
  K=""
  [ -d "$KEXTS/NootedRed.kext" ] && K=$(hash_of "$KEXTS/NootedRed.kext/Contents/MacOS/NootedRed")
  echo "OS=$OSK  ESP=$MP"
  echo "kext=${K:-未安装}"
  echo "config=$(hash_of "$OC/config.plist")"
  echo "base=$( [ -f "$BASE" ] && hash_of "$BASE" || echo 未建立 )"
  echo "附加参数: $( [ -s "$EXTRA" ] && tr '\n' ' ' < "$EXTRA" || echo 无 )"
  echo "boot-args:"
  awk '/<key>boot-args<\/key>/{f=1;next} f&&/<string>/{print;exit}' "$OC/config.plist"
  echo "kext 备份: $(ls "$KEXTS" | grep -c '^NootedRed\.kext\.' || true) 份"
}

# ---- 入口 ----
case "$1" in
  status) mount_esp; cmd_status; unmount_esp ;;
  args)   mount_esp; shift; cmd_args "$@"; unmount_esp ;;
  deploy)
    shift
    KSRC=""; LABEL=""
    while [ $# -gt 0 ]; do
      case "$1" in
        --kext) KSRC=$2; shift 2 ;;
        --label) LABEL=$2; shift 2 ;;
        *) echo "未知参数：$1"; exit 1 ;;
      esac
    done
    mount_esp; cmd_deploy "$KSRC" "$LABEL"; unmount_esp ;;
  *) echo "用法：$0 status | args --add|--del ARG | args --reset | deploy --kext PATH [--label SHA]"; exit 1 ;;
esac
