#!/usr/bin/env bash
# §VR-POSE-FB 沒有算圖姿態的幀沿用上一個有效姿態（vrposefallback.h）的單元測試（不連 Qt／OpenXR／FFmpeg）：
# 開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTEXE:-$HERE/../../../temp/vr_pose_fallback/posefb_test.exe}
mkdir -p "$(dirname "$OUT")"
g++ -std=c++17 -O1 -Wall -Wextra -I"$HERE/../../app" -I"$HERE/../../moonlight-common-c/moonlight-common-c/src" \
  "$HERE/posefb_test.cpp" -o "$OUT"
"$OUT"
