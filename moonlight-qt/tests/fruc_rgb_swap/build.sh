#!/usr/bin/env bash
# §FRUC-RGB-SWAP：Vulkan 補幀 RGB 暫存兩張輪替規則（fruc_rgb_swap.h）的單元測試。
# 不需要 Qt、SDL、Vulkan；執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
INC=${INCDIR:-$HERE/../../app/streaming/video/ffmpeg-renderers}
OUT=${OUTDIR:-$HERE/../../../temp/fruc_rgb_swap}
mkdir -p "$OUT"
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -I$INC"
g++ $FLAGS "$HERE/test_fruc_rgb_swap.cpp" -o "$OUT/test_fruc_rgb_swap"
if "$OUT/test_fruc_rgb_swap"; then
  echo "RESULT PASS"
  exit 0
fi
echo "RESULT FAIL"
exit 1
