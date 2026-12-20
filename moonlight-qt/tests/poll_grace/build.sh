#!/usr/bin/env bash
# 輪詢恢復寬限單元測試（不連 Qt）：開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTEXE:-$HERE/../../../temp/poll_grace/poll_grace_test.exe}
mkdir -p "$(dirname "$OUT")"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"${APPDIR:-$HERE/../../app}" "$HERE/poll_grace_test.cpp" -o "$OUT"
"$OUT"
