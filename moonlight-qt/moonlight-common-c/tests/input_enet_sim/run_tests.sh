#!/bin/bash
# 手把與指標位置在會掉包的控制連線上送得對不對（真的 InputStream.c＋專案的 ENet，虛擬時間，不開 socket）。
#
#   bash run_tests.sh             # 逐項判定，約 10 秒；最後一行印 ALL PASS 才算過
#   bash run_tests.sh --measure   # 只印表，比較改動前後用：IES_SRC 指到另一份 common-c 的 src 就會量那一份
#
# 需要 gcc；Windows 上用 MSYS2 ucrt64：export PATH=/c/msys64/ucrt64/bin:$PATH
# 產物放在 $IES_BUILD（預設是這個目錄底下的 build/，已列在 .gitignore）。
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../moonlight-common-c" && pwd)"
SRC="${IES_SRC:-$ROOT/src}"
OUT="${IES_BUILD:-$HERE/build}"
case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*) LIBS="-lws2_32 -lwinmm"; EXE=".exe" ;;
  *) LIBS="-lm"; EXE="" ;;
esac
CF="-std=gnu11 -O2 -w -DHAS_SOCKLEN_T -DVIPLE_MPQUIC"
INC="-I$SRC -I$ROOT/src -I$ROOT/enet/include"
mkdir -p "$OUT"
gcc $CF $INC -o "$OUT/sim$EXE" "$HERE/sim.c" "$SRC/InputStream.c" "$SRC/LinkedBlockingQueue.c" \
  "$ROOT"/enet/{callbacks,host,list,packet,peer,protocol}.c $LIBS
"$OUT/sim$EXE" "$@"
[ "$1" = "--measure" ] || echo "ALL PASS"
