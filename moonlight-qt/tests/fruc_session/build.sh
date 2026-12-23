#!/usr/bin/env bash
# §FRUC-SESSION 補幀狀態機的單元測試，不需要 Qt、SDL、GPU：
#   test_fruc_session  純邏輯（streaming/frucsession.h）的轉移表，每一格一個案例
#   test_fruc_store    接在真的 flatmvstore.cpp 上（假的 SDL 共用 fruc_retry_gate 那一份），看窗、幀率與旗標有沒有接對
# 執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
INC=${INCDIR:-$HERE/../../app/streaming}
OUT=${OUTDIR:-$HERE/../../../temp/fruc_session}
mkdir -p "$OUT"
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -I$INC"
g++ $FLAGS -Werror "$HERE/test_fruc_session.cpp" -o "$OUT/test_fruc_session"
g++ $FLAGS -I"$HERE/../fruc_retry_gate" -I"$INC/video" "$HERE/test_fruc_store.cpp" "$INC/video/flatmvstore.cpp" -o "$OUT/test_fruc_store"
if "$OUT/test_fruc_session" && "$OUT/test_fruc_store" | grep -v "^    log:"; then
  echo "RESULT PASS"
  exit 0
fi
echo "RESULT FAIL"
exit 1
