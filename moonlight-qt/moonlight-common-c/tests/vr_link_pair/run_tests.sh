#!/bin/bash
# §ML-PAIR：多連線 server 位址配對（VrMultiLinkPair.h）的離線測試。
#
#   bash run_tests.sh
#
# 需要 gcc；Windows 上用 MSYS2 ucrt64：export PATH=/c/msys64/ucrt64/bin:$PATH
# 產物放在 $PAIR_BUILD（預設是這個目錄底下的 build/，已列在 .gitignore）。最後一行印 ALL PASS 才算過。
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../moonlight-common-c" && pwd)"
SRC="${PAIR_SRC:-$ROOT/src}"
OUT="${PAIR_BUILD:-$HERE/build}"
case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*) EXE=".exe" ;;
  *) EXE="" ;;
esac
mkdir -p "$OUT"
gcc -std=gnu11 -O1 -Wall -Wextra -I"$SRC" "$HERE/test_vr_link_pair.c" -o "$OUT/test_vr_link_pair$EXE"
"$OUT/test_vr_link_pair$EXE"
# §ML-PAIR-RETRY：離線模擬（真的 VrMultiLinkPair.h ＋ Sunshine vr_multilink_logic.h）
REPO="$(cd "$HERE/../../../.." && pwd)"
g++ -std=c++17 -O1 -Wall -Wextra -I"$SRC" -I"$REPO/Sunshine/third-party" -I"$REPO/Sunshine/src/vr" \
  "$HERE/test_vr_link_pair_sim.cpp" -o "$OUT/test_vr_link_pair_sim$EXE"
"$OUT/test_vr_link_pair_sim$EXE"
echo "ALL PASS"
