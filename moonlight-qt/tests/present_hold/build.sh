#!/usr/bin/env bash
# §PRESENT-HOLD：Vulkan 補幀真幀／補幀螢幕停留時間統計（present_hold.h）的單元測試。
# 不需要 Qt、SDL、Vulkan；執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
INC=${INCDIR:-$HERE/../../app/streaming/video/ffmpeg-renderers}
OUT=${OUTDIR:-$HERE/../../../temp/present_hold}
mkdir -p "$OUT"
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -Werror"
g++ $FLAGS -I"$INC" "$HERE/test_present_hold.cpp" -o "$OUT/test_present_hold"
if "$OUT/test_present_hold"; then
  echo "RESULT PASS"
  exit 0
fi
echo "RESULT FAIL"
exit 1
