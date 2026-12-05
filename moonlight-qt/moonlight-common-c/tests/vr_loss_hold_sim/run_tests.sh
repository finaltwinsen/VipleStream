#!/bin/bash
# §VR-AV1-LOSS：這個目錄的測試全部跑一遍（先編、再跑）。任何一項沒過就回傳非 0。說明見 README.md。
#
#   bash run_tests.sh               逐項情境＋舊行為的差分測試＋hold 場次的亂數不變式（約 30 秒）
#   bash run_tests.sh --ref <提交>  差分測試的「改動前」改用那個提交的 VideoDepacketizer.c（預設自動找改動前的提交）
#   bash run_tests.sh --mutate      最後再跑變異測試（約多 3～4 分鐘）
#
# 需要 gcc、bash、python 3；Windows 上用 MSYS2 ucrt64：export PATH=/c/msys64/ucrt64/bin:$PATH
# 產物放在 $LHSIM_BUILD（預設是這個目錄底下的 build/）。
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE" || exit 2
export PYTHONIOENCODING=utf-8
REF=""; MUTATE=""
while [ $# -gt 0 ]; do
  case "$1" in
    --mutate) MUTATE=1 ;;
    --ref) REF="$2"; shift ;;
    *) echo "usage: run_tests.sh [--ref <commit>] [--mutate]"; exit 2 ;;
  esac
  shift
done
PY=python3; command -v python3 >/dev/null 2>&1 && python3 -c "" 2>/dev/null || PY=python

if [ -n "$REF" ]; then bash build.sh --ref "$REF" || exit 1; else bash build.sh || exit 1; fi

rc=0
step() {  # 名稱 指令…
  local name="$1"; shift
  echo "=== $name"
  "$@" || { echo "=== $name: FAILED"; rc=1; }
}
step "scenarios" $PY scen.py
step "legacy behaviour, old vs new (diff)" $PY diff.py
step "hold invariants (fuzz)" $PY fuzz.py
[ -n "$MUTATE" ] && step "mutation tests" $PY mutate.py
echo "=== vr_loss_hold_sim: $([ $rc = 0 ] && echo ALL PASS || echo FAILED)"
exit $rc
