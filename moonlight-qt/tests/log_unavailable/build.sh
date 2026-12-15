#!/usr/bin/env bash
# §LOGFIX-1215 LD-042 單元測試（app/backend/logunavailable.h，純邏輯、不需要 Qt）：
# 開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
APP=${APPDIR:-$HERE/../../app}
OUTDIR=${OUTDIR:-$HERE/../../../temp/log_unavailable}
mkdir -p "$OUTDIR"
g++ -std=c++17 -O1 -Wall -Wextra -I"$APP" "$HERE/log_unavailable_test.cpp" -o "$OUTDIR/log_unavailable_test.exe"
"$OUTDIR/log_unavailable_test.exe"
