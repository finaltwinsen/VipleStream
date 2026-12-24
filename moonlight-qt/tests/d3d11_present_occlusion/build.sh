#!/usr/bin/env bash
# §D3D11-OCCLUDED 視窗被完全遮住時跳過呈現的狀態判斷單元測試，不需要 Qt、SDL、D3D。
# 執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
INC=${INCDIR:-$HERE/../../app/streaming/video/ffmpeg-renderers}
OUT=${OUTDIR:-$HERE/../../../temp/d3d11_present_occlusion}
mkdir -p "$OUT"
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -Werror -I$INC"
g++ $FLAGS "$HERE/test_present_occlusion.cpp" -o "$OUT/test_present_occlusion"
if "$OUT/test_present_occlusion"; then
  echo "RESULT PASS"
  exit 0
fi
echo "RESULT FAIL"
exit 1
