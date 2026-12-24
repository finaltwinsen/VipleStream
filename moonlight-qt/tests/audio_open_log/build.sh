#!/usr/bin/env bash
# §AUDIO-OPEN-TIME：音訊輸出開啟耗時格式的純邏輯測試（不連 Qt／SDL）。
# 執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTDIR:-$HERE/../../../temp/audio_open_log}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"${APPDIR:-$HERE/../../app}/streaming/audio" \
  "$HERE/test_audio_open_log.cpp" -o "$OUT/test_audio_open_log"
"$OUT/test_audio_open_log"
echo "RESULT PASS"
