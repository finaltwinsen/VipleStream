#!/usr/bin/env bash
# §AUDIO-GAP：聲音連續掉包長度統計的單元測試（純 C，不連 Qt／SDL／網路）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/gcc.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUTDIR=${OUTDIR:-$HERE/../../../temp/audio_gap_log}
mkdir -p "$OUTDIR"
gcc -std=c11 -O1 -Wall -Wextra -Werror "$HERE/test_audio_gap_log.c" -o "$OUTDIR/test_audio_gap_log"
"$OUTDIR/test_audio_gap_log"
