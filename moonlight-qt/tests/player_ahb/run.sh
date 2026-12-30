#!/usr/bin/env bash
# Quest 影片播放器 AHB 路徑純邏輯測試（playerahb.h）：緩衝數預算、FIFO 時間戳配對、世代判定。
# 用法：PATH=/c/msys64/ucrt64/bin:$PATH bash moonlight-qt/tests/player_ahb/run.sh
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
APP="$HERE/../../app"
OUT="${TMPDIR:-/tmp}/player_ahb_test"
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$APP" "$HERE/ahb_logic_test.cpp" -o "$OUT/ahb_logic_test"
"$OUT/ahb_logic_test"
