#!/usr/bin/env bash
# §VR-YUV-DIRECT：非分塊 VR 影像直接從 YUV 畫（streaming/xr/xryuvdirect.h）對原本 libplacebo 那條路的逐像素比對。
# 需要有 Vulkan 的顯示卡（不開視窗）。開發機用 msys2 ucrt64 的 g++ 連 moonlight-qt/libs 的 libplacebo；Linux 用 pkg-config。
# 參數原樣交給測試程式：--bench 印 GPU 時間、--device=<名稱> 指定顯示卡。執行檔放 repo 的 temp（不入 git）
# libs 不在這個工作樹時（libs 不入 git）用 PLLIBS 指到有 libs/windows 的那一份
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
QT=$(cd "$HERE/../.." && pwd)
OUT=${OUTEXE:-$QT/../temp/xr_yuv_direct/yuv_direct_test.exe}
mkdir -p "$(dirname "$OUT")"
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
  LIBS=${PLLIBS:-$QT/libs/windows}
  export PATH="$LIBS/lib/x64:$PATH"
  FLAGS=(-I"$LIBS/include/x64" "$LIBS/lib/x64/libplacebo-360.dll" "$(cygpath "$SYSTEMROOT")/System32/vulkan-1.dll")
else
  # shellcheck disable=SC2207
  FLAGS=($(pkg-config --cflags --libs libplacebo vulkan))
fi
# vulkan.h：libplacebo/vulkan.h 要用（開發機在 libs 的 include，沒有就用 VULKAN_SDK）
if [ -n "${VULKAN_SDK:-}" ]; then
  FLAGS+=(-I"$VULKAN_SDK/Include" -I"$VULKAN_SDK/include")
fi
g++ -std=c++17 -O2 -Wall -Wextra -Wno-missing-field-initializers -I"$QT/app" "$HERE/yuv_direct_test.cpp" "${FLAGS[@]}" -o "$OUT"
"$OUT" "$QT/app/streaming/xr/xrvideo.cpp" "$@"
