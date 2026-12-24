#!/usr/bin/env bash
# §MEDIA-XCODE：建置影片轉檔用的精簡 FFmpeg（viple-ffmpeg），server 以獨立子行程呼叫，不連結進 server。
#
# 授權：只用 LGPL 的設定（不加 --enable-gpl／--enable-nonfree／--enable-version3），相依都是 BSD／MIT。
# 建完會檢查 configure 回報的授權是 "LGPL version 2.1 or later"，不是就失敗。
#
# 用法：
#   bash build_viple_ffmpeg.sh --out <輸出資料夾> [--work <工作資料夾>] [--jobs N] [--dl <下載快取>]
#
# 平台：
#   - Windows：MSYS2 UCRT64 殼層（MSYSTEM=UCRT64），需要套件
#       mingw-w64-ucrt-x86_64-{gcc,nasm,pkgconf,cmake,meson,ninja} make diffutils tar xz curl
#     輸出完全靜態的 viple-ffmpeg.exe（不依賴 MinGW 的 DLL）。
#   - Linux：Ubuntu 26.04 容器（release 用的同一種環境），需要套件
#       build-essential nasm pkg-config cmake meson ninja-build libva-dev curl xz-utils
#     相依靜態連結；glibc 與 libva（VAAPI）用系統的動態函式庫。
#
# 輸出（--out）：viple-ffmpeg[.exe]、LICENSE.txt（FFmpeg 的 LGPL-2.1 全文＋各相依的授權）、SOURCE.txt（原始碼位置、
# sha256、configure 參數）、build.json。同一組 pins 與腳本已經建過（build.json 的 key 一樣）就直接結束。
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=pins.sh
source "$here/pins.sh"

OUT=""
WORK=""
JOBS=4
DL=""
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT="$2"; shift 2 ;;
    --work) WORK="$2"; shift 2 ;;
    --jobs) JOBS="$2"; shift 2 ;;
    --dl) DL="$2"; shift 2 ;;
    -h|--help) sed -n '2,20p' "$0"; exit 0 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done
[ -n "$OUT" ] || { echo "--out is required" >&2; exit 2; }
WORK="${WORK:-$OUT/../viple-ffmpeg-work}"
DL="${DL:-$WORK/dl}"
mkdir -p "$OUT" "$WORK" "$DL"
OUT="$(cd "$OUT" && pwd)"
WORK="$(cd "$WORK" && pwd)"
DL="$(cd "$DL" && pwd)"

case "${MSYSTEM:-}" in
  UCRT64|MINGW64|CLANG64) TARGET=windows; EXE=viple-ffmpeg.exe ;;
  "") [ "$(uname -s)" = Linux ] || { echo "unsupported host (need MSYS2 UCRT64 or Linux)" >&2; exit 2; }
      TARGET=linux; EXE=viple-ffmpeg ;;
  *) echo "unsupported MSYSTEM=$MSYSTEM (use UCRT64)" >&2; exit 2 ;;
esac

# 建置 key：pins＋這支腳本的內容。一樣就不重建（release 建置每次都會呼叫）
key="$(cat "$here/pins.sh" "$0" | sha256sum | cut -c1-16)-$TARGET"
if [ -f "$OUT/build.json" ] && grep -q "\"key\": \"$key\"" "$OUT/build.json" && [ -x "$OUT/$EXE" ]; then
  echo "[viple-ffmpeg] up to date ($key)"
  exit 0
fi

PREFIX="$WORK/prefix-$TARGET"
SRC="$WORK/src"
rm -rf "$PREFIX" "$SRC"
mkdir -p "$PREFIX/include" "$PREFIX/lib/pkgconfig" "$SRC"
export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig:$PREFIX/lib64/pkgconfig:$PREFIX/lib/x86_64-linux-gnu/pkgconfig"

fetch() {  # fetch <url> <sha256> <檔名>
  local url=$1 sum=$2 name=$3
  if [ -f "$DL/$name" ] && echo "$sum  $DL/$name" | sha256sum -c --status; then
    return 0
  fi
  rm -f "$DL/$name.part"
  curl -sSfL --retry 3 -o "$DL/$name.part" "$url"
  echo "$sum  $DL/$name.part" | sha256sum -c --status || { echo "sha256 mismatch: $name" >&2; rm -f "$DL/$name.part"; exit 1; }
  mv "$DL/$name.part" "$DL/$name"
}

unpack() {  # unpack <檔名> <目的資料夾>：解開並去掉最上層資料夾
  mkdir -p "$2"
  tar -xf "$DL/$1" -C "$2" --strip-components=1
}

fetch "$FFMPEG_URL" "$FFMPEG_SHA256" "ffmpeg-$FFMPEG_VER.tar.xz"
fetch "$SVTAV1_URL" "$SVTAV1_SHA256" "SVT-AV1-v$SVTAV1_VER.tar.gz"
fetch "$DAV1D_URL" "$DAV1D_SHA256" "dav1d-$DAV1D_VER.tar.gz"
fetch "$NVHDR_URL" "$NVHDR_SHA256" "nv-codec-headers-$NVHDR_VER.tar.gz"
fetch "$AMF_URL" "$AMF_SHA256" "AMF-headers-v$AMF_VER.tar.gz"
if [ "$TARGET" = windows ]; then
  fetch "$LIBVPL_URL" "$LIBVPL_SHA256" "libvpl-$LIBVPL_VER.tar.gz"
fi

cmake_static() {  # cmake_static <原始碼> <建置資料夾> [額外參數…]
  local s=$1 b=$2
  shift 2
  cmake -S "$s" -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PREFIX" \
    -DCMAKE_INSTALL_LIBDIR=lib -DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON "$@"
  cmake --build "$b" -j "$JOBS"
  cmake --install "$b"
}

echo "[viple-ffmpeg] nv-codec-headers $NVHDR_VER"
unpack "nv-codec-headers-$NVHDR_VER.tar.gz" "$SRC/nvhdr"
make -C "$SRC/nvhdr" PREFIX="$PREFIX" install >/dev/null

echo "[viple-ffmpeg] AMF headers $AMF_VER"
unpack "AMF-headers-v$AMF_VER.tar.gz" "$SRC/amf"
cp -r "$SRC/amf/AMF" "$PREFIX/include/AMF"

echo "[viple-ffmpeg] dav1d $DAV1D_VER"
unpack "dav1d-$DAV1D_VER.tar.gz" "$SRC/dav1d"
meson setup "$SRC/dav1d/build" "$SRC/dav1d" --prefix="$PREFIX" --libdir=lib --buildtype=release \
  --default-library=static -Denable_tools=false -Denable_tests=false >/dev/null
ninja -C "$SRC/dav1d/build" -j "$JOBS" install >/dev/null

echo "[viple-ffmpeg] SVT-AV1 $SVTAV1_VER"
unpack "SVT-AV1-v$SVTAV1_VER.tar.gz" "$SRC/svtav1"
cmake_static "$SRC/svtav1" "$SRC/svtav1/build" -DBUILD_APPS=OFF -DBUILD_TESTING=OFF >/dev/null

hw_flags=()
if [ "$TARGET" = windows ]; then
  echo "[viple-ffmpeg] libvpl $LIBVPL_VER"
  unpack "libvpl-$LIBVPL_VER.tar.gz" "$SRC/libvpl"
  cmake_static "$SRC/libvpl" "$SRC/libvpl/build" -DBUILD_TESTS=OFF -DBUILD_EXAMPLES=OFF -DINSTALL_EXAMPLES=OFF \
    -DBUILD_EXPERIMENTAL=OFF >/dev/null
  hw_flags+=(--enable-w32threads --enable-d3d11va --enable-dxva2 --enable-libvpl --enable-amf
    --enable-ffnvcodec --enable-nvenc --enable-nvdec)
  hwaccels="h264_d3d11va,h264_d3d11va2,hevc_d3d11va,hevc_d3d11va2,vp9_d3d11va,vp9_d3d11va2,av1_d3d11va,av1_d3d11va2,mpeg2_d3d11va,mpeg2_d3d11va2,vc1_d3d11va,vc1_d3d11va2,wmv3_d3d11va,wmv3_d3d11va2"
  hwaccels+=",h264_dxva2,hevc_dxva2,vp9_dxva2,av1_dxva2,mpeg2_dxva2,vc1_dxva2,wmv3_dxva2"
  vencoders="h264_nvenc,hevc_nvenc,av1_nvenc,h264_qsv,hevc_qsv,av1_qsv,h264_amf,hevc_amf,av1_amf"
  extra_ld="-static -static-libgcc"
  # libvpl 是 C++ 寫的靜態庫，它的 .pc 沒列 libstdc++；不補的話 configure 的 libvpl 檢查連結失敗（「libvpl >= 2.6 not found」）
  extra_libs="-lstdc++"
else
  hw_flags+=(--enable-pthreads --enable-vaapi --enable-amf --enable-ffnvcodec --enable-nvenc --enable-nvdec)
  hwaccels="h264_vaapi,hevc_vaapi,vp9_vaapi,av1_vaapi,mpeg2_vaapi,vc1_vaapi,wmv3_vaapi,vp8_vaapi"
  vencoders="h264_nvenc,hevc_nvenc,av1_nvenc,h264_vaapi,hevc_vaapi,av1_vaapi,h264_amf,hevc_amf,av1_amf"
  extra_ld="-static-libgcc"
  extra_libs=""
fi
hwaccels+=",h264_nvdec,hevc_nvdec,vp9_nvdec,av1_nvdec,mpeg2_nvdec,vc1_nvdec,wmv3_nvdec,vp8_nvdec"

# 只開影片模式會遇到的格式。不開會去開別的檔案或網址的 demuxer（hls、concat、dash、image2…）與網路協定：
# server 用分享資料夾的路徑檢查擋住了一般路徑，這些 demuxer 會從檔案內容再去開別的路徑，等於繞過檢查。
# mpegvideo：mpegps／mpegts demuxer、mpeg1video／mpeg2video decoder 與 mpegvideo parser 原本就有；補上 raw
# MPEG-1／2 video 的 mpegvideo demuxer（.mpg／.vob 等）與合併的 mpegvideo decoder。兩個都是 FFmpeg 內建、
# LGPL-2.1-or-later，沒有新增外部相依或授權；只多這兩個元件的二進位碼（未建置未量測大小）。
demuxers="mov,matroska,avi,mpegts,mpegps,mpegvideo,flv,asf,ogg"
vdecoders="h264,hevc,av1,libdav1d,vp8,vp9,mpegvideo,mpeg1video,mpeg2video,mpeg4,h263,flv,msmpeg4v1,msmpeg4v2,msmpeg4v3,wmv1,wmv2,wmv3,vc1,theora"
adecoders="aac,aac_latm,ac3,eac3,mp3,mp3float,mp2,mp2float,opus,vorbis,flac,alac,dca,truehd,mlp,wmav1,wmav2,wmapro,pcm_s16le,pcm_s16be,pcm_s24le,pcm_s32le,pcm_f32le,pcm_u8,pcm_dvd,pcm_bluray"
sdecoders="movtext,subrip,srt,ass,ssa,webvtt"
# lavfi 的輸出是 wrapped_avframe，要有這個「解碼器」才能接到編碼器
odecoders="wrapped_avframe"
parsers="h264,hevc,av1,vp8,vp9,mpeg4video,mpegvideo,vc1,h263,aac,aac_latm,ac3,mpegaudio,opus,vorbis,flac,dca,mlp"
bsfs="h264_mp4toannexb,hevc_mp4toannexb,extract_extradata,av1_frame_merge,av1_frame_split,vp9_superframe,vp9_superframe_split,aac_adtstoasc,null"
# color／testsrc2／sine＋lavfi：能力探測與測試用的測試畫面；hwupload／format：VAAPI 編碼要先把畫面上傳到 GPU
filters="scale,format,null,anull,aresample,aformat,hwupload,hwdownload,setpts,asetpts,color,testsrc2,sine"

echo "[viple-ffmpeg] FFmpeg $FFMPEG_VER ($TARGET)"
unpack "ffmpeg-$FFMPEG_VER.tar.xz" "$SRC/ffmpeg"
configure_args=(
  --prefix="$PREFIX" --pkg-config-flags=--static
  --disable-everything --disable-autodetect --disable-doc --disable-debug --disable-network
  --disable-ffplay --disable-ffprobe --disable-shared --enable-static
  --enable-libdav1d --enable-libsvtav1
  "${hw_flags[@]}"
  --enable-protocol=file,pipe
  --enable-indev=lavfi
  --enable-demuxer="$demuxers"
  --enable-muxer=matroska,null
  --enable-decoder="$vdecoders,$adecoders,$sdecoders,$odecoders"
  --enable-encoder="aac,subrip,libsvtav1,$vencoders"
  --enable-hwaccel="$hwaccels"
  --enable-parser="$parsers"
  --enable-bsf="$bsfs"
  --enable-filter="$filters"
  --extra-cflags="-I$PREFIX/include"
  --extra-ldflags="-L$PREFIX/lib $extra_ld"
)
[ -n "$extra_libs" ] && configure_args+=(--extra-libs="$extra_libs")
(
  cd "$SRC/ffmpeg"
  ./configure "${configure_args[@]}" > "$WORK/configure.log" 2>&1 || { tail -40 "$WORK/configure.log"; tail -60 ffbuild/config.log; exit 1; }
  grep -q '^License: LGPL version 2.1 or later' "$WORK/configure.log" || { echo "license is not LGPL 2.1+:"; grep '^License' "$WORK/configure.log"; exit 1; }
  # windres 在沒有主控台的背景執行時開不了管線，改走暫存檔（Linux 用不到這個變數）
  make -j "$JOBS" WINDRES="windres --use-temp-file" "ffmpeg$([ "$TARGET" = windows ] && echo .exe)" > "$WORK/make.log" 2>&1 || { tail -60 "$WORK/make.log"; exit 1; }
)
src_exe="$SRC/ffmpeg/ffmpeg"
[ "$TARGET" = windows ] && src_exe="$src_exe.exe"
cp "$src_exe" "$OUT/$EXE"
strip "$OUT/$EXE"

# 授權與原始碼說明
{
  echo "viple-ffmpeg — a reduced build of FFmpeg $FFMPEG_VER used by VipleStream Server to transcode shared videos."
  echo "FFmpeg is licensed under the GNU Lesser General Public License version 2.1 or later (full text below)."
  echo "This build does not enable any GPL or non-free component. See SOURCE.txt for the exact sources and build options."
  echo
  echo "================================================================ FFmpeg: LICENSE.md"
  cat "$SRC/ffmpeg/LICENSE.md"
  echo
  echo "================================================================ FFmpeg: COPYING.LGPLv2.1"
  cat "$SRC/ffmpeg/COPYING.LGPLv2.1"
  echo
  echo "================================================================ dav1d $DAV1D_VER (BSD-2-Clause)"
  cat "$SRC/dav1d/COPYING"
  echo
  echo "================================================================ SVT-AV1 $SVTAV1_VER (BSD-3-Clause-Clear)"
  cat "$SRC/svtav1/LICENSE.md"
  echo
  echo "================================================================ SVT-AV1 $SVTAV1_VER: Alliance for Open Media Patent License 1.0"
  cat "$SRC/svtav1/PATENTS.md"
  echo
  echo "================================================================ nv-codec-headers $NVHDR_VER (MIT)"
  sed -n '1,/\*\//p' "$SRC/nvhdr/include/ffnvcodec/nvEncodeAPI.h"
  echo
  echo "================================================================ AMF headers $AMF_VER (MIT)"
  sed -n '1,/\*\//p' "$SRC/amf/AMF/core/Factory.h"
  if [ "$TARGET" = windows ]; then
    echo
    echo "================================================================ libvpl $LIBVPL_VER (MIT)"
    cat "$SRC/libvpl/LICENSE"
  fi
} > "$OUT/LICENSE.txt"

{
  echo "Corresponding source for viple-ffmpeg ($TARGET)"
  echo
  echo "The binary was built from these unmodified upstream release archives (verified by SHA-256):"
  echo "  FFmpeg $FFMPEG_VER        $FFMPEG_URL"
  echo "      sha256 $FFMPEG_SHA256"
  echo "  SVT-AV1 $SVTAV1_VER        $SVTAV1_URL"
  echo "      sha256 $SVTAV1_SHA256"
  echo "  dav1d $DAV1D_VER          $DAV1D_URL"
  echo "      sha256 $DAV1D_SHA256"
  echo "  nv-codec-headers $NVHDR_VER $NVHDR_URL"
  echo "      sha256 $NVHDR_SHA256"
  echo "  AMF headers $AMF_VER     $AMF_URL"
  echo "      sha256 $AMF_SHA256"
  if [ "$TARGET" = windows ]; then
    echo "  libvpl $LIBVPL_VER        $LIBVPL_URL"
    echo "      sha256 $LIBVPL_SHA256"
  fi
  echo
  echo "Build script: Sunshine/tools/media_ffmpeg/build_viple_ffmpeg.sh and pins.sh in"
  echo "  https://github.com/finaltwinsen/VipleStream"
  echo "You can rebuild and replace viple-ffmpeg with your own build of FFmpeg; the server only runs it as a separate program."
  echo
  echo "FFmpeg configure options:"
  printf '  %s\n' "${configure_args[@]}" | sed "s|$PREFIX|<prefix>|g"
} > "$OUT/SOURCE.txt"

size=$(stat -c %s "$OUT/$EXE" 2>/dev/null || wc -c < "$OUT/$EXE")
cat > "$OUT/build.json" <<EOF
{
  "key": "$key",
  "target": "$TARGET",
  "ffmpeg": "$FFMPEG_VER",
  "svtav1": "$SVTAV1_VER",
  "dav1d": "$DAV1D_VER",
  "nv_codec_headers": "$NVHDR_VER",
  "amf_headers": "$AMF_VER",
  "libvpl": "$([ "$TARGET" = windows ] && echo "$LIBVPL_VER" || echo none)",
  "size": $size
}
EOF
echo "[viple-ffmpeg] done: $OUT/$EXE ($size bytes)"
