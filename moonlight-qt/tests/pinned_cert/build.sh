#!/usr/bin/env bash
# 釘選憑證比對規則（app/backend/pinnedcert.h，只用 OpenSSL）的單元測試：開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
OUT=${1:-$HERE/../../../temp/pinned_cert}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$HERE/../../app" "$HERE/pinned_cert_test.cpp" -o "$OUT/pinned_cert_test" -lssl -lcrypto
"$OUT/pinned_cert_test"
