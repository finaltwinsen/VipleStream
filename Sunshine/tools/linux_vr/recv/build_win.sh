#!/usr/bin/env bash
# §VR-XR-PORT（2026-12-08）建置 viple_vr_recv_win.exe（Windows x64；MSYS2 ucrt64 g++、Vulkan SDK）。不需要 CUDA／NVENC。
# 用法（MSYS2 或 Git Bash）：bash build_win.sh [輸出目錄]（預設 ./build/win，在 .gitignore 的 build/ 底下）。MINGW_BIN 可指定 g++ 所在目錄。
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${1:-$HERE/build/win}"
mkdir -p "$OUT"
MINGW_BIN="${MINGW_BIN:-/c/msys64/ucrt64/bin}"
export PATH="$MINGW_BIN:$PATH"
[[ -n "${VULKAN_SDK:-}" ]] || { echo "[ERROR] 沒有 VULKAN_SDK 環境變數"; exit 1; }
VKSDK="$(cygpath -u "$VULKAN_SDK")"
GLSLC="$VKSDK/Bin/glslc"
[[ -x "$GLSLC" || -x "$GLSLC.exe" ]] || GLSLC=glslc
"$GLSLC" -O -mfmt=c -fshader-stage=comp -o "$OUT/readback_comp.inc" "$HERE/readback.comp"
g++ -I"$OUT" -I"$VKSDK/Include" -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -D_WIN32_WINNT=0x0A00 -D_USE_MATH_DEFINES \
  -o "$OUT/viple_vr_recv_win.exe" "$HERE/viple_vr_recv_win.cpp" "$VKSDK/Lib/vulkan-1.lib" -static -ladvapi32
echo "[build] 完成：$OUT/viple_vr_recv_win.exe"
