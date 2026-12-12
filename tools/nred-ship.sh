#!/bin/sh
# nred-ship.sh — 在本机（macOS 开发机）调用的入口脚本：
#   构建指定 git 提交 → 传到 work1 → 调 nred-deploy.sh 完成 EFI 部署 / boot-args 修改
#
# 用法：
#   ./tools/nred-ship.sh status                          [--host work1]
#   ./tools/nred-ship.sh args --del "-NRedNoSubmitGuard" [--host work1]
#   ./tools/nred-ship.sh args --add "-NRedNoSubmitGuard"
#   ./tools/nred-ship.sh args --reset
#   ./tools/nred-ship.sh deploy --git 719c5ae            [--host work1] [--worktree /tmp/nred-prea]
#   ./tools/nred-ship.sh deploy --kext /path/NootedRed.kext
#
# 约定：远端脚本与 tar 都放 /tmp/nred-ship/，远端 sudo 密码 1991（可用 NRED_SUDO_PASS 覆盖）
set -e

HOST=work1
WORKTREE=${NRED_WORKTREE:-/tmp/nred-prea}
REPO_ROOT=$(cd "$(dirname "$0")/.." && pwd)
SUDO_PASS=${NRED_SUDO_PASS:-1991}
REMOTE=/tmp/nred-ship
DD=/tmp/nred-ship-dd

ship() {
  ssh "$HOST" "rm -rf $REMOTE && mkdir -p $REMOTE"
  scp -q "$REPO_ROOT/tools/nred-deploy.sh" "$HOST:$REMOTE/nred-deploy.sh"
  ssh "$HOST" "chmod +x $REMOTE/nred-deploy.sh"
}

run_remote() {
  ssh "$HOST" "NRED_SUDO_PASS=$SUDO_PASS sh $REMOTE/nred-deploy.sh $*"
}

do_status() {
  ship
  run_remote status
}

do_args() {
  ship
  if [ "$1" = "--reset" ]; then
    run_remote "args --reset"
  else
    run_remote "args $1 \"$2\""
  fi
}

build_git() {
  SHA=$1
  [ -d "$WORKTREE/.git" ] || [ -f "$WORKTREE/.git" ] || { echo "错误：工作树 $WORKTREE 不存在"; exit 1; }
  ( cd "$WORKTREE" && git checkout -q --detach "$SHA" )
  ( cd "$WORKTREE" && xcodebuild -project NootedRed.xcodeproj -scheme NootedRed \
      -configuration Release -derivedDataPath "$DD" build >/tmp/nred-ship-build.log 2>&1 )
  [ -d "$DD/Build/Products/Release/NootedRed.kext" ] || { echo "错误：构建失败，见 /tmp/nred-ship-build.log"; exit 1; }
  echo "$DD/Build/Products/Release/NootedRed.kext"
}

do_deploy() {
  KEXT=$1; LABEL=$2
  ship
  ssh "$HOST" "rm -rf $REMOTE/kext && mkdir -p $REMOTE/kext"
  ( cd "$(dirname "$KEXT")" && tar cf - "$(basename "$KEXT")" ) | ssh "$HOST" "tar xf - -C $REMOTE/kext"
  KREMOTE="$REMOTE/kext/$(basename "$KEXT")"
  run_remote "deploy --kext $KREMOTE --label ${LABEL:--}"
}

CMD=$1; shift || true
KEXT=""
GIT=""
while [ $# -gt 0 ]; do
  case "$1" in
    --host) HOST=$2; shift 2 ;;
    --worktree) WORKTREE=$2; shift 2 ;;
    --git) GIT=$2; shift 2 ;;
    --kext) KEXT=$2; shift 2 ;;
    *) EXTRA_ARGS="$EXTRA_ARGS $1"; shift ;;
  esac
done

case "$CMD" in
  status) do_status ;;
  args)
    # EXTRA_ARGS 形如 " --del -NRedNoSubmitGuard"
    set -- $EXTRA_ARGS
    do_args "$1" "$2" ;;
  deploy)
    if [ -n "$GIT" ]; then KEXT=$(build_git "$GIT"); [ -n "$LABEL" ] || LABEL=$GIT
    elif [ -n "$KEXT" ]; then [ -n "$LABEL" ] || LABEL="-"
    else echo "错误：deploy 需要 --git 或 --kext"; exit 1; fi
    do_deploy "$KEXT" "$LABEL" ;;
  *) echo "用法：$0 status | args --add|--del ARG | args --reset | deploy --git SHA | deploy --kext PATH"; exit 1 ;;
esac
