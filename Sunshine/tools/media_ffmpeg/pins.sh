# shellcheck shell=bash
# §MEDIA-XCODE：影片轉檔用的精簡 FFmpeg（viple-ffmpeg）與它的相依，全部以版本＋sha256 鎖定。
# build_viple_ffmpeg.sh 會 source 這個檔。改版本時三個欄位一起改，並同步 docs/third_party/inventory.json 的 media-ffmpeg 等項目。

FFMPEG_VER=9.0.3
FFMPEG_URL="https://ffmpeg.org/releases/ffmpeg-${FFMPEG_VER}.tar.xz"
FFMPEG_SHA256=ca9648b3add91f598ae8fecdddc18d8e58adc210efff22fd14a3ed39664aa7da

# 軟體編碼（沒有 GPU 編碼器時）：SVT-AV1，BSD-3-Clause-Clear＋AOMedia 專利授權
SVTAV1_VER=3.1.2
SVTAV1_URL="https://gitlab.com/AOMediaCodec/SVT-AV1/-/archive/v${SVTAV1_VER}/SVT-AV1-v${SVTAV1_VER}.tar.gz"
SVTAV1_SHA256=d0d73bfea42fdcc1222272bf2b0e2319e9df5574721298090c3d28315586ecb1

# AV1 軟體解碼：dav1d，BSD-2-Clause
DAV1D_VER=1.5.3
DAV1D_URL="https://code.videolan.org/videolan/dav1d/-/archive/${DAV1D_VER}/dav1d-${DAV1D_VER}.tar.gz"
DAV1D_SHA256=cbe212b02faf8c6eed5b6d55ef8a6e363aaab83f15112e960701a9c3df813686

# NVENC／NVDEC 的動態載入標頭（MIT）。12.1 只要求驅動 530 以上，舊一點的顯卡驅動也能用
NVHDR_VER=12.1.14.0
NVHDR_URL="https://github.com/FFmpeg/nv-codec-headers/releases/download/n${NVHDR_VER}/nv-codec-headers-${NVHDR_VER}.tar.gz"
NVHDR_SHA256=62b30ab37e4e9be0d0c5b37b8fee4b094e38e570984d56e1135a6b6c2c164c9f

# AMD AMF 標頭（MIT，只有標頭；執行期載入顯卡驅動附的 amfrt64.dll）。FFmpeg 9.0 要求 1.5.2 以上
AMF_VER=1.5.3
AMF_URL="https://github.com/GPUOpen-LibrariesAndSDKs/AMF/releases/download/v${AMF_VER}/AMF-headers-v${AMF_VER}.tar.gz"
AMF_SHA256=0f521ad98041f8001147cded4a660127f18b1c27a801a5cd691bda1fa48381be

# Intel QSV 的 oneVPL dispatcher（MIT，只在 Windows 建；Linux 的 Intel／AMD 走 VAAPI）
LIBVPL_VER=2.16.0
LIBVPL_URL="https://github.com/intel/libvpl/archive/refs/tags/v${LIBVPL_VER}.tar.gz"
LIBVPL_SHA256=d60931937426130ddad9f1975c010543f0da99e67edb1c6070656b7947f633b6
