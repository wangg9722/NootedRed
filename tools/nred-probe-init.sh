#!/bin/bash
# 在校准 14 上 VADecoder 字段布局用：
#   1) 起一个真实解码（默认 HEVC，除非传入别的样本），
#   2) 等 VTDecoderXPCService 出现，
#   3) lldb 断在 AMDRadeonVADriver2 的 VADecoder::Init 入口，dump $rdi 附近对象内存。
# 结果写 ~/nred-logs/probe-<时间>.log，并同步到 ESP/nred-logs。
# 用法：sudo nred-probe-init.sh [样本路径] [镜像内偏移，默认 0x3FA4(14.8.9)]
set -u
SAMPLE=${1:-$HOME/nred-test/avc1080.mp4}
INIT_OFF=${2:-0x3FA4}
OUT=$HOME/nred-logs/probe-$(date '+%Y%m%d-%H%M%S').log
IMGK='AMDRadeonVADriver2'
mkdir -p "$HOME/nred-logs"
exec >"$OUT" 2>&1
echo "probe start $(date '+%F %T') sample=$SAMPLE init_off=$INIT_OFF"

# 触发一次解码，让它把 VTDecoderXPCService 拉起来
[ -x "$HOME/bin/vdec_mode" ] && "$HOME/bin/vdec_mode" "$SAMPLE" 40 >/dev/null 2>&1 &

for i in $(seq 1 20); do
  PID=$(pgrep -n VTDecoderXPCService 2>/dev/null || true)
  [ -n "${PID:-}" ] && break
  sleep 0.5
done
if [ -z "${PID:-}" ]; then echo "未等到 VTDecoderXPCService"; exit 1; fi
echo "attach pid=$PID"

# 取该进程里 VADriver2 的加载基址
BASE=$(vmmap --summary "$PID" 2>/dev/null | awk -v img="$IMGK" '$0 ~ img {print $1; exit}')
if [ -z "${BASE:-}" ]; then
  BASE=$(vmmap -w "$PID" 2>/dev/null | awk -v img="$IMGK" '$0 ~ img {print $1; exit}')
fi
echo "image base=${BASE:-unknown}"
[ -z "${BASE:-}" ] && exit 1

ADDR=$(printf '0x%x' $((BASE + INIT_OFF)))
echo "breakpoint ${ADDR}"

lldb -p "$PID" -o "process attach --pid $PID" \
  -o "breakpoint set --address $ADDR" \
  -o "continue" \
  -o "register read rdi rsi rdx" \
  -o "memory read --size 8 --count 64 \$rdi+0x40" \
  -o "memory read --size 4 --count 40 \$rdi+0x140" \
  -o "thread list" \
  -o "detach" -o "quit" </dev/null

echo "probe done $(date '+%F %T')"
if [ -d /Volumes/EFI/nred-logs ]; then tail -c 200000 "$OUT" > "/Volumes/EFI/nred-logs/$(basename "$OUT")" 2>/dev/null; fi
