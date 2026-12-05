#!/usr/bin/env bash
# §LINUX-VR 建置 viple_xr_probe（Linux x86_64；需要 g++、Vulkan 與 OpenXR 標頭、libvulkan、libopenxr_loader）。
# 用法：bash build.sh [輸出目錄]（預設 ./build）。
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${1:-$HERE/build}"
mkdir -p "$OUT"
g++ -std=c++20 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
  -o "$OUT/viple_xr_probe" "$HERE/viple_xr_probe.cpp" -lopenxr_loader -lvulkan
echo "[build] 完成：$OUT/viple_xr_probe"
