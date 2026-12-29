#!/usr/bin/env bash
# §AUDIO-PLAYOUT：遠端聲音緩衝的規則（開發機 msys2 ucrt64 或 Linux 的 g++）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${OUTDIR:-$HERE/../../../temp/audio_playout}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$HERE/../../app/streaming/audio/renderers" "$HERE/test_playout.cpp" -o "$OUT/test_playout.exe"
"$OUT/test_playout.exe"
