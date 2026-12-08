#!/usr/bin/env bash
# §VR-XR-PORT（2026-12-08）建置 viple_xr_probe_d3d11.exe（Windows x64；MSYS2 ucrt64 g++）。
# 不連結 OpenXR loader、d3d11、dxgi：執行時以完整路徑載入（--loader、--dxvk），不用安裝任何東西。
# 用法：bash build_win.sh [輸出目錄]（預設 ./build/win，在 .gitignore 的 build/ 底下）。
# OpenXR 標頭：OPENXR_INC，沒指定時用 ../runtime/build_win.sh 下載到 ../runtime/build/win/deps 的那一份（先建 runtime）。
# Vulkan 標頭（DXVK interop 宣告用到 Vulkan 型別）：VULKAN_SDK。
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${1:-$HERE/build/win}"
mkdir -p "$OUT"
MINGW_BIN="${MINGW_BIN:-/c/msys64/ucrt64/bin}"
export PATH="$MINGW_BIN:$PATH"
[[ -n "${VULKAN_SDK:-}" ]] || { echo "[ERROR] 沒有 VULKAN_SDK 環境變數"; exit 1; }
VKSDK="$(cygpath -u "$VULKAN_SDK")"
OPENXR_INC="${OPENXR_INC:-$HERE/../runtime/build/win/deps/OpenXR-SDK-release-1.1.65/include}"
[[ -f "$OPENXR_INC/openxr/openxr.h" ]] || { echo "[ERROR] 找不到 OpenXR 標頭（OPENXR_INC=$OPENXR_INC）；先跑 ../runtime/build_win.sh 或指定 OPENXR_INC"; exit 1; }
g++ -I"$OPENXR_INC" -I"$VKSDK/Include" -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -D_WIN32_WINNT=0x0A00 -D_USE_MATH_DEFINES \
  -o "$OUT/viple_xr_probe_d3d11.exe" "$HERE/viple_xr_probe_d3d11.cpp" -static
echo "[build] 完成：$OUT/viple_xr_probe_d3d11.exe"
