#!/usr/bin/env bash
# §MEDIA-XVOL（T47）：client 端移動決策（app/backend/mediamovepolicy.h）的單元測試（不連 Qt）。
# 開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUTDIR=${OUTDIR:-$HERE/../../../temp/media_move}
mkdir -p "$OUTDIR"
g++ -std=c++17 -O1 -Wall -Wextra -Werror "$HERE/test_media_move_policy.cpp" -o "$OUTDIR/test_media_move_policy"
"$OUTDIR/test_media_move_policy"
