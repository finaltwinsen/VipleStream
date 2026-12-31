#!/usr/bin/env bash
# §BROWSER 閘道的單元測試：碼率（含線路模擬）、輸入、配對與裝置檔、連線限額、HTTP 規則、server 回應解析、WebSocket 的佇列與收尾、配對與收要求的 HTTP 介面、聲音轉換（要 libopus，server 本來就用）、聲音封包的夾帶。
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
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  FLAGS+=(-DBOOST_ASIO_HAS_PTHREADS=1)  # 跟 CMakeLists.txt 一樣：各檔用同一種執行緒與鎖
fi
if [ -n "${JSON_INCLUDE:-}" ]; then
  FLAGS+=(-isystem "$JSON_INCLUDE")
fi

# 每個來源只編一次，JOBS 個一起編；連結也一起。JOBS 不要超過機器空下來的核心數
JOBS=${JOBS:-4}
OBJ=$OUTDIR/obj
mkdir -p "$OBJ"
TESTS=()
SOURCES=()
declare -A PARTS

add() {  # 測試名 來源…
  local name=$1
  shift
  TESTS+=("$name")
  PARTS[$name]="$*"
  SOURCES+=("$HERE/$name.cpp")
  local s
  for s in "$@"; do
    SOURCES+=("$SRC/$s.cpp")
  done
}

add test_rate_control rate_control
add test_input input
add test_input_queue input_queue
add test_early_frames
add test_timer_resolution
add test_control_queue
add test_audio_pack
add test_http_rules http_rules config util
add test_auth auth admission util log
add test_login_table util
add test_admission admission
add test_rate_sim rate_control
add test_burst_sim rate_control
add test_host_client host_client codec_info util log
add test_keep_direct host_client util log
add test_motion codec_info
add test_local_cursor util
add test_ws ws_transport rate_control util
add test_pairing http_server http_rules admission auth host_client ws_transport input rate_control codec_info util log audio_convert
add test_audio_convert audio_convert
add test_nat_sim rate_control admission
add test_rtc_timing
add test_rtc_audio rate_control
add test_rtc_video rate_control

running=0
reap() {  # 等到剩下不到 $1 個，任何一個失敗就停
  while [ "$running" -ge "$1" ]; do
    wait -n || exit 1
    running=$((running - 1))
  done
}

start() {
  reap "$JOBS"
  "$@" &
  running=$((running + 1))
}

while IFS= read -r f; do
  start g++ "${FLAGS[@]}" -c "$f" -o "$OBJ/$(basename "$f" .cpp).o"
done < <(printf '%s\n' "${SOURCES[@]}" | sort -u)
reap 1

for t in "${TESTS[@]}"; do
  objects=("$OBJ/$t.o")
  opus=
  for s in ${PARTS[$t]}; do
    objects+=("$OBJ/$s.o")
    [ "$s" != audio_convert ] || opus=-lopus
  done
  # shellcheck disable=SC2086
  start g++ "${objects[@]}" -o "$OUTDIR/$t" $LIBS $opus
done
reap 1

failed=0
for t in "${TESTS[@]}"; do
  "$OUTDIR/$t" "$OUTDIR" || failed=1
done
# 前端的規則（鎖住滑鼠、WebRTC 的畫面交給 worker、從背景回來、輸入的開關、解碼失敗、補幀停用、文字分段、聲音格式與緩衝）。有 node 才跑
if command -v node > /dev/null; then
  node "$HERE/test_pointer_policy.mjs" || failed=1
  node "$HERE/test_local_cursor.mjs" || failed=1
  node "$HERE/test_rtc_worker.mjs" || failed=1
  node "$HERE/test_browser_logic.mjs" "$OUTDIR" || failed=1
  node "$HERE/test_mse.mjs" || failed=1
  node "$HERE/test_burst_page.mjs" "$OUTDIR" "$OUTDIR/test_burst_sim" || failed=1
  node "$HERE/test_audio_playout.mjs" || failed=1
  node "$HERE/test_compat_logic.mjs" || failed=1
fi
exit $failed
