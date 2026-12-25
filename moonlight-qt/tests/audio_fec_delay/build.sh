#!/usr/bin/env bash
# §AUDIO-FEC-DELAY：聲音同位包延後送的單元測試（真的 RtpAudioQueue.c＋真的 reed-solomon，不連網路）。
# 用法：bash moonlight-qt/tests/audio_fec_delay/build.sh
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/gcc.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
REPO=$(cd "$HERE/../../.." && pwd)
SRC="$REPO/moonlight-qt/moonlight-common-c/moonlight-common-c/src"
DEPS="$REPO/moonlight-qt/moonlight-common-c/moonlight-common-c"
NINC="-I$DEPS/nanors -I$DEPS/nanors/deps -I$DEPS/nanors/deps/obl"
OUTDIR=${OUTDIR:-$HERE/../../../temp/audio_fec_delay}
mkdir -p "$OUTDIR"
case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*) LIBS="-lws2_32"; EXE=".exe" ;;
  *) LIBS=""; EXE="" ;;
esac
CF="-std=gnu11 -O1 -Wall -Wno-unused-function -DHAS_SOCKLEN_T"
INC="-I$SRC -I$DEPS/enet/include"
gcc $CF -w $INC $NINC -c "$SRC/rswrapper.c" -o "$OUTDIR/rswrapper.o"
gcc $CF -w $INC $NINC -c "$SRC/RtpAudioQueue.c" -o "$OUTDIR/RtpAudioQueue.o"
gcc -std=c11 -O1 -Wall -Wextra -Werror -DHAS_SOCKLEN_T $INC -c "$HERE/test_audio_fec_delay.c" -o "$OUTDIR/test_audio_fec_delay.o"
g++ "$OUTDIR/test_audio_fec_delay.o" "$OUTDIR/RtpAudioQueue.o" "$OUTDIR/rswrapper.o" $LIBS -o "$OUTDIR/test_audio_fec_delay$EXE"
"$OUTDIR/test_audio_fec_delay$EXE"
