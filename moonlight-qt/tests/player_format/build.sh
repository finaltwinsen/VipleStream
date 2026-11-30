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
