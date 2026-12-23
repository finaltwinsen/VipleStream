#!/usr/bin/env bash
# §VR-KBD-REMEMBER 單元測試（不連 Qt／OpenXR）：開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
#   kbplace_test  VR 串流虛擬鍵盤記住位置（xrkbplace.h）：座標換算、夾回與回預設、存檔字串
#   kbdrag_test   VR 介面與桌面串流的鍵盤用白條拖動（xrkbdrag.h）：命中、拖動狀態、位置與重置
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTEXE:-$HERE/../../../temp/xr_kbplace/kbplace_test.exe}
mkdir -p "$(dirname "$OUT")"
g++ -std=c++17 -O1 -Wall -Wextra -I"${APPDIR:-$HERE/../../app}" "$HERE/kbplace_test.cpp" -o "$OUT"
"$OUT"
OUT2=$(dirname "$OUT")/kbdrag_test.exe
g++ -std=c++17 -O1 -Wall -Wextra -I"${APPDIR:-$HERE/../../app}" "$HERE/kbdrag_test.cpp" -o "$OUT2"
"$OUT2"
