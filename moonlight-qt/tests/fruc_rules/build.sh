#!/usr/bin/env bash
# 補幀 renderer 的純邏輯單元測試（§NVOF-TIMELINE／§SWAPCHAIN-WATCH／§FRUC-VIDEO-RECT），不需要 Qt、SDL、GPU：
# 開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）。
# 有 ThreadSanitizer 的機器（Linux）另外用它重跑一次 timeline 的兩條執行緒測試。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
INC=${INCDIR:-$HERE/../../app/streaming/video/ffmpeg-renderers}
OUT=${OUTDIR:-$HERE/../../../temp/fruc_rules}
mkdir -p "$OUT"
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -I$INC"
rc=0
for t in nvof_timeline swapchain_watch srvwarp_layout; do
  g++ $FLAGS "$HERE/test_$t.cpp" -o "$OUT/test_$t" -pthread
  "$OUT/test_$t" || rc=1
done
if [ "$(uname -s)" = Linux ] && g++ $FLAGS -fsanitize=thread "$HERE/test_nvof_timeline.cpp" -o "$OUT/test_nvof_timeline_tsan" -pthread 2>/dev/null; then
  echo "== nvof_timeline (ThreadSanitizer)"
  "$OUT/test_nvof_timeline_tsan" || rc=1
fi
[ $rc -eq 0 ] && echo "RESULT PASS" || echo "RESULT FAIL"
exit $rc
