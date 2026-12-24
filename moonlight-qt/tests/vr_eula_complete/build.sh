#!/usr/bin/env bash
# §VR-HOLD-EULA：Steam webhelper_js.txt 的「eulas complete <appid>_eula_0」判斷測試（不連 Qt／SDL／網路）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTDIR:-$ROOT/temp/vr_eula_complete}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$ROOT/Sunshine" \
  "$HERE/eula_test.cpp" -o "$OUT/eula_test.exe"
"$OUT/eula_test.exe"
echo "RESULT PASS"
