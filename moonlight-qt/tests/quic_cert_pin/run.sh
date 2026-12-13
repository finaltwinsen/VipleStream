#!/usr/bin/env bash
# §REVIEW-1213 H4：QUIC server 憑證指紋比對規則（QuicCertPin.h）的測試。
# 用法：bash moonlight-qt/tests/quic_cert_pin/run.sh（Windows 用 MSYS2 gcc；Linux 用系統 gcc）
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$HERE/../../moonlight-common-c/moonlight-common-c/src"
OUT="${TMPDIR:-/tmp}/quic_cert_pin"
mkdir -p "$OUT"
"${CC:-gcc}" -std=c99 -O1 -Wall -Wextra -I"$SRC" "$HERE/test_quic_cert_pin.c" -o "$OUT/t"
"$OUT/t"
