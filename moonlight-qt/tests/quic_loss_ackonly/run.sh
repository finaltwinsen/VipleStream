#!/usr/bin/env bash
# §Q-LOSS-ACKONLY：MP-QUIC client 送出丟包率算法的測試。
# 用法：bash moonlight-qt/tests/quic_loss_ackonly/run.sh（Windows 用 MSYS2 gcc；Linux 用系統 gcc）
#
# sim_picoquic_loss.c 是用真的 picoquic 跑模擬鏈路的對照（不開 socket）。它要連結 picoquic-core、picotls 各程式庫與
# OpenSSL，這支腳本不建。引數是 picoquic 的 certs/cert.pem 與 certs/key.pem。改 QuicAckOnlyWatch.h 或升級 picoquic 時要重跑。
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$HERE/../../moonlight-common-c/moonlight-common-c/src"
OUT="${TMPDIR:-/tmp}/quic_loss_ackonly"
mkdir -p "$OUT"
"${CC:-gcc}" -std=c99 -O1 -Wall -Wextra -I"$SRC" "$HERE/test_quic_loss_policy.c" -o "$OUT/t"
"$OUT/t"
