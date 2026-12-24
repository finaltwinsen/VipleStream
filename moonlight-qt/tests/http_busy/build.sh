#!/usr/bin/env bash
# §SHUTDOWN-BUSY（LD-018）：關閉時伺服器處理常式登記在 busy_slot（Sunshine/src/http_busy.h）。
# 只用標準函式庫與 Boost.Log 標頭，不連網路。執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${1:-$ROOT/temp/http_busy}
mkdir -p "$OUT"
g++ -std=c++20 -O1 -DBOOST_LOG_DYN_LINK -Wall -Wextra -Werror -I"$ROOT" -I"$ROOT/Sunshine" -I"$ROOT/Sunshine/third-party" "$HERE/test_http_busy.cpp" \
  -o "$OUT/test_http_busy.exe" -lboost_log-mt -lboost_thread-mt -lboost_filesystem-mt
"$OUT/test_http_busy.exe"
