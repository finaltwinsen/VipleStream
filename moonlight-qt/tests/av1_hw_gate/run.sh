#!/usr/bin/env bash
# §AV1-HW-GATE 的獨立測試。用法：bash moonlight-qt/tests/av1_hw_gate/run.sh
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${TMPDIR:-/tmp}/av1_hw_gate"
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -I"$HERE/../../app/streaming/video" "$HERE/test_av1_hw_gate.cpp" -o "$OUT/t"
"$OUT/t"
