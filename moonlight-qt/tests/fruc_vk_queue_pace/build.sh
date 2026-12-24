#!/usr/bin/env bash
# §FRUC-VK-QUEUE：Vulkan 補幀送出佇列墊高少送補幀（queue_pace.h）的單元測試。
# 不需要 Qt、SDL、Vulkan；執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
INC=${INCDIR:-$HERE/../../app/streaming/video/ffmpeg-renderers/pacer}
OUT=${OUTDIR:-$HERE/../../../temp/fruc_vk_queue_pace}
mkdir -p "$OUT"
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -I$INC"
g++ $FLAGS "$HERE/test_fruc_vk_queue_pace.cpp" -o "$OUT/test_fruc_vk_queue_pace"
if "$OUT/test_fruc_vk_queue_pace"; then
  echo "RESULT PASS"
  exit 0
fi
echo "RESULT FAIL"
exit 1
