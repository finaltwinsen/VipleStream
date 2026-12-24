#!/usr/bin/env bash
# §VR-RUNTIME-HEALTH：monitor_t 10 秒摘要（worst 眼別、平均／最大等待、沒有時間戳、放棄張數）測試。
# 不連 Qt／SDL／Vulkan；只用標準函式庫。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTDIR:-$ROOT/temp/vr_runtime_health_summary}
mkdir -p "$OUT"
g++ -std=c++20 -O1 -Wall -Wextra -Werror -I"$ROOT/Sunshine" -I"$ROOT/Sunshine/third-party" \
  "$HERE/health_summary_test.cpp" -o "$OUT/health_summary_test.exe"
"$OUT/health_summary_test.exe"
echo "RESULT PASS"
