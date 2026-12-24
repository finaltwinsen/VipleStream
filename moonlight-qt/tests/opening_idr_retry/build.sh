#!/usr/bin/env bash
# §IDR-RETRY-OPEN：開場關鍵幀計時規則的單元測試（純 C，不連 Qt／SDL／網路）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/gcc.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUTDIR=${OUTDIR:-$HERE/../../../temp/opening_idr_retry}
mkdir -p "$OUTDIR"
gcc -std=c11 -O1 -Wall -Wextra -Werror "$HERE/test_opening_idr_retry.c" -o "$OUTDIR/test_opening_idr_retry"
"$OUTDIR/test_opening_idr_retry"
