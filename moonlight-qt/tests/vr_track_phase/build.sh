#!/usr/bin/env bash
# §VR-TRACK-LOCK 單元測試與模擬（不連 Qt／SDL／OpenXR）：開發機 msys2 ucrt64 或 Linux 的 g++。
# 執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
APP=${APPDIR:-$HERE/../../app}
OUTDIR=${OUTDIR:-$HERE/../../../temp/vr_track_phase}
mkdir -p "$OUTDIR"
g++ -std=c++17 -O2 -Wall -Wextra -I"$APP" "$HERE/track_phase_test.cpp" -o "$OUTDIR/track_phase_test.exe"
"$OUTDIR/track_phase_test.exe"
