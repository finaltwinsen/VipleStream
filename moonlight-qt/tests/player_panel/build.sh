#!/usr/bin/env bash
# §VR-PLAYER 影片控制列「內容一樣就不重畫」的測試（PlayerPanel::sameLook 對真的畫出來的影像；Linux＋Qt 6，不需要頭盔、不需要 OpenXR）。
# 用法：bash build.sh [輸出目錄]。執行檔放 repo 的 temp（不入 git）。
# 需要至少一套字型（沒有時印 SKIP、回 77）；Windows 的 offscreen 要設 QT_QPA_FONTDIR
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
APP=$HERE/../../app
OUT=${1:-$HERE/../../../temp/player_panel}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -g -Wall -Wextra -fPIC -I"$APP" $(pkg-config --cflags Qt6Gui) \
  "$HERE/panel_test.cpp" "$APP/streaming/player/playerpanel.cpp" -o "$OUT/panel_test" $(pkg-config --libs Qt6Gui)
QT_QPA_PLATFORM=offscreen "$OUT/panel_test"
