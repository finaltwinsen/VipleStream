#!/usr/bin/env bash
# §INPUT-RESEND-HELD 單元測試（不連 Qt）：開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
#   input_held_test  按著的鍵盤鍵、滑鼠鍵與手把記錄與補送順序（InputHeld.h）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTEXE:-$HERE/../../../temp/input_held/input_held_test.exe}
mkdir -p "$(dirname "$OUT")"
g++ -std=c++17 -O1 -Wall -Wextra -Werror \
  -I"$HERE/../../moonlight-common-c/moonlight-common-c/src" \
  "$HERE/input_held_test.cpp" -o "$OUT"
"$OUT"
