#!/usr/bin/env bash
# §REVIEW-1224 P6-8 補幀貼圖跟著視窗放大的單元測試，不需要 Qt、SDL、GPU。
# 執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
INC=${INCDIR:-$HERE/../../app/streaming}
OUT=${OUTDIR:-$HERE/../../../temp/fruc_resize}
mkdir -p "$OUT"
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -I$INC"
g++ $FLAGS "$HERE/test_fruc_resize.cpp" -o "$OUT/test_fruc_resize"
if "$OUT/test_fruc_resize"; then
  echo "RESULT PASS"
  exit 0
fi
echo "RESULT FAIL"
exit 1
