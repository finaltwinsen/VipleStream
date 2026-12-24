#!/usr/bin/env bash
# §XR-OFF-TIME：頭盔拿下到停止全速送畫面的毫秒追蹤純邏輯測試（不連 Qt／SDL／OpenXR）。
# 執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTDIR:-$HERE/../../../temp/xr_off_latency}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"${APPDIR:-$HERE/../../app}/streaming/xr" \
  "$HERE/test_xr_off_latency.cpp" -o "$OUT/test_xr_off_latency"
"$OUT/test_xr_off_latency"
echo "RESULT PASS"
