#!/usr/bin/env bash
# §VR-LATCH-HZ／§VR-SYNTH-EYE-CENTRE／§VR-SHELL-VIS 單元測試（不連 Qt／OpenXR）：開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTEXE:-$HERE/../../../temp/xr_display_rules/display_rules_test.exe}
mkdir -p "$(dirname "$OUT")"
g++ -std=c++17 -O1 -Wall -Wextra -I"${APPDIR:-$HERE/../../app}" "$HERE/display_rules_test.cpp" -o "$OUT"
"$OUT"
