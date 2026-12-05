#!/usr/bin/env bash
# §VR-MODES 單元測試（不連 Qt／OpenXR）：開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
#   modes_test  模式表（xrmodes.h 的 ModeLadder）：各種能力與開場更新率的子集合、往下往上、失敗記憶與退避、切換的步驟
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTEXE:-$HERE/../../../temp/xr_modes/modes_test.exe}
mkdir -p "$(dirname "$OUT")"
g++ -std=c++17 -O1 -Wall -Wextra -I"${APPDIR:-$HERE/../../app}" "$HERE/modes_test.cpp" -o "$OUT"
"$OUT"
