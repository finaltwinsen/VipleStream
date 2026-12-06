#!/usr/bin/env bash
# §VR-LAUNCHER 單元測試（不連 Qt）：開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
#   child_end_test  串流子行程結束訊息（backend/vrchildend.h）：分類、2D 串流的句子不提 VR、VR 串流的原文不變
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTEXE:-$HERE/../../../temp/vr_child_end/child_end_test.exe}
mkdir -p "$(dirname "$OUT")"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"${APPDIR:-$HERE/../../app}" "$HERE/child_end_test.cpp" -o "$OUT"
"$OUT"
