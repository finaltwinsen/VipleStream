#!/usr/bin/env bash
# §LINUX-VR 建置 libviple_openxr.so（Linux x86_64；需要 g++、glslc、Vulkan 與 OpenXR 標頭、libvulkan）。
# 用法：bash build.sh [輸出目錄]（預設 ./build）。產出 libviple_openxr.so 與指向它的 viple_openxr.json（XR_RUNTIME_JSON 用）。
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${1:-$HERE/build}"
mkdir -p "$OUT"
# §REVIEW-1215 SV-R032：轉成絕對路徑。相對路徑寫進 JSON 的 library_path 會被 OpenXR loader 當成相對於 JSON 所在目錄，載不到 runtime
OUT="$(cd "$OUT" && pwd)"
glslc -O -mfmt=c -fshader-stage=vert -o "$OUT/quad_vert.inc" "$HERE/quad.vert"
glslc -O -mfmt=c -fshader-stage=frag -o "$OUT/quad_frag.inc" "$HERE/quad.frag"
# -z nodelete：OpenXR loader 在 xrDestroyInstance 會 dlclose runtime，但 relay、看門狗是 detached 執行緒；
# 程式碼被卸載後它們一醒來就當掉（Proton 的 steam.exe 先開關一次 instance，12-07 實測四輪都當、遊戲卡在載入）
g++ -I"$OUT" -std=c++20 -O2 -g -fPIC -shared -fvisibility=hidden -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
  -o "$OUT/libviple_openxr.so" "$HERE/viple_openxr.cpp" -lvulkan -lpthread -Wl,-z,nodelete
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
