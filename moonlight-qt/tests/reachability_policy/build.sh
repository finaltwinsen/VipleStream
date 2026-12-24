#!/usr/bin/env bash
# §P4-TUNNEL-1212：LAN 與 VPN 的可達性判斷（reachabilitypolicy.h）。
# 只用標準函式庫，不連 Qt／網路。執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${1:-$ROOT/temp/reachability_policy}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$HERE/../../app" "$HERE/test_reachability_policy.cpp" -o "$OUT/test_reachability_policy.exe"
"$OUT/test_reachability_policy.exe"
