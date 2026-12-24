#!/usr/bin/env bash
# §VR-PLAYER-PIN：影片模式釘選憑證的 loopback TLS 測試（MSYS2 ucrt64 或 Linux 的 g++＋OpenSSL 3）。
# 建置產物放 repo 的 temp（不入 git）。執行檔結束碼＝失敗數。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${1:-$HERE/../../../temp/player_cert_pin}
mkdir -p "$OUT"
LIBS="-lssl -lcrypto -pthread"
case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*) LIBS="$LIBS -lws2_32" ;;
esac
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$HERE/../../app" "$HERE/player_cert_pin_test.cpp" -o "$OUT/player_cert_pin_test" $LIBS
"$OUT/player_cert_pin_test"
