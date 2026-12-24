#!/usr/bin/env bash
# §FRUC-SESSION 最小化跳過呈現的狀態判斷單元測試，不需要 Qt、SDL、GPU。
# 執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
INC=${INCDIR:-$HERE/../../app/streaming/video/ffmpeg-renderers/pacer}
OUT=${OUTDIR:-$HERE/../../../temp/pacer_present_skip}
mkdir -p "$OUT"
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -Werror -I$INC"
g++ $FLAGS "$HERE/test_present_skip.cpp" -o "$OUT/test_present_skip"
if "$OUT/test_present_skip"; then
  echo "RESULT PASS"
  exit 0
fi
echo "RESULT FAIL"
exit 1
