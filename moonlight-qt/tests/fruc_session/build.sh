#!/usr/bin/env bash
# §FRUC-SESSION 補幀狀態機（streaming/frucsession.h）的單元測試：轉移表每一格一個案例。不需要 Qt、SDL、GPU。
# 執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
INC=${INCDIR:-$HERE/../../app/streaming}
OUT=${OUTDIR:-$HERE/../../../temp/fruc_session}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -g -Wall -Wextra -Werror -I"$INC" "$HERE/test_fruc_session.cpp" -o "$OUT/test_fruc_session"
if "$OUT/test_fruc_session"; then
  echo "RESULT PASS"
  exit 0
fi
echo "RESULT FAIL"
exit 1
