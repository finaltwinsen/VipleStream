#!/usr/bin/env bash
# §FRUC-SRV-3X 主機協力補幀三倍純邏輯單元測試，不需要 Qt、SDL、GPU。
# 執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
INC=${INCDIR:-$HERE/../../app/streaming}
OUT=${OUTDIR:-$HERE/../../../temp/fruc_srv_triple}
mkdir -p "$OUT"
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -I$INC"
g++ $FLAGS "$HERE/test_fruc_srv_triple.cpp" -o "$OUT/test_fruc_srv_triple"
if "$OUT/test_fruc_srv_triple"; then
  echo "RESULT PASS"
  exit 0
fi
echo "RESULT FAIL"
exit 1
