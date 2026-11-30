#!/usr/bin/env bash
# §LINUX-VR 建置 libviple_openxr.so（Linux x86_64；需要 g++、glslc、Vulkan 與 OpenXR 標頭、libvulkan）。
# 用法：bash build.sh [輸出目錄]（預設 ./build）。產出 libviple_openxr.so 與指向它的 viple_openxr.json（XR_RUNTIME_JSON 用）。
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${1:-$HERE/build}"
mkdir -p "$OUT"
glslc -O -mfmt=c -fshader-stage=vert -o "$OUT/quad_vert.inc" "$HERE/quad.vert"
glslc -O -mfmt=c -fshader-stage=frag -o "$OUT/quad_frag.inc" "$HERE/quad.frag"
g++ -I"$OUT" -std=c++20 -O2 -g -fPIC -shared -fvisibility=hidden -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
  -o "$OUT/libviple_openxr.so" "$HERE/viple_openxr.cpp" -lvulkan -lpthread
cat > "$OUT/viple_openxr.json" <<JSON
{
  "file_format_version": "1.0.0",
  "runtime": {
    "name": "VipleStream VR",
    "library_path": "$OUT/libviple_openxr.so"
  }
}
JSON
echo "[build] 完成：$OUT/libviple_openxr.so"
