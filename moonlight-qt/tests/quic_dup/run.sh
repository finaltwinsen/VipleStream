#!/usr/bin/env bash
# §Q-DUP：複本 lag 量測、缺口等待、格數與 FEC 群組的純函式測試。
# 用法：bash moonlight-qt/tests/quic_dup/run.sh（Windows 用 MSYS2 gcc；Linux 用系統 gcc）
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$HERE/../../moonlight-common-c/moonlight-common-c/src"
OUT="${TMPDIR:-/tmp}/quic_dup"
mkdir -p "$OUT"
"${CC:-gcc}" -std=c99 -O1 -Wall -Wextra -I"$SRC" "$HERE/test_quic_dup.c" -o "$OUT/t"
"$OUT/t"
