#!/usr/bin/env bash
# §LINUX-VR 建置 viple_vr_recv（Linux x86_64、NVIDIA 驅動）。不需要 CUDA SDK：
# CUDA／NVENC 型別取自 nv-codec-headers，函式執行時 dlopen；bgra2nv12.cu 用 clang 的 CUDA 前端只產生 PTX。
# 用法：bash build.sh [輸出目錄]；NVCODEC_INC=<含 ffnvcodec/ 的目錄>（預設找 repo 的 Sunshine/third-party/nv-codec-headers/include）
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${1:-$HERE/build}"
mkdir -p "$OUT"
if [[ -z "${NVCODEC_INC:-}" ]]; then
  for c in "$HERE/../../../third-party/nv-codec-headers/include" "$HERE/include"; do
    if [[ -f "$c/ffnvcodec/nvEncodeAPI.h" ]]; then NVCODEC_INC="$c"; break; fi
  done
fi
[[ -f "${NVCODEC_INC:-}/ffnvcodec/nvEncodeAPI.h" ]] || { echo "[ERROR] 找不到 ffnvcodec/nvEncodeAPI.h，請設 NVCODEC_INC"; exit 1; }
clang -x cuda --cuda-device-only -nocudainc -nocudalib --cuda-gpu-arch=sm_75 -O3 -S -o "$OUT/bgra2nv12.ptx" "$HERE/bgra2nv12.cu"
g++ -std=c++20 -O2 -g -Wall -Wno-missing-field-initializers -Wno-unused-variable -Wno-unused-function \
  -I"$NVCODEC_INC" -o "$OUT/viple_vr_recv" "$HERE/viple_vr_recv.cpp" -ldl -lpthread
echo "[build] 完成：$OUT/viple_vr_recv"
