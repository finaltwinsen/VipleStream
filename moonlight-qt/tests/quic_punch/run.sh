#!/usr/bin/env bash
# §Q-PUNCH：訊息／STUN 編解碼兩端交叉對讀、位址檢查、host 限流、退避的純函式測試。
# 用法：bash moonlight-qt/tests/quic_punch/run.sh（Windows 用 MSYS2 g++；Linux 用系統 g++）
# 測試檔同時 include client 的 QuicPunch.h 與 host 的 quic_punch_policy.h 交叉驗證，故用 C++ 編。
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${TMPDIR:-/tmp}/quic_punch"
mkdir -p "$OUT"
"${CXX:-g++}" -std=c++20 -O1 -Wall -Wextra "$HERE/test_quic_punch.cpp" -o "$OUT/t"
"$OUT/t"
