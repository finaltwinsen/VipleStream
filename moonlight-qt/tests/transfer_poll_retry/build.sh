#!/usr/bin/env bash
# §LOGFIX-1212：舊主機不支援 /transfer/poll 的停止規則（pollretrypolicy.h）。
# 只用標準函式庫，不連 Qt／網路。執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${1:-$ROOT/temp/transfer_poll_retry}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$HERE/../../app" "$HERE/test_transfer_poll_retry.cpp" -o "$OUT/test_transfer_poll_retry.exe"
"$OUT/test_transfer_poll_retry.exe"
