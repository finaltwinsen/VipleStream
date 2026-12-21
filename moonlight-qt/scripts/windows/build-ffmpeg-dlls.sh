#!/bin/bash
# 重建 Windows client 隨附的 FFmpeg DLL（avcodec-62、avutil-60、swscale-9）。
# 在 MSYS2 的 UCRT64 環境執行，需要 gcc、make、nasm、pkgconf、dav1d、libva、vulkan-headers：
#   bash build-ffmpeg-dlls.sh <工作目錄>
# 產物在 <工作目錄>/install。bin/ 的三個 DLL 與 import lib 複製到 moonlight-qt/libs/windows/lib/x64/，
# include/ 的 libavcodec、libavutil、libswscale 複製到 moonlight-qt/libs/windows/include/x64/。
# 換版時同步 docs/third_party/inventory.json 的 win-client-ffmpeg。
set -euo pipefail
FFMPEG_TAG=n8.1.4
FFMPEG_COMMIT=b591b1fc0f69af869a2462963b96ef8aeeb456b6

WORK=${1:?usage: build-ffmpeg-dlls.sh <work dir>}
export MSYSTEM=UCRT64 PATH=/ucrt64/bin:/usr/bin TMP=/tmp TEMP=/tmp TMPDIR=/tmp
mkdir -p "$WORK"; cd "$WORK"; WORK=$(pwd)
if [ ! -d src/.git ]; then
  git init -q src
  git -C src fetch -q --depth 1 https://github.com/FFmpeg/FFmpeg.git "refs/tags/$FFMPEG_TAG:refs/tags/$FFMPEG_TAG"
  git -C src -c core.autocrlf=false checkout -q "$FFMPEG_TAG"
fi
[ "$(git -C src rev-parse HEAD)" = "$FFMPEG_COMMIT" ] || { echo "unexpected FFmpeg commit" >&2; exit 1; }
cd src
hw=""
for c in h264 hevc av1; do for a in vulkan d3d11va d3d11va2 d3d12va dxva2; do hw="$hw,${c}_$a"; done; done
./configure --prefix="$WORK/install" --target-os=mingw32 --arch=x86_64 --cc=gcc --cxx=g++ \
  --enable-shared --disable-static --disable-doc --disable-debug --disable-stripping \
  --enable-runtime-cpudetect --enable-pic --enable-w32threads --pkg-config-flags=--static --extra-libs=-lstdc++ \
  --disable-everything --disable-network --disable-protocols --disable-demuxers --disable-muxers --disable-devices \
  --disable-encoders --disable-bsfs --disable-filters \
  --enable-decoder=h264,hevc,av1,libdav1d --enable-parser=h264,hevc,av1 \
  --enable-bsf=h264_mp4toannexb,hevc_mp4toannexb \
  --enable-vulkan --enable-d3d11va --enable-d3d12va --enable-dxva2 --enable-hwaccel="${hw#,}" \
  --enable-libdav1d --enable-swscale
# windres 在沒有主控台的背景執行時開不了管線，改走暫存檔
make -j"$(nproc)" WINDRES="windres --use-temp-file"
make install
