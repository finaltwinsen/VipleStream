#!/bin/bash
# RTSP 握手預先開好連線（真的 RtspConnection.c，網路與時鐘是模型；不開 socket）。
#
#   bash run_tests.sh             # 逐項判定；最後一行印 ALL PASS 才算過
#   bash run_tests.sh --measure   # 只印時間，比較改動前後用：RTSP_SRC 指到另一份 common-c 的 src 就會量那一份
#
# 需要 gcc；Windows 上用 MSYS2 ucrt64：export PATH=/c/msys64/ucrt64/bin:$PATH
# 產物放在 $RTSP_BUILD（預設是這個目錄底下的 build/，已列在 .gitignore）。
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../moonlight-common-c" && pwd)"
SRC="${RTSP_SRC:-$ROOT/src}"
OUT="${RTSP_BUILD:-$HERE/build}"
case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*) LIBS="-lws2_32 -lwinmm"; EXE=".exe"; PLAT="win32.c -DHAS_QOS_FLOWID -DHAS_PQOS_FLOWID" ;;
  *) LIBS=""; EXE=""; PLAT="unix.c" ;;
esac
mkdir -p "$OUT"
gcc -std=gnu11 -O1 -w -DHAS_SOCKLEN_T -I"$SRC" -I"$ROOT/src" -I"$ROOT/enet/include" -o "$OUT/test_rtsp_preconnect$EXE" \
  "$HERE/test_rtsp_preconnect.c" "$SRC/RtspParser.c" \
  "$ROOT"/enet/{callbacks,host,list,packet,peer,protocol}.c "$ROOT"/enet/$PLAT $LIBS
"$OUT/test_rtsp_preconnect$EXE" "$@"
[ "$1" = "--measure" ] || echo "ALL PASS"
