#!/usr/bin/env bash
# §VR-HUD：server 端 STATS log 用的狀態名稱（gpu_state_name／fovea_state_name／format_log）測試（不連 Qt／SDL／網路）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTDIR:-$ROOT/temp/vr_hud_names}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$ROOT/Sunshine" -I"$ROOT/Sunshine/third-party" \
  "$HERE/hud_names_test.cpp" -o "$OUT/hud_names_test.exe"
"$OUT/hud_names_test.exe"
echo "RESULT PASS"
