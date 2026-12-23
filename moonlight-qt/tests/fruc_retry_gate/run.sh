#!/usr/bin/env bash
# 主機協力補幀在 client 端自動停用／重試（§FRUC-SRV-AUTO-SPLIT）的獨立測試：假的 SDL（假時鐘、收 log）＋真的 flatmvstore.cpp。
# 用法：bash moonlight-qt/tests/fruc_retry_gate/run.sh（Windows 用 MSYS2 的 g++；Linux 用系統的 g++）
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$HERE/../../app/streaming/video"
OUT="${TMPDIR:-/tmp}/fruc_retry_gate"
mkdir -p "$OUT"
g++ -std=c++17 -O1 -I"$HERE" -I"$SRC" "$HERE/test_retry_gate.cpp" "$SRC/flatmvstore.cpp" -o "$OUT/t"
"$OUT/t" | grep -v "^    log: \[VIPLE-FRUC-SRV\] [0-9]"
