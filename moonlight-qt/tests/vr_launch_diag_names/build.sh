#!/usr/bin/env bash
# §VR-RELAUNCH-DIAG：vr_steam_relaunch.h 的診斷原因名稱、track 狀態名稱與安全格式化測試（不連 Qt／SDL／網路）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTDIR:-$ROOT/temp/vr_launch_diag_names}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$ROOT/Sunshine" \
  "$HERE/launch_diag_test.cpp" -o "$OUT/launch_diag_test.exe"
"$OUT/launch_diag_test.exe"
echo "RESULT PASS"
