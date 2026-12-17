#!/usr/bin/env bash
# VipleStream 2.0 §VR-PLAYER-BUF：影片播放器的測試片段（全部用 FFmpeg 合成，沒有任何下載的影片）。
#
# 每個片段：1280×720、30 fps、每整秒一聲 100 ms 的音（前半音高＝秒 mod 20、後半＝秒 ÷ 20）——pipeline_probe 靠音高認出那一聲
# 是第幾秒，和同一秒的影像比對影音偏移。影像加雜訊撐到固定碼率，給限速伺服器用。
#
# 音訊時間戳的缺口（R056）用 noise bitstream filter 把那一段的「音訊封包」丟掉，前後封包的時間戳不動：
#   ffmpeg -i 來源 -c copy -bsf:a "noise=drop='between(pts*tb,10,10.8)'" 缺口.mkv
# 想拿自己的影片做缺口檔，對它跑同一行就可以（改時間；輸出用 .mkv，時間戳原樣保留）。
#
# 用法：bash gen_clips.sh <輸出資料夾>（約 1 分鐘、700 MB）
set -euo pipefail
OUT=${1:?output dir}
mkdir -p "$OUT"
cd "$OUT"
FF="ffmpeg -nostdin -hide_banner -loglevel error -y"
BEEP="aevalsrc=exprs='0.7*sin(2*PI*(400+40*if(lt(mod(t,1),0.05),mod(floor(t),20),floor(t/20)))*t)*lt(mod(t,1),0.1)':s=48000"

# $1 檔名、$2 長度（秒）、$3 影像碼率（Mbps）
base() {
  $FF -f lavfi -i "testsrc2=s=1280x720:r=30,noise=alls=40:allf=t" -f lavfi -i "$BEEP" -t "$2" \
      -c:v libx264 -preset veryfast -b:v "$3M" -minrate "$3M" -maxrate "$3M" -bufsize "$3M" -x264-params nal-hrd=cbr \
      -g 60 -pix_fmt yuv420p -c:a aac -b:a 128k -ac 2 -movflags +faststart "$1"
}
base net_12.mp4 120 12.5   # 外網那一支：大約 12.7 Mbps
base small.mp4 60 2

drop_audio() {  # $1 來源、$2 輸出、$3 丟掉哪些音訊封包（pts*tb＝秒）
  $FF -i "$1" -c copy -bsf:a "noise=drop='$3'" "$2"
}
drop_audio small.mp4 gap_0.8.mkv  "between(pts*tb,10.17,10.97)"  # 不要切在整秒的那一聲中間
drop_audio small.mp4 gap_0.8.mp4  "between(pts*tb,10.17,10.97)"
drop_audio small.mp4 gap_3.mkv    "between(pts*tb,10.2,13.2)"
drop_audio small.mp4 gap_25.mkv   "between(pts*tb,10.2,35.2)"
drop_audio small.mp4 gap_many.mkv "between(mod(pts*tb,6),2.2,3.1)"
# 音軌比影像早結束 45 秒、音軌晚 4.5 秒才開始
drop_audio small.mp4 audio_ends.mkv "gt(pts*tb,15.5)"
drop_audio net_12.mp4 audio_ends_big.mkv "gt(pts*tb,15.5)"  # 後面還有 160 MB 的影像（超過佇列的 64 MB）
drop_audio small.mp4 audio_late.mkv "lt(pts*tb,4.5)"
# 影像與聲音的時間戳一起往後跳 67 秒（接起來的錄影）
$FF -i small.mp4 -c copy -bsf:v "setts=pts='PTS+if(gte(PTS*TB,20),67/TB,0)':dts='DTS+if(gte(PTS*TB,20),67/TB,0)'" \
    -bsf:a "setts=ts='TS+if(gte(TS*TB,20),67/TB,0)'" jump_both.mkv
# 起始時間不是 0 的 .ts（電視錄影、藍光）：601.4 秒與 FFmpeg 預設的 1.4 秒
$FF -i small.mp4 -c copy -output_ts_offset 600 off600.ts
$FF -i small.mp4 -c copy plain.ts
# 同上，影像又比聲音晚 2 秒：跳轉之後先讀到聲音、後讀到影像
$FF -itsoffset 2 -i small.mp4 -i small.mp4 -map 0:v -map 1:a -c copy -output_ts_offset 600 off600_late.ts
# 只有影像、只有聲音（影像與聲音分開兩條的網站）、HLS
$FF -i net_12.mp4 -c copy -an net_12_silent.mp4
$FF -i net_12.mp4 -c copy -vn net_12_audio.m4a
$FF -i net_12.mp4 -c copy -t 60 -hls_time 4 -hls_playlist_type vod -hls_segment_filename 'hls_%03d.ts' hls.m3u8
# 投影片：每 8 秒才換一張，聲音照常
$FF -f lavfi -i "testsrc2=s=1280x720:r=1/8" -f lavfi -i "$BEEP" -t 64 -c:v libx264 -preset veryfast -pix_fmt yuv420p -c:a aac -b:a 128k slides.mp4
$FF -i slides.mp4 -c copy slides.mkv
ls -la
