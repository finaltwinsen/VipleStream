#!/usr/bin/env bash
# §VR-COMPAT-RETRY 單元測試（不連 Qt）：開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
#   compat_retry_test  主機回代碼 26 之後的自動重開（backend/vrcompatretry.h）：每次點遊戲最多一次
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTEXE:-$HERE/../../../temp/vr_compat_retry/compat_retry_test.exe}
mkdir -p "$(dirname "$OUT")"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"${APPDIR:-$HERE/../../app}" "$HERE/compat_retry_test.cpp" -o "$OUT"
"$OUT"
