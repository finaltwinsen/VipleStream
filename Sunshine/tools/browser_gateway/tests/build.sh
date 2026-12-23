#!/usr/bin/env bash
# §BROWSER 閘道的單元測試：碼率（含線路模擬）、輸入、配對與裝置檔、連線限額、HTTP 規則、server 回應解析、WebSocket 的佇列與收尾、配對與收要求的 HTTP 介面、聲音轉換（要 libopus，server 本來就用）。
# 不需要 libdatachannel，也不連主機；網路只用 127.0.0.1。開發機 msys2 ucrt64 或 Linux 的 g++。執行檔放 repo 的 temp（不入 git）。
# nlohmann_json 的標頭：系統有裝就用系統的，否則用 JSON_INCLUDE，或 Sunshine 建置目錄裡已抓下來的那份。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../../.." && pwd)
SRC=$HERE/../src
LIBS="-lssl -lcrypto"
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
  LIBS="$LIBS -lws2_32 -lmswsock -lbcrypt -lcrypt32"
fi
OUTDIR=${OUTDIR:-$ROOT/temp/browser_gateway_tests}
mkdir -p "$OUTDIR"
if [ -z "${JSON_INCLUDE:-}" ]; then
  for d in "$ROOT"/Sunshine/build*/_deps/json-src/include "$ROOT"/Sunshine/build*/_deps/json-src/single_include; do
    if [ -f "$d/nlohmann/json.hpp" ]; then
      JSON_INCLUDE=$d
      break
    fi
  done
fi
# _GLIBCXX_ASSERTIONS：測試時檢查容器的使用前提
FLAGS=(-std=c++20 -O1 -Wall -Wextra -Werror -D_GLIBCXX_ASSERTIONS -I"$SRC" -I"$HERE")
if [ -n "${JSON_INCLUDE:-}" ]; then
  FLAGS+=(-isystem "$JSON_INCLUDE")
fi

build() {  # 測試名 來源…
  local name=$1
  shift
  local sources=()
  local s
  for s in "$@"; do
    sources+=("$SRC/$s.cpp")
  done
  # shellcheck disable=SC2086
  g++ "${FLAGS[@]}" "$HERE/$name.cpp" "${sources[@]}" -o "$OUTDIR/$name" $LIBS
}

build test_rate_control rate_control
build test_input input
build test_input_queue input_queue
build test_control_queue
build test_http_rules http_rules config util
build test_auth auth admission util log
build test_admission admission
build test_rate_sim rate_control
build test_host_client host_client codec_info util log
build test_ws ws_transport util
LIBS="$LIBS -lopus" build test_pairing http_server http_rules admission auth host_client ws_transport input rate_control codec_info util log audio_convert
LIBS="$LIBS -lopus" build test_audio_convert audio_convert

failed=0
for t in test_rate_control test_rate_sim test_input test_input_queue test_control_queue test_http_rules test_auth test_admission test_host_client test_ws test_pairing test_audio_convert; do
  "$OUTDIR/$t" "$OUTDIR" || failed=1
done
# 前端的規則（鎖住滑鼠、WebRTC 的畫面交給 worker、從背景回來、輸入的開關、解碼失敗、補幀停用、文字分段、聲音格式）。有 node 才跑
if command -v node > /dev/null; then
  node "$HERE/test_pointer_policy.mjs" || failed=1
  node "$HERE/test_rtc_worker.mjs" || failed=1
  node "$HERE/test_browser_logic.mjs" "$OUTDIR" || failed=1
fi
exit $failed
