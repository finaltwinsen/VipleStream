#!/usr/bin/env bash
# §REVIEW-1213 H1：nanors FEC 還原的越界寫入測試。
# 用法：
#   bash moonlight-qt/tests/nanors_fec/run.sh            # canary 版（Windows MSYS2 gcc 或 Linux gcc）
#   bash moonlight-qt/tests/nanors_fec/run.sh asan       # AddressSanitizer 版（Linux）
#   RS_DIR=<另一份 nanors 目錄> bash .../run.sh          # 測別份 rs.c（例如修正前的舊版）
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
NANORS="$HERE/../../moonlight-common-c/moonlight-common-c/nanors"
RS_DIR="${RS_DIR:-$NANORS}"
OUT="${TMPDIR:-/tmp}/nanors_fec"
mkdir -p "$OUT"
CC="${CC:-gcc}"
INC=(-I"$RS_DIR" -I"$NANORS" -I"$NANORS/deps/obl" -I"$NANORS/deps")
if [ "${1:-}" = "asan" ]; then
    "$CC" -std=gnu11 -O1 -g -fsanitize=address -fno-omit-frame-pointer -DUSE_ASAN_MALLOC \
        "${INC[@]}" "$HERE/test_nanors_fec.c" -o "$OUT/t_asan"
    "$OUT/t_asan"
else
    "$CC" -std=gnu11 -O1 "${INC[@]}" "$HERE/test_nanors_fec.c" -o "$OUT/t"
    "$OUT/t"
fi
