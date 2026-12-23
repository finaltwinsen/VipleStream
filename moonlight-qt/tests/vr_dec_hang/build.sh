#!/usr/bin/env bash
# §VR-DEC-HANG「解碼器長時間沒有進展就重建」的單元測試（不連 Qt／OpenXR／common-c）：
# 開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTEXE:-$HERE/../../../temp/vr_dec_hang/hang_test.exe}
mkdir -p "$(dirname "$OUT")"
g++ -std=c++17 -O1 -Wall -Wextra -I"$HERE/../../app" "$HERE/hang_test.cpp" -o "$OUT"
"$OUT"
