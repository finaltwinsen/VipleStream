#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# 一卡一眼（雙卡分眼）Vulkan layer 的建置（Linux x86_64；需要 g++、python3、Vulkan 標頭與 vk.xml）。
# 用法：bash build.sh [--test-tools] [輸出目錄]（預設 ./build）
#   產出 libVkLayer_viple_dualgpu.so 與指向它的 VkLayer_viple_dualgpu.json（explicit layer manifest）。
#   --test-tools：另建開發驗證用的雙卡接收端 viple_eye_recv 與條碼 PTX（需要 clang 與 nv-codec-headers）。
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TEST_TOOLS=0
if [[ "${1:-}" == "--test-tools" ]]; then
  TEST_TOOLS=1
  shift
fi
OUT="${1:-$HERE/build}"
mkdir -p "$OUT"
# §REVIEW-1215 R030：manifest 的 library_path 相對 manifest 目錄解析，輸出目錄必須先正規化成絕對路徑
OUT="$(cd "$OUT" && pwd)"
# 產生的包裝每次都重產（一定要和產生器、和這台的 Vulkan 標頭一致；曾有一次 ASan 版用到舊的，兩條執行緒同時錄同一條
# command buffer）。放在輸出目錄，原始碼目錄不放產生的檔（引號 include 會先找原始碼目錄）
# §LINUX-PORTABLE：系統標頭太舊時（Ubuntu 22.04）用 VIPLE_VULKAN_HEADERS（底下有 include/ 與 registry/）那一份；產生與編譯要同一份
INC=(-I"$OUT/gen")
if [[ -n "${VIPLE_VULKAN_HEADERS:-}" ]]; then
  export VK_XML="$VIPLE_VULKAN_HEADERS/registry/vk.xml" VK_CORE_H="$VIPLE_VULKAN_HEADERS/include/vulkan/vulkan_core.h"
  INC+=(-I"$VIPLE_VULKAN_HEADERS/include")
fi
bash "$HERE/gen/gen_all.sh" "$OUT/gen"
# -z nodelete：layer 也有背景執行緒（寫 log、第二張卡的錄製），Vulkan loader 卸載 layer 後不可讓它們跑到已卸載的程式碼
g++ -std=c++20 -O2 -g -fPIC -shared -ftls-model=initial-exec -fvisibility=hidden -pthread -Wall -Wno-missing-field-initializers -Wno-unused-parameter \
  "${INC[@]}" -o "$OUT/libVkLayer_viple_dualgpu.so" "$HERE/viple_layer.cpp" -ldl -pthread -Wl,-z,nodelete
# initial-exec 的 TLS 用的是載入時剩下的靜態額度（glibc 預設約 1.6 KB，和其他函式庫共用）；超過會
# "cannot allocate memory in static TLS block"，遊戲就悄悄只用一張卡。大的緩衝不要放 thread_local。
TLS=$(readelf -lW "$OUT/libVkLayer_viple_dualgpu.so" | awk '$1 == "TLS" { print $6 }')
echo "[build] TLS 用量：$((${TLS:-0})) 位元組"
if (( ${TLS:-0} > 1024 )); then
  echo "[build] 錯誤：thread_local 用量超過 1024 位元組，layer 會載入失敗" >&2
  exit 1
fi
cat > "$OUT/VkLayer_viple_dualgpu.json" <<JSON
{
  "file_format_version": "1.0.0",
  "layer": {
    "name": "VK_LAYER_VIPLE_dualgpu",
    "type": "GLOBAL",
    "library_path": "$OUT/libVkLayer_viple_dualgpu.so",
    "api_version": "1.3.0",
    "implementation_version": "2",
    "description": "VipleStream dual-GPU layer: mirror objects onto a second GPU and render one eye on each card"
  }
}
JSON
if [[ "$TEST_TOOLS" == 1 ]]; then
  if [[ -z "${NVCODEC_INC:-}" ]]; then
    for c in "$HERE/../../../third-party/nv-codec-headers/include" "$HERE/include"; do
      if [[ -f "$c/ffnvcodec/nvEncodeAPI.h" ]]; then NVCODEC_INC="$c"; break; fi
    done
  fi
  [[ -f "${NVCODEC_INC:-}/ffnvcodec/nvEncodeAPI.h" ]] || { echo "[ERROR] 找不到 ffnvcodec/nvEncodeAPI.h，請設 NVCODEC_INC"; exit 1; }
  clang -x cuda --cuda-device-only -nocudainc -nocudalib --cuda-gpu-arch=sm_75 -O3 -S -o "$OUT/read_barcode.ptx" "$HERE/kernels.cu"
  g++ -std=c++20 -O2 -g -Wall -Wno-missing-field-initializers -Wno-unused-variable -Wno-unused-function \
    -I"$NVCODEC_INC" -o "$OUT/viple_eye_recv" "$HERE/viple_eye_recv.cpp" -ldl -lpthread
fi
echo "[build] 完成：$OUT"
