#!/usr/bin/env bash
# §RELAY-TLS：Qt client 連 relay 的憑證驗證測試（test_relay_tls.cpp）——Linux 用。
# 需要 g++、Qt 6 開發套件（pkg-config 找得到 Qt6Core／Qt6Network）與 openssl 命令列。
# 只編 test_relay_tls.cpp 與 app/backend/relaytls.cpp，SDL_log.h 用 stubs/ 的替身；產物放系統暫存目錄，不寫進 repo。
set -u
here="$(cd "$(dirname "$0")" && pwd)"
qt_root="$(cd "$here/../.." && pwd)"
out="${TMPDIR:-/tmp}/viple-relay-tls-tests"
rm -rf "$out/work"
mkdir -p "$out/work"

if ! flags="$(pkg-config --cflags --libs Qt6Core Qt6Network)"; then
    echo "[ERROR] pkg-config cannot find Qt6Core / Qt6Network"
    exit 2
fi
if ! command -v openssl >/dev/null; then
    echo "[ERROR] openssl not found"
    exit 2
fi

# shellcheck disable=SC2086
if ! g++ -std=c++17 -O2 -fPIC -Wall -Wextra -I"$here/stubs" -I"$qt_root/app/backend" \
        "$here/test_relay_tls.cpp" "$qt_root/app/backend/relaytls.cpp" $flags -o "$out/test_relay_tls"; then
    echo "relay tls: FAIL (build)"
    exit 1
fi

"$out/test_relay_tls" "$out/work" "$(command -v openssl)"
rc=$?
if [ $rc -eq 0 ]; then echo "relay tls: PASS"; else echo "relay tls: FAIL (rc=$rc)"; fi
exit $rc
