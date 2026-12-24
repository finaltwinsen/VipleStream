#!/usr/bin/env bash
# §RGB8-PACK 補幀鏈 RGB8 打包／拆包單元測試（srvwarp_layout.h），不需要 Qt、SDL、GPU。
# 執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
INC=${INCDIR:-$HERE/../../app/streaming/video/ffmpeg-renderers}
OUT=${OUTDIR:-$HERE/../../../temp/fruc_rgb8}
mkdir -p "$OUT"
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -Werror -I$INC"
g++ $FLAGS "$HERE/test_rgb8_pack.cpp" -o "$OUT/test_rgb8_pack"
if "$OUT/test_rgb8_pack"; then
  echo "RESULT PASS"
  exit 0
fi
echo "RESULT FAIL"
exit 1
