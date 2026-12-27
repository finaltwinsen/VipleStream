#!/usr/bin/env bash
# §VR-SYNTH-AUTO／§VR-SYNTH-RACE／GAP／BUSY／TEMPORAL／SRVREF、§VR-SWAP-REUSE 單元測試（不連 Qt／OpenXR）：開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTEXE:-$HERE/../../../temp/xr_synth_auto/synth_gate_test.exe}
mkdir -p "$(dirname "$OUT")"
g++ -std=c++17 -O1 -Wall -Wextra -I"${APPDIR:-$HERE/../../app}" "$HERE/synth_gate_test.cpp" -o "$OUT"
"$OUT"
# §VR-SYNTH-RACE／GAP／BUSY／TEMPORAL：補幀的幾條純邏輯規則（xrsynthguard.h）
OUT2="$(dirname "$OUT")/synth_guard_test.exe"
g++ -std=c++17 -O1 -Wall -Wextra -I"${APPDIR:-$HERE/../../app}" "$HERE/synth_guard_test.cpp" -o "$OUT2"
"$OUT2"
# §VR-SWAP-REUSE：swapchain 影像太快輪回來的時序模型（xrsynthguard.h 的 SwapReuse）
OUT3="$(dirname "$OUT")/swap_reuse_test.exe"
g++ -std=c++17 -O1 -Wall -Wextra -I"${APPDIR:-$HERE/../../app}" "$HERE/swap_reuse_test.cpp" -o "$OUT3"
"$OUT3"
# §VR-SYNTH-SHARED：真幀與補幀共用四條 swapchain 的 slot／切換判斷（xrswapring.h）
OUT4="$(dirname "$OUT")/swap_ring_test.exe"
g++ -std=c++17 -O1 -Wall -Wextra -I"${APPDIR:-$HERE/../../app}" "$HERE/swap_ring_test.cpp" -o "$OUT4"
"$OUT4"
# §VR-SYNTH-TIMELINE：每格該顯示哪個時刻的內容（xrtimeline.h），含整條流程的模擬
OUT5="$(dirname "$OUT")/timeline_test.exe"
g++ -std=c++17 -O1 -Wall -Wextra -I"${APPDIR:-$HERE/../../app}" "$HERE/timeline_test.cpp" -o "$OUT5"
"$OUT5"
# §FLAT-SYNTH：平面桌面補幀的向量純邏輯（xrflatsynth.h：wantsSynth、toUv、slotK）
OUT6="$(dirname "$OUT")/flat_synth_test.exe"
g++ -std=c++17 -O1 -Wall -Wextra -I"${APPDIR:-$HERE/../../app}" "$HERE/flat_synth_test.cpp" -o "$OUT6"
"$OUT6"
