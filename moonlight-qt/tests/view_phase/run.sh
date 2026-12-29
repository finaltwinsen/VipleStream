#!/usr/bin/env bash
# §VIEW-PHASE：0x5515 線格式編碼與「螢幕／串流差 1% 內」判定的純函式測試。
# 用法：bash moonlight-qt/tests/view_phase/run.sh（Windows 用 MSYS2 gcc；Linux 用系統 gcc）
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$HERE/../../moonlight-common-c/moonlight-common-c/src"
OUT="${TMPDIR:-/tmp}/view_phase"
mkdir -p "$OUT"
"${CC:-gcc}" -std=c99 -O1 -Wall -Wextra -Werror -I"$SRC" "$HERE/test_view_phase.c" -o "$OUT/t"
"$OUT/t"
