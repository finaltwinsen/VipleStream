#!/usr/bin/env bash
# §VR-HUD 頭盔「串流狀態」面板的測試（Linux＋Qt 6；不需要頭盔、不需要 OpenXR）。
# 用法：bash build.sh [輸出目錄] [PNG 目錄]。給了 PNG 目錄就順便把 30 個語系的面板畫出來並檢查放不放得下
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
APP=$HERE/../../app
COMMON=$HERE/../../moonlight-common-c/moonlight-common-c/src
OUT=${1:-$HERE/../../../temp/xr_status_panel}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -g -Wall -Wextra ${EXTRA_CXXFLAGS:-} -fPIC -I"$APP" -I"$COMMON" $(pkg-config --cflags Qt6Gui) \
  "$HERE/status_test.cpp" "$APP/streaming/xr/xrstatuspanel.cpp" -o "$OUT/status_test" $(pkg-config --libs Qt6Gui) -lpthread
if [ $# -ge 2 ]; then
  QT_QPA_PLATFORM=offscreen "$OUT/status_test" "$2" "$APP/languages"
else
  QT_QPA_PLATFORM=offscreen "$OUT/status_test"
fi
