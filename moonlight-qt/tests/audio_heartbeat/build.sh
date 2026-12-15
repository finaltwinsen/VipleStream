#!/usr/bin/env bash
# §LOGFIX-1215 LD-038／LD-007：server 音訊心跳（0x5512）分類邏輯的單元測試（純 C，不連 Qt）。
# 開發機 msys2 ucrt64 或 Linux 的 gcc。執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/gcc.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUTDIR=${OUTDIR:-$HERE/../../../temp/audio_heartbeat}
mkdir -p "$OUTDIR"
gcc -std=c11 -O1 -Wall -Wextra -Werror "$HERE/test_audio_heartbeat.c" -o "$OUTDIR/test_audio_heartbeat"
"$OUTDIR/test_audio_heartbeat"
