#!/usr/bin/env bash
# §VR-GAME-MV：主機動態向量的解碼（vrgamemv.cpp）與「逐格還原」的舊寫法逐位元比對，並印出兩種寫法的時間（只參考，不判定）。
# 用真的 vrgamemv.cpp 與 lz4.c，SDL 是假的（共用 fruc_retry_gate 那一份）。開發機 msys2 ucrt64 或 Linux 的 gcc。執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
VR=$HERE/../../app/streaming/vr
OUT=${OUTDIR:-$HERE/../../../temp/vr_gamemv_decode}
mkdir -p "$OUT"
gcc -O2 -c "$VR/lz4/lz4.c" -o "$OUT/lz4.o"
g++ -std=c++17 -O2 -Wall -Wextra -Werror -I"$HERE/../fruc_retry_gate" -I"$VR" "$HERE/decode_test.cpp" "$VR/vrgamemv.cpp" "$OUT/lz4.o" -o "$OUT/decode_test.exe"
"$OUT/decode_test.exe"
