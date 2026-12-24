#!/usr/bin/env bash
# VipleStream § LINUX-PORTABLE — 在 Ubuntu 22.04 容器裡從乾淨系統做出可攜 server 包。
#
# 只接受 root，而且 /etc/os-release 必須是 Ubuntu 22.04，避免在桌機上改到 apt 來源。
# 鏡像站是參數，預設仍是官方 archive.ubuntu.com／security.ubuntu.com。
# 使用者看得到的訊息用英文；註解用繁體中文。
#
# 產物（設計 §3）：
#   <build>/stage/viplestream-server/{bin,lib,share,install.sh,VERSION,MANIFEST.sha256}
#   <build>/VipleStream-Server-<版號>-linux-x64.tar.zst
#   同名 .sha256

set -euo pipefail

# 失敗時也留下同一行哨兵，外面的監看才知道是停了而不是還在編。
trap 'status=$?; if [[ $status -ne 0 ]]; then printf "BUILD_PORTABLE_DONE rc=%s\n" "$status" >&2; fi' EXIT

UBUNTU_MIRROR="http://archive.ubuntu.com/ubuntu"
UBUNTU_SECURITY_MIRROR="http://security.ubuntu.com/ubuntu"
JOBS=4
CPU_LIST=""
DEPS_PREFIX="/opt/viple-deps"
BOOST_SRC=""
SKIP_DEPS=0
SKIP_CURL=0

CURL_VERSION="8.11.1"
CURL_SHA256="c7ca7db48b0909743eaef34250da02c19bc61d4f1dcedd6603f109409536ab56"
NODE_VERSION="22.14.0"
NODE_SHA256="69b09dba5c8dcb05c4e4273a4340db1005abeafe3927efda2bc5b249e80437ec"
LLVM_KEY_FPR="6084F3CF814B57C1CF12EFD515CF4D18AF4F7421"
OPENXR_COMMIT="858912260ca616f4c23f7fb61c89228c353eb124"  # OpenXR-SDK release-1.1.47（跟 release 容器同版）
CMAKE_VERSION="3.30.1"
CMAKE_SHA256="ac31f077ef3378641fa25a3cb980d21b2f083982d3149a8f2eb9154f2b53696b"

SCRIPT_PATH=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
SOURCE=$(CDPATH= cd -- "$SCRIPT_PATH/../.." && pwd)
BUILD_DIR="$SOURCE/build-portable"

die() {
  printf 'error: %s\n' "$*" >&2
  exit 1
}

info() {
  printf '==> %s\n' "$*"
}

usage() {
  cat <<'EOF'
usage: build-portable.sh [options]

Build the portable VipleStream Server archive. Run as root on Ubuntu 22.04
(a clean container). This script rewrites /etc/apt/sources.list.

Options:
  --ubuntu-mirror URL            apt mirror (default: http://archive.ubuntu.com/ubuntu)
  --ubuntu-security-mirror URL   security mirror (default: http://security.ubuntu.com/ubuntu)
  --jobs N                       compile and zstd threads (default: 4)
  --cpu-list LIST                pin compiles with taskset, for example 0-3
  --deps-prefix DIR              prefix for the static curl build (default: /opt/viple-deps)
  --boost-src DIR                use this Boost source tree instead of downloading
  --skip-deps                    do not apt-get install (toolchain must already exist)
  --skip-curl                    keep an existing static curl under --deps-prefix
  -h, --help
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --ubuntu-mirror)
      UBUNTU_MIRROR=${2:?}
      shift 2
      ;;
    --ubuntu-security-mirror)
      UBUNTU_SECURITY_MIRROR=${2:?}
      shift 2
      ;;
    --jobs)
      JOBS=${2:?}
      shift 2
      ;;
    --cpu-list)
      CPU_LIST=${2:?}
      shift 2
      ;;
    --deps-prefix)
      DEPS_PREFIX=${2:?}
      shift 2
      ;;
    --boost-src)
      BOOST_SRC=${2:?}
      shift 2
      ;;
    --skip-deps) SKIP_DEPS=1; shift ;;
    --skip-curl) SKIP_CURL=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *)
      usage >&2
      die "unknown option: $1"
      ;;
  esac
done

[[ "$JOBS" =~ ^[1-9][0-9]*$ ]] || die "--jobs must be a positive integer"
[[ "$(id -u)" -eq 0 ]] || die "run as root inside an Ubuntu 22.04 container"
[[ -f /etc/os-release ]] || die "/etc/os-release is missing"
# shellcheck disable=SC1091
source /etc/os-release
[[ "${ID:-}" == "ubuntu" && "${VERSION_ID:-}" == "22.04" ]] || die "Ubuntu 22.04 required (found ${ID:-unknown} ${VERSION_ID:-unknown})"
[[ -f "$SOURCE/CMakeLists.txt" ]] || die "Sunshine source not found at $SOURCE"

# 建置機的 /usr/local（P0 的動態 curl）不能進這次的連結。
unset LDFLAGS CPPFLAGS LIBRARY_PATH CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH CMAKE_PREFIX_PATH CMAKE_EXE_LINKER_FLAGS PKG_CONFIG_PATH || true
export DEBIAN_FRONTEND=noninteractive
export TZ=UTC
export CMAKE_BUILD_PARALLEL_LEVEL="$JOBS"

run_limited() {
  # nice(1) 是往上加。容器裡的父程序常常已經不是 0，再加 15 會被頂到 19。
  # 這版 util-linux 的 `renice -n` 是設成絕對值，所以只靠它把這棵程序設成 15。
  if [[ -n "$CPU_LIST" ]]; then
    taskset -c "$CPU_LIST" "$@" &
  else
    "$@" &
  fi
  local pid=$!
  renice -n 15 -p "$pid" >/dev/null 2>&1 || true
  if command -v pgrep >/dev/null 2>&1; then
    local kids
    kids=$(pgrep -P "$pid" || true)
    if [[ -n "$kids" ]]; then
      # shellcheck disable=SC2086
      renice -n 15 -p $kids >/dev/null 2>&1 || true
    fi
  fi
  wait "$pid"
}

sha256_file() {
  local file=$1 want=$2 got
  got=$(sha256sum -- "$file" | awk '{print $1}')
  [[ "$got" == "$want" ]] || die "checksum mismatch for $file (got $got)"
}

download() {
  local url=$1 dest=$2
  if [[ -f "$dest" ]]; then
    return 0
  fi
  mkdir -p -- "$(dirname -- "$dest")"
  info "downloading $url"
  if ! curl -fL --retry 3 --retry-delay 2 -o "$dest.partial" -- "$url"; then
    rm -f -- "$dest.partial"
    return 1
  fi
  mv -f -- "$dest.partial" "$dest"
}

write_apt_sources() {
  # 每次都整份覆寫，add-apt-repository 才不會把來源改回連不上的官方站。
  # PPA 自己的檔在 sources.list.d，不受這份影響。
  cat > /etc/apt/sources.list <<EOF
deb ${UBUNTU_MIRROR} jammy main restricted universe multiverse
deb ${UBUNTU_MIRROR} jammy-updates main restricted universe multiverse
deb ${UBUNTU_MIRROR} jammy-backports main restricted universe multiverse
deb ${UBUNTU_SECURITY_MIRROR} jammy-security main restricted universe multiverse
EOF
  info "apt sources use ${UBUNTU_MIRROR}"
}

apt_install() {
  apt-get install -y --no-install-recommends "$@"
}

ensure_toolchain() {
  write_apt_sources
  if [[ "$SKIP_DEPS" -eq 1 ]]; then
    info "skipping apt installs (--skip-deps)"
  else
    apt-get update
    apt_install \
      apt-transport-https \
      autoconf \
      automake \
      build-essential \
      ca-certificates \
      curl \
      file \
      git \
      glslang-tools \
      libcap-dev \
      libdrm-dev \
      libevdev-dev \
      libgbm-dev \
      libglib2.0-dev \
      libminiupnpc-dev \
      libnghttp2-dev \
      libnuma-dev \
      libopus-dev \
      libpipewire-0.3-dev \
      libpulse-dev \
      libssl-dev \
      libsystemd-dev \
      libtool \
      meson \
      nasm \
      libudev-dev \
      libva-dev \
      libvulkan-dev \
      libwayland-dev \
      libx11-dev \
      libxcb-shm0-dev \
      libxcb-xfixes0-dev \
      libxcb1-dev \
      libxfixes-dev \
      libxrandr-dev \
      libxtst-dev \
      ninja-build \
      pkg-config \
      python3 \
      python3-jinja2 \
      python3-setuptools \
      wget \
      xz-utils \
      zlib1g-dev \
      zstd
    if ! command -v gcc-14 >/dev/null 2>&1 || ! command -v g++-14 >/dev/null 2>&1; then
      info "installing gcc-14 from ubuntu-toolchain-r/test"
      # 乾淨的 22.04 映像沒有 gpg-agent，add-apt-repository 會在匯入 PPA 金鑰時失敗
      apt_install gpg-agent software-properties-common
      add-apt-repository -y ppa:ubuntu-toolchain-r/test
      write_apt_sources
      apt-get update
      apt_install gcc-14 g++-14
    fi
  fi
  if [[ "$SKIP_DEPS" -eq 0 ]] && ! command -v clang-18 >/dev/null 2>&1; then
    # VR 的 NVIDIA 轉換程式（PTX 7.8）要 LLVM 16 以上，22.04 自己只到 15。金鑰先核對指紋再用。
    info "installing clang-18 from apt.llvm.org"
    curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key -o /tmp/llvm.asc
    [[ "$(gpg --show-keys --with-colons /tmp/llvm.asc | awk -F: '/^fpr/ {print $10; exit}')" == "$LLVM_KEY_FPR" ]] || die "unexpected apt.llvm.org key"
    gpg --dearmor < /tmp/llvm.asc > /usr/share/keyrings/llvm.gpg
    echo "deb [signed-by=/usr/share/keyrings/llvm.gpg] https://apt.llvm.org/jammy/ llvm-toolchain-jammy-18 main" > /etc/apt/sources.list.d/llvm.list
    apt-get update
    apt_install clang-18
  fi
  command -v gcc-14 >/dev/null 2>&1 || die "gcc-14 is not installed"
  command -v g++-14 >/dev/null 2>&1 || die "g++-14 is not installed"
  command -v ninja >/dev/null 2>&1 || die "ninja is not installed"
  command -v pkg-config >/dev/null 2>&1 || die "pkg-config is not installed"
  export CC=gcc-14
  export CXX=g++-14
}

cmake_version_ok() {
  local current
  command -v cmake >/dev/null 2>&1 || return 1
  current=$(cmake --version | awk 'NR==1 {print $3}')
  dpkg --compare-versions "$current" ge "$CMAKE_VERSION"
}

ensure_cmake() {
  if cmake_version_ok; then
    info "cmake $(cmake --version | awk 'NR==1 {print $3}')"
    return 0
  fi
  local tarball="/tmp/cmake-${CMAKE_VERSION}-linux-x86_64.tar.gz"
  local dest="/opt/cmake-${CMAKE_VERSION}"
  download "https://github.com/Kitware/CMake/releases/download/v${CMAKE_VERSION}/cmake-${CMAKE_VERSION}-linux-x86_64.tar.gz" "$tarball"
  sha256_file "$tarball" "$CMAKE_SHA256"
  rm -rf -- "$dest"
  mkdir -p -- "$dest"
  tar -C "$dest" --strip-components=1 -xzf "$tarball"
  ln -sfn "$dest" /opt/cmake
  export PATH="/opt/cmake/bin:${PATH}"
  hash -r
  cmake_version_ok || die "cmake ${CMAKE_VERSION} install failed"
  info "installed cmake ${CMAKE_VERSION} to ${dest}"
}

ensure_node() {
  local dest="/opt/node-v${NODE_VERSION}-linux-x64"
  local tarball="/tmp/node-v${NODE_VERSION}-linux-x64.tar.xz"
  if [[ ! -x "$dest/bin/node" ]]; then
    download "https://nodejs.org/dist/v${NODE_VERSION}/node-v${NODE_VERSION}-linux-x64.tar.xz" "$tarball"
    sha256_file "$tarball" "$NODE_SHA256"
    rm -rf -- "$dest"
    mkdir -p -- /opt
    tar -C /opt -xJf "$tarball"
  fi
  ln -sfn "$dest" /opt/viple-node
  export PATH="/opt/viple-node/bin:${PATH}"
  hash -r
  local got
  got=$("$dest/bin/node" --version)
  [[ "$got" == "v${NODE_VERSION}" ]] || die "node version is $got"
  command -v npm >/dev/null 2>&1 || die "npm is missing from the node ${NODE_VERSION} tarball"
  info "node ${got}"
}

curl_static_libs_ok() {
  local libs
  [[ -f "${DEPS_PREFIX}/lib/libcurl.a" ]] || return 1
  [[ -f "${DEPS_PREFIX}/lib/pkgconfig/libcurl.pc" ]] || return 1
  libs=$(PKG_CONFIG_PATH="${DEPS_PREFIX}/lib/pkgconfig" pkg-config --static --libs libcurl)
  [[ "$libs" == *curl* ]] || return 1
  [[ "$libs" == *nghttp2* ]] || return 1
  [[ "$libs" == *ssl* ]] || return 1
  [[ "$libs" == *z* ]] || return 1
  [[ "$libs" != *brotli* && "$libs" != *idn2* && "$libs" != *psl* && "$libs" != *zstd* && "$libs" != *unistring* ]] || return 1
  [[ "$libs" != */usr/local/lib* && "$libs" != *ORIGIN* ]] || return 1
  printf '%s\n' "$libs"
}

build_static_curl() {
  local libs src_root tarball src static_libs
  export PKG_CONFIG_PATH="/usr/lib/x86_64-linux-gnu/pkgconfig"
  if [[ "$SKIP_CURL" -eq 1 ]]; then
    curl_static_libs_ok >/dev/null || die "--skip-curl set, but ${DEPS_PREFIX} has no usable static curl"
    info "keeping static curl at ${DEPS_PREFIX}"
    return 0
  fi
  if libs=$(curl_static_libs_ok); then
    info "static curl already usable: ${libs}"
    return 0
  fi

  src_root="${DEPS_PREFIX}/src"
  tarball="${src_root}/curl-${CURL_VERSION}.tar.xz"
  src="${src_root}/curl-${CURL_VERSION}"
  mkdir -p -- "$src_root"
  # 建置容器若已有驗過的 tarball（例如 P0 留下的），雜湊相符就不用再抓。
  if [[ ! -f "$tarball" && -f "/root/curl-${CURL_VERSION}.tar.xz" ]]; then
    cp -a -- "/root/curl-${CURL_VERSION}.tar.xz" "$tarball"
  fi
  if [[ ! -f "$tarball" ]]; then
    download "https://curl.se/download/curl-${CURL_VERSION}.tar.xz" "$tarball" \
      || download "https://github.com/curl/curl/releases/download/curl-8_11_1/curl-${CURL_VERSION}.tar.xz" "$tarball" \
      || die "cannot download curl ${CURL_VERSION}"
  fi
  sha256_file "$tarball" "$CURL_SHA256"
  rm -rf -- "$src"
  tar -C "$src_root" -xJf "$tarball"
  [[ -d "$src" ]] || die "curl source directory missing after extract"

  # 這些旗標對 curl 8.11.1 的 configure --help 對過。--disable-shared 是
  # --enable-shared 的反義，help 不一定印出字面，所以這裡直接傳，不靠字串比對。
  info "configuring static curl ${CURL_VERSION}"
  (
    cd "$src"
    CC=gcc-14 CXX=g++-14 PKG_CONFIG_PATH="/usr/lib/x86_64-linux-gnu/pkgconfig" \
      ./configure \
        --prefix="${DEPS_PREFIX}" \
        --disable-shared \
        --enable-static \
        --with-openssl \
        --with-nghttp2 \
        --with-zlib \
        --without-brotli \
        --without-zstd \
        --without-libidn2 \
        --without-libpsl \
        --without-librtmp \
        --without-libssh2 \
        --without-libssh \
        --without-gssapi \
        --without-ngtcp2 \
        --without-nghttp3 \
        --disable-ldap \
        --disable-ldaps \
        --disable-manual \
        --with-ca-bundle=/etc/ssl/certs/ca-certificates.crt
  )
  # config.status 產生的 curl-config 有時沒有執行位元，用 sh 叫就不必 chmod。
  static_libs=$(cd "$src" && sh ./curl-config --static-libs)
  info "curl-config --static-libs: ${static_libs}"
  [[ "$static_libs" != *brotli* && "$static_libs" != *idn2* && "$static_libs" != *psl* && "$static_libs" != *zstd* && "$static_libs" != *unistring* ]] \
    || die "static curl still pulls brotli, idn2, psl, zstd, or unistring"
  [[ "$static_libs" == *nghttp2* && "$static_libs" == *ssl* ]] || die "static curl is missing nghttp2 or openssl"

  info "building static curl"
  run_limited make -C "$src" -j"$JOBS"
  make -C "$src" install
  libs=$(curl_static_libs_ok) || die "installed curl failed the static library check"
  info "installed static curl: ${libs}"
}

# 影片轉檔用的 viple-ffmpeg；cmake 從 <build>/media_ffmpeg 裝進包裡
build_media_ffmpeg() {
  info "building viple-ffmpeg"
  # 整個用系統的 gcc：外面的 CC=gcc-14 只有一部分相依會吃到，跟 FFmpeg 的 gcc 混用時 LTO 物件連不起來
  run_limited env -u CC -u CXX bash "$SOURCE/tools/media_ffmpeg/build_viple_ffmpeg.sh" --out "$BUILD_DIR/media_ffmpeg" --work /root/media_ffmpeg_cache --jobs "$JOBS"
}

# VR 元件要的新標頭：Vulkan 用 build-deps 子模組那份，OpenXR 照固定的 commit 抓
prepare_vr_headers() {
  local xr="${DEPS_PREFIX}/openxr-sdk"
  export VIPLE_VULKAN_HEADERS="$SOURCE/third-party/build-deps/third-party/FFmpeg/Vulkan-Headers"
  export VIPLE_OPENXR_HEADERS="$xr/include"
  [[ -f "$VIPLE_VULKAN_HEADERS/registry/vk.xml" ]] || die "build-deps submodule is missing Vulkan-Headers"
  if [[ "$(git -C "$xr" rev-parse HEAD 2>/dev/null || true)" != "$OPENXR_COMMIT" ]]; then
    rm -rf -- "$xr"
    git init -q "$xr"
    git -C "$xr" fetch -q --depth 1 https://github.com/KhronosGroup/OpenXR-SDK.git "$OPENXR_COMMIT"
    git -C "$xr" checkout -q --detach FETCH_HEAD
  fi
  [[ -f "$VIPLE_OPENXR_HEADERS/openxr/openxr.h" ]] || die "OpenXR headers are missing"
}

configure_and_build() {
  local stage="${BUILD_DIR}/stage/viplestream-server"
  mkdir -p -- "$BUILD_DIR"
  export PATH="/opt/viple-node/bin:${PATH}"
  if [[ -x /opt/cmake/bin/cmake ]]; then
    export PATH="/opt/cmake/bin:${PATH}"
  fi
  hash -r
  # 只有靜態 curl 的 pkgconfig 排在最前面。不要把 /usr/local/lib/pkgconfig 加進來。
  export PKG_CONFIG_PATH="${DEPS_PREFIX}/lib/pkgconfig:/usr/lib/x86_64-linux-gnu/pkgconfig"
  export CC=gcc-14
  export CXX=g++-14
  export CMAKE_BUILD_PARALLEL_LEVEL="$JOBS"

  local cmake_args=(
    -S "$SOURCE"
    -B "$BUILD_DIR"
    -G Ninja
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_C_COMPILER=gcc-14
    -DCMAKE_CXX_COMPILER=g++-14
    -DCMAKE_C_FLAGS=-march=x86-64
    -DCMAKE_CXX_FLAGS=-march=x86-64
    -DSUNSHINE_BUILD_PORTABLE=ON
    -DSUNSHINE_ENABLE_CUDA=OFF
    -DVIPLE_VR_CLANG=/usr/bin/clang-18
    -DVIPLE_VR_OPENXR_INC="$VIPLE_OPENXR_HEADERS"
    -DVIPLE_VR_VKXML="$VIPLE_VULKAN_HEADERS/registry/vk.xml"
    -DBUILD_TESTS=OFF
    -DBUILD_DOCS=OFF
    -DCMAKE_SKIP_RPATH=ON
    -DCMAKE_INSTALL_PREFIX="$stage"
    -DCMAKE_INSTALL_BINDIR=bin
  )
  if [[ -n "$BOOST_SRC" ]]; then
    [[ -f "$BOOST_SRC/CMakeLists.txt" ]] || die "--boost-src is not a Boost source tree: $BOOST_SRC"
    cmake_args+=("-DFETCHCONTENT_SOURCE_DIR_BOOST=${BOOST_SRC}")
  fi

  info "configuring portable build in ${BUILD_DIR}"
  run_limited cmake "${cmake_args[@]}"

  if ! grep -q 'BOOST_LOCALE_ENABLE_ICU:BOOL=OFF' "$BUILD_DIR/CMakeCache.txt"; then
    die "BOOST_LOCALE_ENABLE_ICU is not OFF in ${BUILD_DIR}/CMakeCache.txt"
  fi

  info "compiling (jobs=${JOBS}${CPU_LIST:+ cpu=${CPU_LIST}})"
  run_limited ninja -C "$BUILD_DIR" -j"$JOBS"

  info "installing into ${stage}"
  rm -rf -- "$stage"
  cmake --install "$BUILD_DIR"
  [[ -f "$stage/bin/viplestream-server" ]] || die "installed binary is missing"
  # 少了工具時 cmake 只警告、照樣裝完：這裡擋下來，不要默默出一個沒有 VR 或不能轉檔的包
  local part
  for part in libviple_openxr.so libVkLayer_viple_dualgpu.so vr_bgra_to_nv12.ptx viple-ffmpeg; do
    [[ -n "$(find "$stage" -name "$part" -type f -print -quit)" ]] || die "$part is missing from the package"
  done
  [[ -f "$stage/install.sh" ]] || die "install.sh was not installed (packaging/linux/portable/install.sh)"
  [[ -f "$stage/layout-common.sh" ]] || die "layout-common.sh was not installed"
  mkdir -p -- "$stage/lib"
  flatten_symlinks "$stage"
  strip --strip-unneeded -- "$stage/bin/viplestream-server"
  # CMake 的 VERSION 屬性會另外裝出未 strip 的 viplestream-server-<版號>。
  # 設計 §3 的 bin/ 只要 viplestream-server 這一個執行檔。
  find "$stage/bin" -maxdepth 1 -type f -name 'viplestream-server-*' -delete

  local locale_a
  locale_a=$(find "$BUILD_DIR/_deps" -name 'libboost_locale.a' -type f -print | head -n 1)
  [[ -n "$locale_a" ]] || die "libboost_locale.a was not produced"
  if nm -A -- "$locale_a" | grep -E -q 'icu_'; then
    die "libboost_locale.a still references ICU ($locale_a)"
  fi
  info "libboost_locale.a has no icu_ symbols ($locale_a)"

  local checker="$SOURCE/scripts/linux/check-portable-deps.sh"
  [[ -f "$checker" ]] || die "missing $checker"
  bash "$checker" "$stage/bin/viplestream-server"

  write_version_file "$stage"
  write_manifest "$stage"
  verify_manifest_now "$stage"
  pack_archive "$stage"
}

flatten_symlinks() {
  local stage=$1 pass link target
  for pass in 1 2 3 4 5; do
    local found=0
    while IFS= read -r link; do
      [[ -n "$link" ]] || continue
      found=1
      target=$(readlink -f -- "$link") || die "dangling symlink: $link"
      [[ -e "$target" ]] || die "dangling symlink: $link"
      rm -- "$link"
      cp -a -- "$target" "$link" || die "cannot copy $target over former symlink $link"
    done < <(find "$stage" -type l -print)
    [[ "$found" -eq 0 ]] && return 0
  done
  die "symlinks remain under $stage"
}

write_version_file() {
  local stage=$1 ver build_id
  ver=$(sed -n 's/^CMAKE_PROJECT_VERSION:STATIC=//p' "$BUILD_DIR/CMakeCache.txt" | head -n 1)
  [[ "$ver" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || die "cannot read project version from CMakeCache (got '${ver:-}')"
  build_id=""
  if command -v git >/dev/null 2>&1 && git -C "$SOURCE" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    build_id=$(git -C "$SOURCE" rev-parse --short=12 HEAD 2>/dev/null || true)
  fi
  if [[ -n "$build_id" ]]; then
    printf '%s %s\n' "$ver" "$build_id" > "$stage/VERSION"
  else
    printf '%s\n' "$ver" > "$stage/VERSION"
  fi
  info "VERSION $(cat "$stage/VERSION")"
}

write_manifest() {
  local stage=$1 list rel
  list="${BUILD_DIR}/manifest-files.txt"
  (cd "$stage" && find . -type f ! -name MANIFEST.sha256 -printf '%P\n') | LC_ALL=C sort > "$list"
  : > "$stage/MANIFEST.sha256"
  while IFS= read -r rel || [[ -n "$rel" ]]; do
    [[ -n "$rel" ]] || continue
    (cd "$stage" && sha256sum -- "$rel") >> "$stage/MANIFEST.sha256"
  done < "$list"
  # install.sh 拒絕清單以外的檔案，也拒絕任何符號連結。
  if find "$stage" -type l -print | grep -q .; then
    die "package tree still contains symlinks"
  fi
}

verify_manifest_now() {
  local stage=$1
  (cd "$stage" && sha256sum -c --quiet MANIFEST.sha256) || die "MANIFEST.sha256 does not match the staged tree"
  grep -E -q '[[:space:]]bin/viplestream-server$' "$stage/MANIFEST.sha256" || die "manifest is missing the server binary"
  grep -E -q '[[:space:]]install\.sh$' "$stage/MANIFEST.sha256" || die "manifest is missing install.sh"
  info "MANIFEST.sha256 matches ($(wc -l < "$stage/MANIFEST.sha256") files)"
}

pack_archive() {
  local stage=$1 ver archive
  ver=$(awk 'NR==1 {print $1}' "$stage/VERSION")
  archive="${BUILD_DIR}/VipleStream-Server-${ver}-linux-x64.tar.zst"
  rm -f -- "$archive" "${archive}.sha256"
  tar -C "${BUILD_DIR}/stage" --use-compress-program="zstd -T${JOBS}" -cf "$archive" viplestream-server
  (
    cd "$(dirname -- "$archive")"
    sha256sum -- "$(basename -- "$archive")" > "${archive}.sha256"
  )
  info "archive $archive"
  info "sha256 $(cat "${archive}.sha256")"
  ls -lh -- "$archive"
}

info "source $SOURCE"
ensure_toolchain
ensure_cmake
ensure_node
build_static_curl
build_media_ffmpeg
prepare_vr_headers
configure_and_build
info "BUILD_PORTABLE_DONE rc=0"
