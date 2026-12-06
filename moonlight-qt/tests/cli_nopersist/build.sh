#!/usr/bin/env bash
# §CLI-NOPERSIST 與 §FLAT-REPAIR-TS 的單元測試（不連 Qt）：開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
#   cli_nopersist_test   命令列覆寫只用在那一場（app/settings/clioverride.h）
#   flat_ml_policy_test  平面場次要不要向 host 要多連線 hub（app/streaming/flatmlpolicy.h）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
APP=${APPDIR:-$HERE/../../app}
OUTDIR=${OUTDIR:-$HERE/../../../temp/cli_nopersist}
mkdir -p "$OUTDIR"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$APP" "$HERE/cli_nopersist_test.cpp" -o "$OUTDIR/cli_nopersist_test"
"$OUTDIR/cli_nopersist_test"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$APP" "$HERE/../flat_ml_policy/flat_ml_policy_test.cpp" -o "$OUTDIR/flat_ml_policy_test"
"$OUTDIR/flat_ml_policy_test"
