#!/usr/bin/env bash
# §VR-XR-RING：尺寸待定計數在回到目前環尺寸時歸零（reset_pending）的測試；不碰 Vulkan。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTDIR:-$ROOT/temp/vr_xr_ring_reset}
mkdir -p "$OUT"
g++ -std=c++20 -O1 -Wall -Wextra -Werror -I"$ROOT/Sunshine/tools/linux_vr/runtime" \
  "$HERE/ring_reset_test.cpp" -o "$OUT/ring_reset_test.exe"
"$OUT/ring_reset_test.exe"
echo "RESULT PASS"
