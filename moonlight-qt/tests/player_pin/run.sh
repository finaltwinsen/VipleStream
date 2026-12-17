#!/usr/bin/env bash
# §VR-PLAYER-PIN：影片模式讀主機分享的檔案時固定驗證主機憑證的測試（Linux；要 g++、python3、OpenSSL 3 以上與 SDL2 的開發檔）。
# 編的是真的 streaming/player/mediapipeline.cpp，對著 share_server.py 假裝的主機跑。
#
# 用法：bash run.sh <影片> [FFmpeg 安裝目錄…]
#   <影片>             大於 16 MB 的 mp4（H.264），沒有聲音也可以；例：
#                      ffmpeg -nostdin -f lavfi -i testsrc2=size=640x360:rate=30 -t 8 -c:v libx264 -pix_fmt yuv420p \
#                        -b:v 24M -minrate 24M -maxrate 24M -bufsize 24M -x264-params nal-hrd=cbr media.mp4
#   FFmpeg 安裝目錄    每一個各跑一次；沒給就用系統的。頭盔是 GnuTLS 後端、Quest 是 OpenSSL 3，兩種都要測
#   OUTDIR             產物（預設 repo 的 temp，不入 git）
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
APP=$(cd "${APPDIR:-$HERE/../../app}" && pwd)
MEDIA=$(realpath "${1:?usage: run.sh <media.mp4> [ffmpeg prefix...]}")
shift
OUT=${OUTDIR:-$HERE/../../../temp/player_pin}
mkdir -p "$OUT/certs"
OUT=$(cd "$OUT" && pwd)

g++ -std=c++17 -O1 -Wall "$HERE/make_certs.cpp" -o "$OUT/make_certs" $(pkg-config --cflags --libs openssl)
"$OUT/make_certs" "$OUT/certs"

PIDS=()
trap 'kill "${PIDS[@]}" 2>/dev/null || true' EXIT
ARGS=()
for h in host-a host-b host-early host-expired host-san host-issued; do
  rm -f "${OUT:?}/port_$h"
  python3 "$HERE/share_server.py" "$h" "$OUT/certs" "$MEDIA" "$OUT/port_$h" > "$OUT/server_$h.log" 2>&1 &
  PIDS+=($!)
done
for h in host-a host-b host-early host-expired host-san host-issued; do
  for _ in $(seq 1 100); do [ -s "$OUT/port_$h" ] && break; sleep 0.1; done
  ARGS+=("$h=$(cat "$OUT/port_$h")")
done
# 沒有人在聽的埠：綁一個再放掉
ARGS+=("closed=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')")

fail=0
run_one() {  # 名稱、編譯旗標、連結旗標
  g++ -std=c++17 -O1 -g -w -fsanitize=address,undefined -I"$APP" $2 $(pkg-config --cflags sdl2) \
    "$HERE/player_pin_test.cpp" "$APP/streaming/player/mediapipeline.cpp" "$APP/streaming/player/formatprobe.cpp" \
    -o "$OUT/player_pin_test_$1" $3 -lavformat -lavcodec -lswresample -lswscale -lavutil $(pkg-config --libs sdl2) -pthread
  SDL_AUDIODRIVER=dummy ASAN_OPTIONS=detect_leaks=0 "$OUT/player_pin_test_$1" "$OUT/certs" "${ARGS[@]}" 2> "$OUT/$1.log" || { fail=1; tail -15 "$OUT/$1.log"; }
}
if [ $# -eq 0 ]; then
  run_one system "$(pkg-config --cflags libavformat)" "$(pkg-config --libs-only-L libavformat)"
fi
for p in "$@"; do
  p=$(cd "$p" && pwd)
  run_one "$(basename "$p")" "-I$p/include" "-L$p/lib -Wl,-rpath,$p/lib"
done
# 冒充的主機連握手都過不了，一個位元組都不會送出去
if grep -q served "$OUT/server_host-b.log"; then
  echo "FAIL the impostor served data"
  fail=1
fi
exit $fail
