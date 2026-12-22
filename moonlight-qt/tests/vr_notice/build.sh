#!/usr/bin/env bash
# §VR-NOTICE：原生 Android（Quest）S2C NOTICE（0x0A）的純解析與去重測試（不連 Android／Qt／OpenXR）：
# 開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTEXE:-$HERE/../../../temp/vr_notice/notice_test.exe}
mkdir -p "$(dirname "$OUT")"
g++ -std=c++17 -O1 -Wall -Wextra -Werror \
  -I"$HERE/../../../moonlight-android/app/src/main/jni/viple-openxr" \
  -I"$HERE/../../../moonlight-android/app/src/main/jni/moonlight-core/moonlight-common-c/src" \
  "$HERE/notice_test.cpp" -o "$OUT"
"$OUT"
