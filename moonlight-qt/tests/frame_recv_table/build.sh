#!/usr/bin/env bash
# §VIPLE-2D-PERF：收到時間小表的單元測試，不需要 Qt、SDL、GPU。
# 執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
INC=${INCDIR:-$HERE/../../app/streaming/video/ffmpeg-renderers/pacer}
OUT=${OUTDIR:-$HERE/../../../temp/frame_recv_table}
mkdir -p "$OUT"
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -Werror -I$INC"
g++ $FLAGS "$HERE/test_frame_recv_table.cpp" -o "$OUT/test_frame_recv_table"
if "$OUT/test_frame_recv_table"; then
  echo "RESULT PASS"
  exit 0
fi
echo "RESULT FAIL"
exit 1
