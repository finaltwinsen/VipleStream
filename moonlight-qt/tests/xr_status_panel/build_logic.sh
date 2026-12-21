#!/usr/bin/env bash
# T42：xrstatuslogic.h 純邏輯單元測試（不依賴 Qt／OpenXR）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
APP=$HERE/../../app
COMMON=$HERE/../../moonlight-common-c/moonlight-common-c/src
OUT=${OUT:-$HERE/../../../temp/xr_status_panel}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -I"$APP" -I"$COMMON" "$HERE/logic_test.cpp" -o "$OUT/logic_test.exe"
"$OUT/logic_test.exe"
