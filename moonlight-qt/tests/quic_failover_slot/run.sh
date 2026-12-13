#!/usr/bin/env bash
# §REVIEW-1213 H25：MP-QUIC failover 促升 slot 0 的規則測試。
# 用法：bash moonlight-qt/tests/quic_failover_slot/run.sh（Windows 用 MSYS2 gcc；Linux 用系統 gcc）
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$HERE/../../moonlight-common-c/moonlight-common-c/src"
OUT="${TMPDIR:-/tmp}/quic_failover_slot"
mkdir -p "$OUT"
"${CC:-gcc}" -std=c11 -O1 -Wall -I"$SRC" "$HERE/test_failover_slot.c" -o "$OUT/t"
"$OUT/t"
