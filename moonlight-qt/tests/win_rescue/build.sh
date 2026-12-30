#!/usr/bin/env bash
# §WIN-RESCUE 單元測試（只 include winrescue.h，不連 Qt／SDL／D3D）：開發機 msys2 ucrt64 的 g++。
# 執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTEXE:-$HERE/../../../temp/win_rescue/win_rescue_test.exe}
mkdir -p "$(dirname "$OUT")"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"${APPDIR:-$HERE/../../app}" "$HERE/win_rescue_test.cpp" -o "$OUT"
"$OUT"
