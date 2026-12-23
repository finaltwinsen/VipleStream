#!/usr/bin/env bash
# §TIPS 單元測試（不連 Qt）：開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
#   transition_tips_test  轉場提示（streaming/transitiontips.h）：各情境列哪些、結束串流加倍、抽樣邊界、載入畫面收掉的時機
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${OUTEXE:-$HERE/../../../temp/transition_tips/transition_tips_test.exe}
mkdir -p "$(dirname "$OUT")"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -DTRANSITIONTIPS_NO_QT -I"${APPDIR:-$HERE/../../app}" "$HERE/transition_tips_test.cpp" -o "$OUT"
"$OUT"
