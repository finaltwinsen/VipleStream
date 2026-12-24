#!/usr/bin/env bash
# §VR-MTP-SPLIT 單元測試與離線模型（不連 Qt／SDL／OpenXR）：開發機 msys2 ucrt64 或 Linux 的 g++。
# 執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
APP=${APPDIR:-$HERE/../../app}
OUTDIR=${OUTDIR:-$HERE/../../../temp/mtp_groups}
mkdir -p "$OUTDIR"
g++ -std=c++17 -O2 -Wall -Wextra -I"$APP" "$HERE/mtp_groups_test.cpp" -o "$OUTDIR/mtp_groups_test.exe"
"$OUTDIR/mtp_groups_test.exe"
