#!/usr/bin/env bash
# §TS-RELAY 的判斷邏輯測試。只需要 g++（Windows 用 MSYS2 UCRT64：PATH=/c/msys64/ucrt64/bin:$PATH bash run_tests.sh）。
#   1. client 與 host 各放一份的 tailscaleretry.h／tailscale_retry.h、tailscalecli.h／tailscale_cli.h 內容必須相同
#   2. test_ts_retry.cpp、test_tailscale_cli.cpp 對兩份各編一次、各跑一次
# 產物放系統暫存目錄，不寫進 repo。
set -u
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../../.." && pwd)"
client_h="$root/moonlight-qt/app/backend/tailscaleretry.h"
host_h="$root/Sunshine/src/tailscale_retry.h"
client_cli_h="$root/moonlight-qt/app/backend/tailscalecli.h"
host_cli_h="$root/Sunshine/src/tailscale_cli.h"
out="${TMPDIR:-/tmp}/viple-ts-relay-tests"
mkdir -p "$out"
fail=0

if cmp -s "$client_h" "$host_h"; then
    echo "same header on both sides: PASS"
else
    echo "same header on both sides: FAIL ($client_h and $host_h differ)"
    fail=1
fi

if cmp -s "$client_cli_h" "$host_cli_h"; then
    echo "same CLI header on both sides: PASS"
else
    echo "same CLI header on both sides: FAIL ($client_cli_h and $host_cli_h differ)"
    fail=1
fi

for side in client host; do
    if [ "$side" = client ]; then
        h="$client_h"
        cli_h="$client_cli_h"
    else
        h="$host_h"
        cli_h="$host_cli_h"
    fi
    if g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror \
           "-DTS_RETRY_HEADER=\"$h\"" -o "$out/test_ts_retry_$side" "$here/test_ts_retry.cpp" \
       && "$out/test_ts_retry_$side"; then
        echo "retry logic ($side header): PASS"
    else
        echo "retry logic ($side header): FAIL"
        fail=1
    fi
    if g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror \
           "-DTSCLI_HEADER=\"$cli_h\"" -o "$out/test_tailscale_cli_$side" "$here/test_tailscale_cli.cpp" \
       && "$out/test_tailscale_cli_$side"; then
        echo "tailscale cli logic ($side header): PASS"
    else
        echo "tailscale cli logic ($side header): FAIL"
        fail=1
    fi
done
exit $fail
