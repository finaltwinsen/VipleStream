#!/usr/bin/env bash
# 2D 自動碼率「延遲沒升的隨機掉包」離線模擬（純邏輯，固定亂數種子）。
# 用法：bash moonlight-qt/tests/desk_lossrate_sim/build.sh && bash moonlight-qt/tests/desk_lossrate_sim/run.sh
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT="${OUTDIR:-$HERE/../../../temp/desk_lossrate_sim}"
mkdir -p "$OUT"
g++ -std=c++20 -O2 -Wall -Wextra -Werror "$HERE/test_desk_lossrate_sim.cpp" -o "$OUT/test_desk_lossrate_sim.exe"
