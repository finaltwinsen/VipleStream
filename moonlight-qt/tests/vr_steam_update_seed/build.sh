#!/usr/bin/env bash
# §VR-UPDATE-WAIT：Steam content_log 開場 seed 只讀最後 1 MiB 的邊界測試（不連 Qt／網路／Steam）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTDIR:-$ROOT/temp/vr_steam_update_seed}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$ROOT/Sunshine" \
  "$HERE/seed_window_test.cpp" -o "$OUT/seed_window_test.exe"
(cd "$ROOT" && "$OUT/seed_window_test.exe")
echo "RESULT PASS"
