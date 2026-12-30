#!/usr/bin/env bash
# §CLIENT-CURSOR：ClientCursor.h 的封包解析、clientcursor.h 的形狀重組／模式決定／縮放純邏輯測試。
# 用法：bash moonlight-qt/tests/client_cursor/run.sh（Windows 用 MSYS2 g++；Linux 用系統 g++）
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$HERE/../../moonlight-common-c/moonlight-common-c/src"
OUT="${TMPDIR:-/tmp}/client_cursor"
mkdir -p "$OUT"
"${CXX:-g++}" -std=c++17 -O1 -Wall -Wextra -Werror -I"$SRC" "$HERE/test_client_cursor.cpp" -o "$OUT/t"
"$OUT/t"
