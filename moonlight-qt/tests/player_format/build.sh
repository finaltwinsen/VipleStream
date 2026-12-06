#!/usr/bin/env bash
# VipleStream 2.0 §VR-PLAYER-DETECT：建離線測試（開發機 msys2 ucrt64：g++＋FFmpeg 開發檔；Linux 上裝 libavformat-dev 等也可以）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
APP="$HERE/../../app"
# 執行檔放 repo 的 temp（不入 git）
OUTEXE=${OUTEXE:-$HERE/../../../temp/player_format/detect_test.exe}
mkdir -p "$(dirname "$OUTEXE")"
CXX=${CXX:-}
if [ -z "$CXX" ]; then
  if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
    export PATH=/c/msys64/ucrt64/bin:$PATH
    CXX=g++
    PKG="-I/c/msys64/ucrt64/include -L/c/msys64/ucrt64/lib"
  else
    CXX=g++
    PKG=$(pkg-config --cflags --libs libavformat libavcodec libswscale libavutil)
  fi
fi
$CXX -std=c++17 -O2 -Wall -Wextra -I"$APP" "$HERE/detect_test.cpp" "$APP/streaming/player/formatprobe.cpp" \
  ${PKG:-} -lavformat -lavcodec -lswscale -lavutil -o "$OUTEXE"
echo "built $OUTEXE"
# §REVIEW-1205 U038：小圖尺寸與 seek 時間戳的純計算測試（只用標頭，不連 FFmpeg）；建完直接跑，結束碼＝失敗數
GEOMEXE="$(dirname "$OUTEXE")/probe_geom_test.exe"
$CXX -std=c++17 -O2 -Wall -Wextra -I"$APP" "$HERE/probe_geom_test.cpp" -o "$GEOMEXE"
"$GEOMEXE"
# §VR-PLAYER（V3）：配對憑證只給影像來源那一個端點（certscope.h，只用標準函式庫）
CERTEXE="$(dirname "$OUTEXE")/cert_scope_test.exe"
$CXX -std=c++17 -O2 -Wall -Wextra -I"$APP" "$HERE/cert_scope_test.cpp" -o "$CERTEXE"
"$CERTEXE"
