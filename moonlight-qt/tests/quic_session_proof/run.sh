#!/usr/bin/env bash
# §Q-SESSION-TOKEN（R020）：MP-QUIC 場次證明（QuicSessionProof.h）的測試。已知答案向量跟 server 的
# Sunshine/tests/unit/test_quic_session_proof.cpp 相同。
# 用法：bash moonlight-qt/tests/quic_session_proof/run.sh（要 OpenSSL 的 libcrypto；Windows 用 MSYS2 gcc）
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$HERE/../../moonlight-common-c/moonlight-common-c/src"
OUT="${TMPDIR:-/tmp}/quic_session_proof"
mkdir -p "$OUT"
"${CC:-gcc}" -std=c99 -O1 -Wall -Wextra -I"$SRC" "$HERE/test_quic_session_proof.c" -o "$OUT/t" -lcrypto
"$OUT/t"
