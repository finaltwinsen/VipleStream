#!/usr/bin/env bash
# §VR-FOVEA-RSCALE：注視點曲線與場次中降算圖比例的離線模型（單檔 g++，不連 Qt／OpenGL／網路）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTDIR:-$ROOT/temp/fovea_scale}
mkdir -p "$OUT"
g++ -std=c++17 -O2 -Wall -Wextra -Werror -I"$ROOT/Sunshine" "$HERE/fovea_scale_model.cpp" -o "$OUT/fovea_scale_model.exe"
"$OUT/fovea_scale_model.exe"
