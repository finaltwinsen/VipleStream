#!/bin/bash
# §VR-AV1-LOSS：編譯影像重組的模擬器。
#
#   bash build.sh [--ref <提交>]
#     sim_new   目前工作樹的 VideoDepacketizer.c
#     sim_old   <提交> 的 VideoDepacketizer.c（用 git show 取到 $OUT/ref/，標頭仍用目前的 src）。
#               「舊行為不變」的差分測試（diff.py）拿它和 sim_new 逐字比；<提交> 要是還沒有 §VR-AV1-LOSS 的版本。
#               預設＝第一個加進 vrLossHold 的提交的上一個提交（git log -S 自動找）。
#
# 產物放在 $LHSIM_BUILD（預設是這個目錄底下的 build/，已列在 .gitignore）。
# 需要 gcc；Windows 上用 MSYS2 ucrt64：export PATH=/c/msys64/ucrt64/bin:$PATH
#
# 變異測試（mutate.py）只編一個：bash build.sh --one <輸出名> <改過的 VideoDepacketizer.c>
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../../.." && pwd)"
SRC="$ROOT/moonlight-qt/moonlight-common-c/moonlight-common-c/src"
DEPS="$ROOT/moonlight-qt/moonlight-common-c/moonlight-common-c"
OUT="${LHSIM_BUILD:-$HERE/build}"
REF=""
if [ "$1" = "--one" ]; then
  ONE_NAME="$2"; ONE_SRC="$3"
  [ -n "$ONE_NAME" ] && [ -n "$ONE_SRC" ] || { echo "usage: build.sh --one <name> <VideoDepacketizer.c>"; exit 2; }
fi
if [ "$1" = "--ref" ]; then
  REF="$2"
  [ -n "$REF" ] || { echo "usage: build.sh [--ref <commit>]"; exit 2; }
fi
case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*) LIBS="-lws2_32"; EXE=".exe" ;;
  *) LIBS="-lm"; EXE="" ;;  # VideoDepacketizer.c 用到 sqrtf，glibc 要另外連 libm
esac
CF="-std=gnu11 -O1 -DHAS_SOCKLEN_T -w"
INC="-I$SRC -I$DEPS/enet/include"
mkdir -p "$OUT"

# build_one <輸出名> <VideoDepacketizer.c> [額外的旗標…]
build_one() {
  local name="$1" depack="$2"; shift 2
  local obj="$OUT/$name.obj"
  mkdir -p "$obj"
  gcc $CF $INC -c "$depack" -o "$obj/VideoDepacketizer.o"
  gcc $CF $INC -c "$SRC/ByteBuffer.c" -o "$obj/ByteBuffer.o"
  gcc $CF "$@" $INC -c "$HERE/sim.c" -o "$obj/sim.o"
  gcc "$obj/sim.o" "$obj/VideoDepacketizer.o" "$obj/ByteBuffer.o" $LIBS -o "$OUT/$name$EXE"
  echo "built $name"
}

if [ -n "$ONE_NAME" ]; then
  build_one "$ONE_NAME" "$ONE_SRC"
  exit 0
fi

build_one sim_new "$SRC/VideoDepacketizer.c"

if [ -z "$REF" ]; then
  FIRST="$(git -C "$ROOT" log -S vrLossHold --format=%H -- moonlight-qt/moonlight-common-c/moonlight-common-c/src/VideoDepacketizer.c | tail -n 1)"
  if [ -n "$FIRST" ]; then REF="$FIRST^"; else REF="HEAD"; fi
fi
echo "old depacketizer from: $REF"
mkdir -p "$OUT/ref"
git -C "$ROOT" show "$REF:moonlight-qt/moonlight-common-c/moonlight-common-c/src/VideoDepacketizer.c" > "$OUT/ref/VideoDepacketizer.c"
if grep -q vrLossHold "$OUT/ref/VideoDepacketizer.c"; then
  echo "error: $REF already has §VR-AV1-LOSS; --ref needs a commit from before it" >&2
  exit 2
fi
# §REVIEW-1223 U1（上游 moonlight-common-c be43885）：丟掉組到一半的 IDR 時直接等 IDR，是刻意的行為改變。舊的那一份也補上
# 同一個條件，差分測試才能繼續逐字比其餘的行為。
sed -i 's/^\( *bool willWaitIdr = (strictIdrFrameWait || !idrFrameProcessed || waitingForIdrFrame\));/\1 || (nalChainHead != NULL \&\& frameType == FRAME_TYPE_IDR \&\& !vrIntraRecovery \&\& !(NegotiatedVideoFormat \& VIDEO_FORMAT_MASK_PYROWAVE)));/' "$OUT/ref/VideoDepacketizer.c"
grep -q "nalChainHead != NULL && frameType == FRAME_TYPE_IDR && !vrIntraRecovery" "$OUT/ref/VideoDepacketizer.c" || { echo "error: could not patch the old depacketizer" >&2; exit 2; }
build_one sim_old "$OUT/ref/VideoDepacketizer.c" -DSIM_OLD
echo "output: $OUT"
