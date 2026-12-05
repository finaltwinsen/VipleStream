#!/usr/bin/env bash
# §VR-SYNTH-AUTO／§VR-SYNTH-RACE／GAP／BUSY／TEMPORAL 單元測試（不連 Qt／OpenXR）：開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTEXE:-$HERE/../../../temp/xr_synth_auto/synth_gate_test.exe}
mkdir -p "$(dirname "$OUT")"
g++ -std=c++17 -O1 -Wall -Wextra -I"${APPDIR:-$HERE/../../app}" "$HERE/synth_gate_test.cpp" -o "$OUT"
"$OUT"
# §VR-SYNTH-RACE／GAP／BUSY／TEMPORAL：補幀的幾條純邏輯規則（xrsynthguard.h）
OUT2="$(dirname "$OUT")/synth_guard_test.exe"
g++ -std=c++17 -O1 -Wall -Wextra -I"${APPDIR:-$HERE/../../app}" "$HERE/synth_guard_test.cpp" -o "$OUT2"
"$OUT2"
