#!/usr/bin/env bash
# VipleStream §AUTO-RECONNECT：網路斷掉後自動接回的規則測試（autoreconnect.h，只用標準函式庫）。
# 用法：bash build.sh [輸出目錄]。結束碼＝失敗數。開發機 msys2 ucrt64 或 Linux 的 g++
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
APP=${APPDIR:-$HERE/../../app}
OUT=${1:-$HERE/../../../temp/auto_reconnect}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$APP" "$HERE/reconnect_test.cpp" -o "$OUT/reconnect_test.exe"
"$OUT/reconnect_test.exe"
