#!/usr/bin/env bash
# §HOST-OUTDATED 的測試：判斷規則（app/backend/hostoutdated.h）與真的 PcView.qml（C++ 那一側是替身）。
# 只要 g++ 與 Qt 6：Linux 用 pkg-config 與 PATH 上的 qmltestrunner；開發機用 msys2 ucrt64 的 g++ 加 Qt 的 mingw_64／msvc 套件。
# 產物放 repo 的 temp（不入 git）；QML 用 offscreen 跑，不開視窗
#   bash moonlight-qt/tests/host_outdated/build.sh [輸出目錄]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-$HERE/../../../temp/host_outdated}
mkdir -p "$OUT"
QT=${QT_ROOT:-/c/Qt/6.10.3}

if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  # ucrt64 要在前面：Qt 附的 libstdc++ 較舊，排在前面的話 g++ 自己會起不來
  export PATH=/c/msys64/ucrt64/bin:$QT/mingw_64/bin:$PATH
  FLAGS="-I$QT/mingw_64/include -I$QT/mingw_64/include/QtCore"
  LIBS="-L$QT/mingw_64/lib -lQt6Core"
  RUNNER=$QT/msvc2022_64/bin/qmltestrunner.exe
  HERE_ARG=$(cygpath -m "$HERE")
  export QT_QPA_FONTDIR=${QT_QPA_FONTDIR:-$(cygpath -w "$WINDIR/Fonts")}  # offscreen 沒有字型，不指定的話版面跟實際的差很多
else
  FLAGS="-fPIC $(pkg-config --cflags Qt6Core)"
  LIBS=$(pkg-config --libs Qt6Core)
  RUNNER=$(command -v qmltestrunner || command -v qmltestrunner6 || echo /usr/lib/qt6/bin/qmltestrunner)
  HERE_ARG=$HERE
fi

# shellcheck disable=SC2086
g++ -std=c++17 -O1 -Wall -Wextra -I"$HERE/../../app" $FLAGS "$HERE/host_outdated_test.cpp" -o "$OUT/host_outdated_test" $LIBS
"$OUT/host_outdated_test"

if [ ! -x "$RUNNER" ]; then
  echo "qmltestrunner not found - skipping the QML half"
  exit 0
fi
# QML 的字都是英文原文；圖示在 qrc 裡，這裡載不到（log 會有 Cannot open），不影響檢查
QT_QUICK_CONTROLS_STYLE=Material QT_QUICK_CONTROLS_MATERIAL_THEME=Dark "$RUNNER" -platform offscreen \
  -input "$HERE_ARG/qml/tst_host_outdated.qml" \
  -import "$HERE_ARG/../host_asleep/qml/imports" -import "$HERE_ARG/qml/imports" \
  -o "$(cd "$OUT" && pwd -W 2>/dev/null || pwd)/qml.txt,txt" || QML_RC=$?
grep -E '^(PASS|FAIL!|Totals)|TypeError|ReferenceError|^ +(Actual|Expected|Loc)' "$OUT/qml.txt"
exit "${QML_RC:-0}"
