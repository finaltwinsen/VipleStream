#!/usr/bin/env bash
# §RELAY-UDP-V2：中繼 UDP 隧道封包編解碼（moonlight-common-c 的 src/UdpTunnel.c）的單元測試；不連 Qt／SDL。
# 開發機 msys2 ucrt64 或 Linux 的 g++（要有 OpenSSL 的 libcrypto）。執行檔放 repo 的 temp（不入 git）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUTDIR=${OUTDIR:-$HERE/../../../temp/relay_udp_token}
SRC=$HERE/../../moonlight-common-c/moonlight-common-c/src
ANDROID_SRC=$HERE/../../../moonlight-android/app/src/main/jni/moonlight-core/moonlight-common-c/src
mkdir -p "$OUTDIR"
# 兩份 common-c 的隧道檔必須逐位元組一致
for f in UdpTunnel.h UdpTunnel.c; do
  cmp "$SRC/$f" "$ANDROID_SRC/$f"
done
gcc -std=c11 -O1 -Wall -Wextra -Werror -c "$SRC/UdpTunnel.c" -o "$OUTDIR/UdpTunnel.o"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$SRC" "$HERE/test_relay_udp_token.cpp" "$OUTDIR/UdpTunnel.o" \
    -lcrypto -o "$OUTDIR/test_relay_udp_token"
"$OUTDIR/test_relay_udp_token"
