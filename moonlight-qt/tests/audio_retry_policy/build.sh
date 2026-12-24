#!/usr/bin/env bash
# §LOGFIX-1212：音訊裝置開啟失敗退避（streaming/audio/audioretrypolicy.h）單元測試。
# 只用標準函式庫，不連 Qt／SDL／音訊裝置。執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
APP=${APPDIR:-$HERE/../../app}
OUT=${1:-$HERE/../../../temp/audio_retry_policy}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$APP" "$HERE/test_audio_retry_policy.cpp" -o "$OUT/test_audio_retry_policy.exe"
"$OUT/test_audio_retry_policy.exe"
