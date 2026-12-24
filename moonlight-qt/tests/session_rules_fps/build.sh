#!/usr/bin/env bash
# §FPS-CHANGE：串流中途改幀率後 clientRefreshRateX100 的去留（src/session_rules.h）單元測試。
# 只用標準函式庫，不連 Qt／SDL。執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${1:-$ROOT/temp/session_rules_fps}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$ROOT/Sunshine/src" "$HERE/test_session_rules_fps.cpp" -o "$OUT/test_session_rules_fps.exe"
"$OUT/test_session_rules_fps.exe"
