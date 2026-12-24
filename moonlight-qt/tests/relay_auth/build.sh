#!/usr/bin/env bash
# §RELAY-AUTH：relay 代理請求的簽章參數與一次性 nonce（Sunshine/src/relay_auth.cpp）。
# 只用標準函式庫與 OpenSSL，不開網路。執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${1:-$ROOT/temp/relay_auth}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$ROOT" "$HERE/test_relay_auth.cpp" "$ROOT/Sunshine/src/relay_auth.cpp" \
  -o "$OUT/test_relay_auth.exe" -lssl -lcrypto
"$OUT/test_relay_auth.exe"
