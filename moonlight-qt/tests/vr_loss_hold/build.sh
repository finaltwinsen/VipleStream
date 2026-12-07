#!/usr/bin/env bash
# §VR-LOSS-HOLD-SHOW 單元測試：開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
APP=${APPDIR:-$HERE/../../app}
OUTDIR=${OUTDIR:-$HERE/../../../temp/vr_loss_hold}
mkdir -p "$OUTDIR"
g++ -std=c++17 -O1 -Wall -Wextra -I"$APP" "$HERE/losshold_test.cpp" -o "$OUTDIR/losshold_test.exe"
"$OUTDIR/losshold_test.exe"
