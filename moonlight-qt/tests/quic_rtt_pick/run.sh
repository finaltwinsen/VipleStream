#!/usr/bin/env bash
# §Q-RTT-PICK：依延遲挑路的門檻測試。
# 用法：bash moonlight-qt/tests/quic_rtt_pick/run.sh（Windows 用 MSYS2 gcc；Linux 用系統 gcc）
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$HERE/../../moonlight-common-c/moonlight-common-c/src"
OUT="${TMPDIR:-/tmp}/quic_rtt_pick"
mkdir -p "$OUT"
"${CC:-gcc}" -std=c99 -O1 -Wall -Wextra -I"$SRC" "$HERE/test_quic_rtt_pick.c" -o "$OUT/t"
"$OUT/t"
