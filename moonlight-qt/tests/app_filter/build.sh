#!/usr/bin/env bash
# app 選單過濾器的測試：判斷規則（app/backend/appfilter.h）讀三個平台共用的測試資料，另驗 <AliasName> 解析與清單快取，
# AppFilterBar.qml（左右移動與選取）用 qmltestrunner 驗。建置方式照 tests/host_outdated/build.sh：
# 只要 g++ 與 Qt 6 Core；產物放 repo 的 temp（不入 git）；QML 用 offscreen 跑，不開視窗
#   bash moonlight-qt/tests/app_filter/build.sh [輸出目錄]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-$HERE/../../../temp/app_filter}
mkdir -p "$OUT"
QT=${QT_ROOT:-}
if [ -z "$QT" ]; then
  for cand in /c/Qt/6.10.3 /c/Qt/6.11.3; do
    if [ -d "$cand/mingw_64" ]; then QT=$cand; break; fi
  done
fi
QT=${QT:-/c/Qt/6.10.3}
# qmltestrunner 用有裝的那套（6.11.3 只有 msvc 套件、沒有 mingw_64）
RUNNER_QT=$QT
if [ ! -x "$RUNNER_QT/msvc2022_64/bin/qmltestrunner.exe" ]; then
  for cand in /c/Qt/6.11.3 /c/Qt/6.10.3; do
    if [ -x "$cand/msvc2022_64/bin/qmltestrunner.exe" ]; then RUNNER_QT=$cand; break; fi
  done
fi

if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  # ucrt64 要在前面：Qt 附的 libstdc++ 較舊，排在前面的話 g++ 自己會起不來
  export PATH=/c/msys64/ucrt64/bin:$QT/mingw_64/bin:$PATH
  FLAGS="-I$QT/mingw_64/include -I$QT/mingw_64/include/QtCore"
  LIBS="-L$QT/mingw_64/lib -lQt6Core"
  RUNNER=$RUNNER_QT/msvc2022_64/bin/qmltestrunner.exe
  HERE_ARG=$(cygpath -m "$HERE")
  export QT_QPA_FONTDIR=${QT_QPA_FONTDIR:-$(cygpath -w "$WINDIR/Fonts")}  # offscreen 沒有字型，不指定的話版面跟實際的差很多
else
  FLAGS="-fPIC $(pkg-config --cflags Qt6Core)"
  LIBS=$(pkg-config --libs Qt6Core)
  RUNNER=$(command -v qmltestrunner || command -v qmltestrunner6 || echo /usr/lib/qt6/bin/qmltestrunner)
  HERE_ARG=$HERE
fi

# shellcheck disable=SC2086
g++ -std=c++17 -O1 -Wall -Wextra -I"$HERE/../../app" $FLAGS "$HERE/app_filter_test.cpp" "$HERE/../../app/backend/nvapp.cpp" -o "$OUT/app_filter_test" $LIBS
"$OUT/app_filter_test" "$HERE/../../../docs/specs/app_filter_cases.tsv"

if [ ! -x "$RUNNER" ]; then
  echo "qmltestrunner not found - skipping the QML half"
  exit 0
fi
OUT_ARG=$(cd "$OUT" && pwd -W 2>/dev/null || pwd)
# 後加的 -import 先找：AppModel 與 SdlGamepadKeyNavigation 用這裡的替身，其餘借 vr_preflight 的
for t in tst_appfilterbar tst_appview_filter; do
  QT_QUICK_CONTROLS_STYLE=Material QT_QUICK_CONTROLS_MATERIAL_THEME=Dark "$RUNNER" -platform offscreen \
    -import "$HERE_ARG/../vr_preflight/qml/imports" -import "$HERE_ARG/qml/imports" \
    -input "$HERE_ARG/qml/$t.qml" -o "$OUT_ARG/$t.txt,txt" || QML_RC=$?
  grep -E '^(PASS|FAIL!|Totals)|TypeError|ReferenceError|^ +(Actual|Expected|Loc)' "$OUT/$t.txt"
done
exit "${QML_RC:-0}"
