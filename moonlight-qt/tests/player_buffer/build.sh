#!/usr/bin/env bash
# VipleStream 2.0 §VR-PLAYER-BUF：影片播放器的緩衝與音訊缺口測試。執行檔放 repo 的 temp（不入 git）。
#   bash build.sh         純邏輯（playerbuffer.h）：建完直接跑，結束碼＝失敗數。開發機 msys2 ucrt64 或 Linux 的 g++
#   bash build.sh clips   再建 pipeline_probe（真的 mediapipeline.cpp＋FFmpeg，不出聲、不開視窗）、產生測試片段、跑音訊缺口那一組
#                         （約 4 分鐘；要 FFmpeg 的開發檔與 SDL2 的標頭，只在 Linux 用過）
# 限速連線的測試自己開 slow_server.py 再跑 pipeline_probe，用法寫在兩個檔的開頭。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -x /c/msys64/ucrt64/bin/g++.exe ]; then
  export PATH=/c/msys64/ucrt64/bin:$PATH
fi
APP=${APPDIR:-$HERE/../../app}
OUT=${OUTDIR:-$HERE/../../../temp/player_buffer}
mkdir -p "$OUT"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$APP" "$HERE/buffer_policy_test.cpp" -o "$OUT/buffer_policy_test.exe"
"$OUT/buffer_policy_test.exe"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$APP" "$HERE/drain_test.cpp" -o "$OUT/drain_test.exe"
"$OUT/drain_test.exe"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$APP" "$HERE/range_prefetch_test.cpp" -o "$OUT/range_prefetch_test.exe"
"$OUT/range_prefetch_test.exe"
g++ -std=c++17 -O1 -Wall -Wextra -Werror -I"$APP" "$HERE/transcode_caps_test.cpp" -o "$OUT/transcode_caps_test.exe"
"$OUT/transcode_caps_test.exe"
[ "${1:-}" = clips ] || exit 0

g++ -std=c++17 -O2 -Wall -Wextra -pthread -I"$APP" $(pkg-config --cflags sdl2) "$HERE/pipeline_probe.cpp" \
  "$APP/streaming/player/mediapipeline.cpp" "$APP/streaming/player/formatprobe.cpp" \
  $(pkg-config --libs libavformat libavcodec libswresample libswscale libavutil) -o "$OUT/pipeline_probe"
[ -f "$OUT/clips/slides.mkv" ] && [ -f "$OUT/clips/off600_late.ts" ] || bash "$HERE/gen_clips.sh" "$OUT/clips"
fail=0
MAX_FREEZE=99
MAX_UNMATCHED=0
check() {  # 片段 播幾秒 其他參數…：不可以停、每一聲都對得上影像（最多 MAX_UNMATCHED 聲例外）、影音差不到 30 ms、畫面不動最多 MAX_FREEZE 秒
  local line log="$OUT/$1${4:+-${4//:/_}}.log"
  "$OUT/pipeline_probe" "$OUT/clips/$1" "$2" "${@:3}" > "$log" 2>&1 < /dev/null || true
  line=$(grep '^RESULT' "$log") || line="RESULT (no result)"
  if [[ $line =~ stops=0\  && $line =~ unmatched=([0-9]+)\  && ${BASH_REMATCH[1]} -le $MAX_UNMATCHED && $line =~ worstAv=([0-9]+)\  && ${BASH_REMATCH[1]} -le 30 &&
        $line =~ freeze=([0-9]+) && ${BASH_REMATCH[1]} -lt $MAX_FREEZE ]]; then
    echo "ok   $1 ${*:3}"
  else
    echo "FAIL $1 ${*:3}: $line"
    grep -E 'PLAYER-BUF|^stop' "$log" || true
    fail=$((fail + 1))
  fi
}
check small.mp4 14
check gap_0.8.mkv 19.5
check gap_0.8.mp4 19.5
check gap_3.mkv 21.5
check gap_25.mkv 44.5
check gap_many.mkv 40.5
check audio_ends.mkv 62
check audio_ends_big.mkv 30
check audio_late.mkv 14.5
check jump_both.mkv 34.5 --jump 20:67
# 跳轉之後影像要馬上繼續走：檔案的起始時間不是 0（實際落在目標之後）、落在接起來的錄影中間、落在真的沒有聲音的一段（照補靜音）
MAX_FREEZE=1
check off600.ts 14 --seek 5:30 --jump 0:601.4
check off600.ts 14 --seek 5:0 --jump 0:601.4
check plain.ts 14 --seek 5:0 --jump 0:1.467
check gap_25.mkv 34 --seek 5:15
check audio_ends.mkv 14 --seek 5:30
MAX_UNMATCHED=1  # 接起來的地方切在一聲中間，那一聲認不出是第幾秒
check jump_both.mkv 14 --seek 5:40 --jump 20:67
MAX_UNMATCHED=4 MAX_FREEZE=3  # 開頭與跳轉之後各有 2 秒只有聲音
check off600_late.ts 14 --seek 5:30 --jump 0:601.4
echo "audio gap clips: $fail failed"
exit $fail
