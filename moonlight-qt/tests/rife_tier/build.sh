#!/usr/bin/env bash
# §RIFE-TIER-BLIND 單元測試（rifetierpolicy.h），不需要 Qt、SDL、GPU：
# 開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
INC=${INCDIR:-$HERE/../../app/streaming/video/ffmpeg-renderers}
OUT=${OUTDIR:-$HERE/../../../temp/rife_tier}
mkdir -p "$OUT"
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -I$INC"
g++ $FLAGS "$HERE/test_rife_tier.cpp" -o "$OUT/test_rife_tier"
"$OUT/test_rife_tier"
echo "RESULT PASS"
