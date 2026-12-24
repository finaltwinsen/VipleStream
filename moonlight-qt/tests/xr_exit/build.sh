#!/usr/bin/env bash
# §XR-EXIT-PREP：結束 VR 場次前送空畫面、等 GPU 閒置的判斷純邏輯測試（不連 Qt／SDL／OpenXR）。
# 執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTDIR:-$HERE/../../../temp/xr_exit}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"${APPDIR:-$HERE/../../app}/streaming/xr" \
  "$HERE/xrexit_test.cpp" -o "$OUT/xrexit_test"
"$OUT/xrexit_test"
echo "RESULT PASS"
