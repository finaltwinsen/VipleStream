#!/usr/bin/env bash
# §LOWRECV-HOST：內容更新慢 vs 主機供幀不足（streaming/video/lowrecvcause.h）的兩分鐘靜止桌面模擬。
# 只用標準函式庫。執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
APP=${APPDIR:-$HERE/../../app}
OUT=${1:-$HERE/../../../temp/low_recv_two_min}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$APP" "$HERE/test_low_recv_two_min.cpp" -o "$OUT/test_low_recv_two_min.exe"
"$OUT/test_low_recv_two_min.exe"
