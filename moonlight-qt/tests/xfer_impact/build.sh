#!/usr/bin/env bash
# §XFER-IMPACT：傳檔前／中／後 RTT 與碼率時間窗的純邏輯測試（不連 Qt／SDL／網路）。
# 執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTDIR:-$HERE/../../../temp/xfer_impact}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"${APPDIR:-$HERE/../../app}/streaming/transfer" \
  "$HERE/test_xfer_impact.cpp" -o "$OUT/test_xfer_impact"
"$OUT/test_xfer_impact"
echo "RESULT PASS"
