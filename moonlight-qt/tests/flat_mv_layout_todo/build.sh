#!/usr/bin/env bash
# §FLAT-MV-LAYOUT：主機有黑邊或螢幕旋轉時向量格補零與轉正（src/flat_mv_layout.h）單元測試。
# 只用標準函式庫。執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${1:-$ROOT/temp/flat_mv_layout_todo}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$ROOT/Sunshine/src" "$HERE/test_flat_mv_layout_todo.cpp" -o "$OUT/test_flat_mv_layout_todo.exe"
"$OUT/test_flat_mv_layout_todo.exe"
