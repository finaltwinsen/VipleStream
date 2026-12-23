#!/usr/bin/env bash
# VipleStream §LOWRECV-HOST：低收原因的規則測試（lowrecvcause.h，只用標準函式庫）。
# 用法：bash build.sh [輸出目錄]。結束碼＝失敗數。開發機 msys2 ucrt64 或 Linux 的 g++
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
APP=${APPDIR:-$HERE/../../app}
OUT=${1:-$HERE/../../../temp/low_recv_cause}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$APP" "$HERE/test_low_recv_cause.cpp" -o "$OUT/test_low_recv_cause.exe"
"$OUT/test_low_recv_cause.exe"
