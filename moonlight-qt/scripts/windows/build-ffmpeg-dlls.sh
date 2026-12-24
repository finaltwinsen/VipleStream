#!/bin/bash
# 重建 Windows client 隨附的 FFmpeg DLL（avcodec-63、avutil-61、swscale-10）。
# 在 MSYS2 的 UCRT64 環境執行，需要 gcc、make、nasm、pkgconf、meson、ninja、vulkan-headers：
#   bash build-ffmpeg-dlls.sh <工作目錄>
# dav1d（AV1 軟體解碼）從原始碼建成靜態庫，編進 avcodec；除了系統 DLL 之外不依賴別的檔案。
# 產物在 <工作目錄>/install。bin/ 的三個 DLL 與 import lib 複製到 moonlight-qt/libs/windows/lib/x64/，
# include/ 的 libavcodec、libavutil、libswscale 複製到 moonlight-qt/libs/windows/include/x64/。
# 換版時同步 docs/third_party/inventory.json 的 win-client-ffmpeg 與 win-client-dav1d；DLL 檔名變了還要改打包清單。
set -euo pipefail
FFMPEG_TAG=n9.1
FFMPEG_COMMIT=74e4393595cf2b5857f0da925c4e0dd74ea306e5
DAV1D_TAG=1.5.5
DAV1D_COMMIT=6c7bee685677fd997a431302be4fea8ea4017606

WORK=${1:?usage: build-ffmpeg-dlls.sh <work dir>}
export MSYSTEM=UCRT64 PATH=/ucrt64/bin:/usr/bin TMP=/tmp TEMP=/tmp TMPDIR=/tmp
mkdir -p "$WORK"; cd "$WORK"; WORK=$(pwd)

fetch() { # <目錄> <網址> <tag> <commit>
  if [ ! -d "$1/.git" ]; then
    git init -q "$1"
    git -C "$1" fetch -q --depth 1 "$2" "refs/tags/$3:refs/tags/$3"
    git -C "$1" -c core.autocrlf=false checkout -q "$3"
  fi
  [ "$(git -C "$1" rev-parse HEAD)" = "$4" ] || { echo "unexpected commit in $1" >&2; exit 1; }
}
fetch dav1d https://code.videolan.org/videolan/dav1d.git "$DAV1D_TAG" "$DAV1D_COMMIT"
fetch src https://github.com/FFmpeg/FFmpeg.git "$FFMPEG_TAG" "$FFMPEG_COMMIT"

rm -rf dav1d-build dav1d-install
meson setup dav1d-build dav1d --prefix="$WORK/dav1d-install" --libdir=lib --buildtype=release \
  --default-library=static -Denable_tools=false -Denable_tests=false
meson install -C dav1d-build
export PKG_CONFIG_PATH="$WORK/dav1d-install/lib/pkgconfig"

cd src
hw=""
for c in h264 hevc av1; do for a in vulkan d3d11va d3d11va2 d3d12va dxva2; do hw="$hw,${c}_$a"; done; done
# configure 的參數會原樣寫進 DLL，所以前綴用固定的假路徑，安裝時才用 DESTDIR 指到工作目錄
./configure --prefix=/ffmpeg --target-os=mingw32 --arch=x86_64 --cc=gcc --cxx=g++ \
  --enable-shared --disable-static --disable-doc --disable-debug --disable-stripping \
  --enable-runtime-cpudetect --enable-pic --enable-w32threads --pkg-config-flags=--static \
  --extra-ldflags=-static-libgcc --extra-libs=-l:libwinpthread.a \
  --disable-everything --disable-autodetect --disable-network --disable-programs \
  --disable-avformat --disable-avfilter --disable-avdevice --disable-swresample \
  --enable-decoder=h264,hevc,av1,libdav1d --enable-parser=h264,hevc,av1 \
  --enable-bsf=h264_mp4toannexb,hevc_mp4toannexb \
  --enable-vulkan --enable-d3d11va --enable-d3d12va --enable-dxva2 --enable-hwaccel="${hw#,}" \
  --enable-libdav1d --enable-swscale
# windres 在沒有主控台的背景執行時開不了管線，改走暫存檔
make -j"$(nproc)" WINDRES="windres --use-temp-file"
make install DESTDIR="$WORK/stage"
rm -rf "$WORK/install"; mv "$WORK/stage/ffmpeg" "$WORK/install"
if grep -laF "$(basename "$WORK")/" "$WORK"/install/bin/*.dll; then echo "local paths leaked into the DLLs" >&2; exit 1; fi
# 只准依賴系統 DLL：多出別的就表示有東西沒有靜態連進去
for f in "$WORK"/install/bin/*.dll; do
  objdump -p "$f" | sed -n 's/.*DLL Name: //p' | grep -iE '^(lib|zlib|av|sw)' | grep -vE '^(avutil|avcodec|swscale)-' \
    && { echo "$f depends on a non-system DLL" >&2; exit 1; } || true
done
