#!/usr/bin/env bash
# 中繼隧道 peer UUID 宣告（app/backend/relaytunnelpeers.h）的單元測試；不連 Qt／SDL。
# 開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUTDIR=${OUTDIR:-$HERE/../../../temp/relay_tunnel_peers}
mkdir -p "$OUTDIR"
g++ -std=c++17 -O1 -Wall -Wextra -Werror "$HERE/test_relay_tunnel_peers.cpp" -o "$OUTDIR/test_relay_tunnel_peers"
"$OUTDIR/test_relay_tunnel_peers"
