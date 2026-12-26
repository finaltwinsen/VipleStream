#!/usr/bin/env bash
# §VR-UPLINK-REPLAY 單元測試（不依賴 Qt／SDL／OpenXR）：開發機 msys2 ucrt64 或 Linux 的 g++。
# 執行檔放系統暫存目錄（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
APP=${APPDIR:-$HERE/../../app}
OUTDIR=${OUTDIR:-${TMPDIR:-/tmp}/vr_uplink_replay}
mkdir -p "$OUTDIR"
g++ -std=c++17 -O2 -Wall -Wextra -Werror -I"$APP" "$HERE/uplink_replay_test.cpp" -o "$OUTDIR/uplink_replay_test.exe"
"$OUTDIR/uplink_replay_test.exe"
