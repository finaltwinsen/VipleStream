#!/usr/bin/env bash
# §VR-RFI-EARLY 單元測試：開發機 msys2 ucrt64 或 Linux 的 gcc。執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/gcc.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUTDIR=${OUTDIR:-$HERE/../../../temp/vr_rfi_early}
mkdir -p "$OUTDIR"
gcc -std=c11 -O1 -Wall -Wextra -Wno-unused-function -I"$HERE/../../moonlight-common-c/moonlight-common-c/src" "$HERE/rfi_early_test.c" -o "$OUTDIR/rfi_early_test.exe"
"$OUTDIR/rfi_early_test.exe"
