#!/usr/bin/env bash
# §REVIEW-1213（SUMMARY 第四節）：Quest sdl-lite 音訊的純邏輯測試。
# 用法：bash moonlight-qt/tests/sdllite_audio/run.sh（Windows 用 MSYS2 g++；Linux 用系統 g++）
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$HERE/../../app/platform/android/sdllite"
OUT="${TMPDIR:-/tmp}/sdllite_audio"
mkdir -p "$OUT"
"${CXX:-g++}" -std=c++17 -O1 -Wall -I"$SRC" "$HERE/test_sdllite_audio.cpp" -o "$OUT/t"
"$OUT/t"
