#!/usr/bin/env bash
# §H.4-SNAP／§RES-FALLBACK：要求的顯示模式不在表裡時挑同比例較大模式與重試順序（src/display_mode_pick.h）。
# 只用標準函式庫，不連 Windows API。執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${1:-$ROOT/temp/display_mode_pick_extra}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$ROOT/Sunshine/src" "$HERE/test_display_mode_pick_extra.cpp" -o "$OUT/test_display_mode_pick_extra.exe"
"$OUT/test_display_mode_pick_extra.exe"
