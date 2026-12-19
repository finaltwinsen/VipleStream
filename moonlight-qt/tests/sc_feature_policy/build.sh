#!/usr/bin/env bash
# §SC-HID-NOREPLY 單元測試：開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUTDIR=${OUTDIR:-$HERE/../../../temp/sc_feature_policy}
mkdir -p "$OUTDIR"
g++ -std=c++17 -O1 -Wall -Wextra "$HERE/test_sc_feature_policy.cpp" -o "$OUTDIR/test_sc_feature_policy.exe"
"$OUTDIR/test_sc_feature_policy.exe"
