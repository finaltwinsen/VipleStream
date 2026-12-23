#!/usr/bin/env bash
# 補幀設定搬移與預設碼率的單元測試：開發機 msys2 ucrt64 或 Linux 的 g++，不需要 Qt。執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTDIR:-$HERE/../../../temp/fruc_backend_migrate}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -g -Wall -Wextra -Werror "$HERE/test_fruc_backend_migrate.cpp" -o "$OUT/test_fruc_backend_migrate"
if "$OUT/test_fruc_backend_migrate"; then
  echo "RESULT PASS"
  exit 0
fi
echo "RESULT FAIL"
exit 1
