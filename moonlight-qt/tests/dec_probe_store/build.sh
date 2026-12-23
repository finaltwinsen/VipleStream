#!/usr/bin/env bash
# §DEC-PROBE-STORE：頭盔上解碼器探測結果的跨場保存（純邏輯，decprobestore.h）的單元測試：
# 開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTEXE:-$HERE/../../../temp/dec_probe_store/dec_probe_store_test.exe}
mkdir -p "$(dirname "$OUT")"
g++ -std=c++17 -O1 -Wall -Wextra -I"$HERE/../../app" "$HERE/dec_probe_store_test.cpp" -o "$OUT"
"$OUT"
