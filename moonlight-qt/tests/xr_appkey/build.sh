#!/usr/bin/env bash
# §XR-APPKEY 單元測試（不連 Qt／OpenXR）：開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
#   appkey_test  建 OpenXR instance 前要不要把 SteamAppId 換成 STEAMVR_APPKEY（app/backend/xrappkeyenv.h）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTEXE:-$HERE/../../../temp/xr_appkey/appkey_test.exe}
mkdir -p "$(dirname "$OUT")"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"${APPDIR:-$HERE/../../app}" "$HERE/appkey_test.cpp" -o "$OUT"
"$OUT"
