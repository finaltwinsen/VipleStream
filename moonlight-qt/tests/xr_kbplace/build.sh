#!/usr/bin/env bash
# §VR-KBD-REMEMBER 單元測試（不連 Qt／OpenXR）：開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
#   kbplace_test  VR 串流虛擬鍵盤記住位置（xrkbplace.h）：座標換算、夾回與回預設、存檔字串
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTEXE:-$HERE/../../../temp/xr_kbplace/kbplace_test.exe}
mkdir -p "$(dirname "$OUT")"
g++ -std=c++17 -O1 -Wall -Wextra -I"${APPDIR:-$HERE/../../app}" "$HERE/kbplace_test.cpp" -o "$OUT"
"$OUT"
