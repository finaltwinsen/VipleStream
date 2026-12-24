#!/usr/bin/env bash
# VipleStream §LINUX-PORTABLE-CLIENT（2026-12-24）— 在 Ubuntu 22.04 容器裡自編相依，
# 再用現有的 build-appimage-native.sh 產出以 glibc 2.35 為基準的 x64 client AppImage。
#
# 設計與取捨見 docs/linux_portable_client.md。只在乾淨的 Ubuntu 22.04 x64 容器以 root 執行；
# 會改 /etc/apt、安裝套件並把自編相依放在 --deps-prefix（預設 /opt/viple-client-deps）。
# 使用者看得到的訊息用英文；註解用繁體中文。
#
# 產物：<moonlight-qt>/build/installer-release/VipleStream-Client-<版號>-linux-x64.AppImage
#       （--out DIR 會另外複製到 DIR 並寫同名 .sha256）
#
# 下載來源一律固定版本／commit 並核對 sha256。這個第一版還查不到上游 tar 的雜湊，
# 全部以 TODO 留在 SRC_SHA256；填好之前腳本會在連網與改系統之前停下來，不抓未驗證的檔。

set -euo pipefail

# 失敗時也在最後留下同一行哨兵，外面的監看才知道是停了而不是還在編。
WORK=""
KEEP_TEMP=0
cleanup()
{
	local status=$?
	if [[ "$KEEP_TEMP" -eq 0 && -n "$WORK" ]]; then
		case $WORK in
			/tmp/*|/var/tmp/*)
				if [[ -d $WORK && ! -L $WORK ]]; then
					rm -rf -- "$WORK"
				fi
				;;
		esac
	fi
	if [[ $status -ne 0 ]]; then
		printf 'BUILD_PORTABLE_CLIENT_DONE rc=%s\n' "$status" >&2
	fi
}
trap cleanup EXIT

# ---- 固定版本與 TODO 的 sha256 ----
QT_VERSION="6.5.3"
QT_BASE_URL="https://download.qt.io/official_releases/qt/6.5/6.5.3/submodules"

# 原始碼名稱（也是解壓後的目錄名）。雜湊填好之前不會執行下載。
SRC_ORDER=(qtbase qtdeclarative qtsvg qtquickcontrols2 dav1d ffmpeg libplacebo sdl2 picotls)

declare -A SRC_URL=(
	[qtbase]="$QT_BASE_URL/qtbase-everywhere-src-$QT_VERSION.tar.xz"
	[qtdeclarative]="$QT_BASE_URL/qtdeclarative-everywhere-src-$QT_VERSION.tar.xz"
	[qtsvg]="$QT_BASE_URL/qtsvg-everywhere-src-$QT_VERSION.tar.xz"
	[qtquickcontrols2]="$QT_BASE_URL/qtquickcontrols2-everywhere-src-$QT_VERSION.tar.xz"
	# FFmpeg n8.1.4 = commit b591b1fc0f69af869a2462963b96ef8aeeb456b6（同 Windows client）。
	[ffmpeg]="https://github.com/FFmpeg/FFmpeg/archive/b591b1fc0f69af869a2462963b96ef8aeeb456b6.tar.gz"
	# dav1d 1.5.4 = commit 54706fc6bc0cdecab7e9593974a4039cc038fca7（同 Flatpak manifest）。
	[dav1d]="https://code.videolan.org/videolan/dav1d/-/archive/54706fc6bc0cdecab7e9593974a4039cc038fca7/dav1d-54706fc6bc0cdecab7e9593974a4039cc038fca7.tar.gz"
	# libplacebo v7.360.1 = commit cee9b076f2c63104ccfd497fa79c39a867293ec4。
	# TODO: GitHub tag tar 不含 Vulkan-Headers/glad/jinja 等 submodule；要另外釘住每個
	# submodule 的 tar 與 sha256，或改用含子模組的封裝，否則編不起來。
	[libplacebo]="https://github.com/haasn/libplacebo/archive/cee9b076f2c63104ccfd497fa79c39a867293ec4.tar.gz"
	# genuine SDL2 2.32.10（x64 AppImage 連結的不是 SDL3／sdl2-compat）。
	[sdl2]="https://github.com/libsdl-org/SDL/archive/refs/tags/release-2.32.10.tar.gz"
	# picotls pin 同 Flatpak manifest 的 VIPLE_PICOTLS_PIN。
	[picotls]="https://github.com/h2o/picotls/archive/bfa67875982afc4c24f21e146cef4747fa189c2f.tar.gz"
)

# TODO(sha256): 以下是 2026-12-24 在隔離工作樹裡查不到、不可編造的雜湊。
# 補值時一併核對版本與上游官網／GitHub release 的摘要，不要只抄鏡像站。
declare -A SRC_SHA256=(
	[qtbase]="TODO"
	[qtdeclarative]="TODO"
	[qtsvg]="TODO"
	[qtquickcontrols2]="TODO"
	[dav1d]="TODO"
	[ffmpeg]="TODO"
	[libplacebo]="TODO"
	[sdl2]="TODO"
	[picotls]="TODO"
)

# TODO(pin): docs/third_party/README.md 記錄 linuxdeploy／plugin-qt 目前用 continuous，
# 沒有固定 release 與 sha256。第一版只接受 PATH 上已有的版本，不在這裡下載未釘選的工具；
# 正式可重現建置前要固定版本與雜湊並放進容器。
LINUXDEPLOY_NOTE="linuxdeploy/plugin-qt pin and sha256 are TODO (currently continuous upstream)"

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
CLIENT_SRC=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)
REPO_ROOT=$(CDPATH= cd -- "$CLIENT_SRC/.." && pwd)
PICOQUIC_SRC_DEFAULT="$REPO_ROOT/Sunshine/third-party/picoquic"
VULKAN_HEADERS_INC="$CLIENT_SRC/3rdparty/pyrowave/Granite/third_party/khronos/vulkan-headers/include"

JOBS=4
DEPS_PREFIX="/opt/viple-client-deps"
OUT_DIR=""
SKIP_APT=0

die()
{
	printf 'error: %s\n' "$*" >&2
	exit 1
}

info()
{
	printf '==> %s\n' "$*"
}

usage()
{
	cat <<'EOF'
usage: build-portable-client.sh [options]

Build the glibc 2.35 portable Linux x64 client AppImage. Run as root on
Ubuntu 22.04 x86_64 (a clean container). The script rewrites apt sources
only through the normal Ubuntu archive and installs build dependencies.

Options:
  --jobs N                 compile threads (default: 4)
  --deps-prefix DIR        prefix for self-built dependencies (default: /opt/viple-client-deps)
  --out DIR                copy the finished AppImage (and .sha256) to DIR
  --skip-apt               do not run apt-get (toolchain must already exist)
  --keep-temp              keep the AppImage extraction directory for inspection
  -h, --help
EOF
}

while [[ $# -gt 0 ]]; do
	case "$1" in
		--jobs)
			JOBS=${2:?}
			shift 2
			;;
		--deps-prefix)
			DEPS_PREFIX=${2:?}
			shift 2
			;;
		--out)
			OUT_DIR=${2:?}
			shift 2
			;;
		--skip-apt)
			SKIP_APT=1
			shift
			;;
		--keep-temp)
			KEEP_TEMP=1
			shift
			;;
		-h|--help)
			usage
			exit 0
			;;
		*)
			usage >&2
			die "unknown option: $1"
			;;
	esac
done

[[ "$JOBS" =~ ^[1-9][0-9]*$ ]] || die "--jobs must be a positive integer"
[[ -f "$CLIENT_SRC/moonlight-qt.pro" ]] || die "moonlight-qt source not found at $CLIENT_SRC"
[[ -f "$CLIENT_SRC/scripts/build-appimage-native.sh" ]] || die "build-appimage-native.sh not found"

if [[ -f /etc/os-release ]]; then
	# shellcheck disable=SC1091
	source /etc/os-release
else
	die "/etc/os-release is missing"
fi
[[ "$(id -u)" -eq 0 ]] || die "run as root inside an Ubuntu 22.04 container"
[[ "${ID:-}" == "ubuntu" && "${VERSION_ID:-}" == "22.04" ]] || die "Ubuntu 22.04 required (found ${ID:-unknown} ${VERSION_ID:-unknown})"

# 先檢查版本雜湊，避免還沒填就動 apt 或連網下載未驗證的檔。
missing_sha=()
for name in "${SRC_ORDER[@]}"; do
	sha=${SRC_SHA256[$name]:-}
	if [[ -z $sha || $sha == TODO* ]]; then
		missing_sha+=("$name")
	elif [[ ! $sha =~ ^[0-9a-f]{64}$ ]]; then
		die "invalid sha256 for $name (must be 64 lowercase hex): $sha"
	fi
	[[ -n ${SRC_URL[$name]:-} ]] || die "missing URL for $name"
done
if [[ ${#missing_sha[@]} -gt 0 ]]; then
	die "source sha256 TODO not filled for: ${missing_sha[*]} (edit SRC_SHA256 at the top of this script)"
fi

# 建置機的 /usr/local 與外來旗標不能混進連結。
unset LDFLAGS CPPFLAGS LIBRARY_PATH CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH CMAKE_PREFIX_PATH CMAKE_EXE_LINKER_FLAGS PKG_CONFIG_PATH QTDIR QT_DIR QMAKE QMAKEPATH || true
export DEBIAN_FRONTEND=noninteractive
export TZ=UTC
export LC_ALL=C
export CC=${CC:-gcc}
export CXX=${CXX:-g++}
export CFLAGS="${CFLAGS:--march=x86-64}"
export CXXFLAGS="${CXXFLAGS:--march=x86-64}"

SRC_ROOT="$DEPS_PREFIX/src"
ARCHIVE_DIR="$DEPS_PREFIX/archives"
BUILD_ROOT="$DEPS_PREFIX/build"
WORK=$(mktemp -d)

run_limited()
{
	"$@" &
	local pid=$!
	renice -n 15 -p "$pid" >/dev/null 2>&1 || true
	wait "$pid"
}

sha256_file()
{
	local file=$1 want=$2 got
	got=$(sha256sum -- "$file" | awk '{print $1}') || return 1
	if [[ "$got" != "$want" ]]; then
		printf 'sha256 mismatch for %s: want %s, got %s\n' "$file" "$want" "$got" >&2
		return 1
	fi
}

fetch_source()
{
	local name=$1 url=${SRC_URL[$name]} sha=${SRC_SHA256[$name]}
	local archive="$ARCHIVE_DIR/$name.tar" dest="$SRC_ROOT/$name"
	if [[ -f "$archive" ]]; then
		if ! sha256_file "$archive" "$sha"; then
			rm -f -- "$archive"
			die "cached archive for $name failed sha256 and was removed"
		fi
		info "using cached $name archive"
	else
		mkdir -p -- "$ARCHIVE_DIR"
		info "downloading $name from $url"
		if ! curl -fL --retry 3 --retry-delay 2 -o "$archive.partial" -- "$url"; then
			rm -f -- "$archive.partial"
			die "download failed for $name: $url"
		fi
		if ! sha256_file "$archive.partial" "$sha"; then
			rm -f -- "$archive.partial"
			die "downloaded $name failed sha256 verification"
		fi
		mv -f -- "$archive.partial" "$archive"
	fi
	rm -rf -- "$dest"
	mkdir -p -- "$dest"
	tar -xf "$archive" -C "$dest" --strip-components=1 || die "extract failed for $name"
}

ensure_apt_deps()
{
	[[ "$SKIP_APT" -eq 0 ]] || { info "skipping apt installs (--skip-apt)"; return 0; }
	info "installing Ubuntu 22.04 build dependencies"
	apt-get update
	apt-get install -y --no-install-recommends \
		build-essential pkg-config cmake ninja-build meson git curl ca-certificates \
		xz-utils bzip2 file patch python3 \
		libglib2.0-dev libpcre2-dev zlib1g-dev libfreetype6-dev libfontconfig1-dev \
		libx11-dev libx11-xcb-dev libxext-dev libxfixes-dev libxi-dev libxrender-dev libxrandr-dev \
		libxkbcommon-dev libxkbcommon-x11-dev \
		libxcb1-dev libxcb-shm0-dev libxcb-xfixes0-dev libxcb-randr0-dev libxcb-render0-dev \
		libxcb-render-util0-dev libxcb-shape0-dev libxcb-keysyms1-dev libxcb-image0-dev \
		libxcb-icccm4-dev libxcb-sync-dev libxcb-glx0-dev libxcb-xinerama0-dev libxcb-xkb-dev \
		libxcb-present-dev libxcb-dri3-dev libxcb-xinput-dev libxcb-util-dev libxcb-cursor-dev \
		libgl1-mesa-dev libegl1-mesa-dev libgles2-mesa-dev \
		libvulkan-dev libdrm-dev libva-dev libvdpau-dev \
		libssl-dev libasound2-dev libpulse-dev libsdl2-ttf-dev \
		libopus-dev glslang-dev glslang-tools \
		librsvg2-bin fontconfig
}

build_dav1d()
{
	info "building dav1d"
	local build="$BUILD_ROOT/dav1d"
	rm -rf -- "$build"
	meson setup "$build" "$SRC_ROOT/dav1d" \
		--prefix="$DEPS_PREFIX" --libdir="$DEPS_PREFIX/lib" --buildtype=release --default-library=shared \
		-Dc_args="$CFLAGS" -Dcpp_args="$CXXFLAGS" \
		-Denable_tools=false -Denable_tests=false || die "dav1d configure failed"
	run_limited ninja -C "$build" -j "$JOBS" || die "dav1d build failed"
	ninja -C "$build" install || die "dav1d install failed"
}

build_ffmpeg()
{
	info "building FFmpeg (LGPL, shared libs)"
	local src="$SRC_ROOT/ffmpeg"
	(cd "$src" && ./configure \
		--prefix="$DEPS_PREFIX" --libdir="$DEPS_PREFIX/lib" \
		--arch=x86_64 --target-os=linux \
		--cc="$CC" --cxx="$CXX" \
		--enable-shared --disable-static --disable-doc --disable-debug --disable-stripping \
		--disable-autodetect --disable-gpl --disable-nonfree --disable-version3 \
		--enable-runtime-cpudetect --enable-pic \
		--disable-programs --disable-network --disable-avdevice --disable-avfilter --disable-avformat --disable-swresample \
		--disable-everything --enable-avcodec --enable-avutil --enable-swscale \
		--enable-libdav1d --enable-decoder=h264,hevc,av1,libdav1d \
		--enable-parser=h264,hevc,av1 \
		--enable-bsf=h264_mp4toannexb,hevc_mp4toannexb \
		--enable-vaapi --enable-vdpau --enable-vulkan \
		--enable-hwaccel=h264_vaapi --enable-hwaccel=hevc_vaapi --enable-hwaccel=av1_vaapi \
		--enable-hwaccel=h264_vdpau --enable-hwaccel=hevc_vdpau --enable-hwaccel=av1_vdpau \
		--enable-hwaccel=h264_vulkan --enable-hwaccel=hevc_vulkan --enable-hwaccel=av1_vulkan \
		--extra-cflags="-march=x86-64 -I$VULKAN_HEADERS_INC" \
		--extra-ldflags="-L$DEPS_PREFIX/lib") || die "FFmpeg configure failed"
	run_limited make -C "$src" -j "$JOBS" || die "FFmpeg build failed"
	make -C "$src" install || die "FFmpeg install failed"
}

build_libplacebo()
{
	info "building libplacebo (Vulkan, API 360)"
	local build="$BUILD_ROOT/libplacebo"
	rm -rf -- "$build"
	# TODO(libplacebo submodules): 原始碼封裝必須含 Vulkan-Headers/glad/jinja，
	# 目前 SRC_URL 只有本體 tar；升級前見檔頭 TODO。
	CPATH="$VULKAN_HEADERS_INC${CPATH:+:$CPATH}" meson setup "$build" "$SRC_ROOT/libplacebo" \
		--prefix="$DEPS_PREFIX" --libdir="$DEPS_PREFIX/lib" --buildtype=release \
		-Dc_args="$CFLAGS" -Dcpp_args="$CXXFLAGS" \
		-Dvulkan=enabled -Dopengl=disabled -Dshaderc=disabled -Dglslang=enabled \
		-Dd3d11=disabled -Dlcms=disabled -Ddovi=disabled -Ddemos=false -Dtests=false \
		|| die "libplacebo configure failed"
	run_limited ninja -C "$build" -j "$JOBS" || die "libplacebo build failed"
	ninja -C "$build" install || die "libplacebo install failed"
}

build_sdl2()
{
	info "building genuine SDL2 2.32.10"
	local build="$BUILD_ROOT/sdl2"
	rm -rf -- "$build"
	cmake -S "$SRC_ROOT/sdl2" -B "$build" -G Ninja \
		-DCMAKE_INSTALL_PREFIX="$DEPS_PREFIX" -DCMAKE_INSTALL_LIBDIR=lib \
		-DCMAKE_BUILD_TYPE=Release \
		-DCMAKE_C_FLAGS="$CFLAGS" -DCMAKE_CXX_FLAGS="$CXXFLAGS" \
		-DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TESTS=OFF -DSDL_TEST_LIBRARY=OFF \
		-DSDL_WAYLAND=ON -DSDL_PIPEWIRE=OFF \
		|| die "SDL2 configure failed"
	run_limited cmake --build "$build" --parallel "$JOBS" || die "SDL2 build failed"
	cmake --install "$build" || die "SDL2 install failed"
}

build_qt_module()
{
	local module=$1 src="$SRC_ROOT/$1" build="$BUILD_ROOT/qt-$1"
	local -a args=(-prefix "$DEPS_PREFIX" -release -opensource -confirm-license -nomake examples -nomake tests)
	if [[ $module == qtbase ]]; then
		# client 只用 X11/xcb 與 offscreen；不編 Qt 的 DBus，維持與現有 AppImage 相同平台外掛面。
		args+=(-no-dbus -xcb)
	fi
	info "building Qt module $module ($QT_VERSION)"
	rm -rf -- "$build"
	mkdir -p -- "$build"
	(cd "$build" && "$src/configure" "${args[@]}") || die "Qt $module configure failed"
	run_limited cmake --build "$build" --parallel "$JOBS" || die "Qt $module build failed"
	cmake --install "$build" || die "Qt $module install failed"
}

build_qt()
{
	for module in qtbase qtsvg qtdeclarative qtquickcontrols2; do
		build_qt_module "$module"
	done
}

build_picoquic()
{
	local picoquic_src="${PICOQUIC_SRC:-$PICOQUIC_SRC_DEFAULT}"
	local picotls_src="$SRC_ROOT/picotls"
	[[ -f "$picoquic_src/CMakeLists.txt" ]] || die "picoquic submodule is not initialized at $picoquic_src (run: git submodule update --init Sunshine/third-party/picoquic)"
	info "building picoquic + picotls static libraries"
	rm -rf -- "$picoquic_src/build"
	mkdir -p -- "$picoquic_src/build/_deps"
	cp -a -- "$picotls_src" "$picoquic_src/build/_deps/picotls-src"
	cmake -S "$picoquic_src" -B "$picoquic_src/build" -G Ninja \
		-DCMAKE_BUILD_TYPE=Release \
		-DPICOQUIC_FETCH_PTLS=ON \
		-DFETCHCONTENT_SOURCE_DIR_PICOTLS="$picoquic_src/build/_deps/picotls-src" \
		-DFETCHCONTENT_FULLY_DISCONNECTED=ON \
		-DBUILD_DEMO=OFF -DBUILD_LOGREADER=OFF -DBUILD_TESTING=OFF \
		|| die "picoquic configure failed"
	local pq_targets=(picoquic-core picotls-core picotls-openssl picotls-minicrypto)
	local all_targets
	all_targets=$(ninja -C "$picoquic_src/build" -t targets all 2>/dev/null || true)
	if grep -q '^picotls-fusion:' <<< "$all_targets"; then
		pq_targets+=(picotls-fusion)
	fi
	run_limited ninja -C "$picoquic_src/build" -j "$JOBS" "${pq_targets[@]}" || die "picoquic build failed"
	local ptls_libdir="$picoquic_src/build/_deps/picotls-build"
	for lib in "$picoquic_src/build/libpicoquic-core.a" \
		"$ptls_libdir/libpicotls-core.a" "$ptls_libdir/libpicotls-openssl.a" "$ptls_libdir/libpicotls-minicrypto.a"; do
		[[ -f $lib ]] || die "picoquic/picotls build did not produce $lib"
	done
}

ensure_linuxdeploy()
{
	command -v linuxdeploy >/dev/null 2>&1 || die "linuxdeploy not found in PATH; $LINUXDEPLOY_NOTE"
	command -v linuxdeploy-plugin-qt >/dev/null 2>&1 || die "linuxdeploy-plugin-qt not found in PATH; $LINUXDEPLOY_NOTE"
	command -v qmake6 >/dev/null 2>&1 || die "qmake6 from $DEPS_PREFIX is missing"
	command -v rsvg-convert >/dev/null 2>&1 || die "rsvg-convert (librsvg2-bin) is missing"
}

build_client_appimage()
{
	info "building client AppImage with the existing build-appimage-native.sh"
	export PATH="$DEPS_PREFIX/bin:$PATH"
	export PKG_CONFIG_PATH="$DEPS_PREFIX/lib/pkgconfig:/usr/lib/x86_64-linux-gnu/pkgconfig"
	export LD_LIBRARY_PATH="$DEPS_PREFIX/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
	export APPIMAGE_EXTRACT_AND_RUN=1
	ensure_linuxdeploy
	( cd "$CLIENT_SRC" && bash ./scripts/build-appimage-native.sh ) || die "build-appimage-native.sh failed"

	local version image
	version=$(tr -d '\r\n' < "$CLIENT_SRC/app/version.txt") || die "cannot read version.txt"
	[[ -n $version ]] || die "version.txt is empty"
	image="$CLIENT_SRC/build/installer-release/VipleStream-Client-${version}-linux-x64.AppImage"
	[[ -f $image ]] || die "AppImage was not produced at $image"

	# 用 --appimage-extract 檢查實際包裝出來的內容（沒有 FUSE 也可以）。
	local extract="$WORK/appimage-extract"
	mkdir -p -- "$extract"
	cp -f -- "$image" "$WORK/client.AppImage"
	chmod +x "$WORK/client.AppImage"
	( cd "$extract" && "$WORK/client.AppImage" --appimage-extract >/dev/null ) || die "AppImage extraction failed"
	info "checking all ELF files in the AppImage"
	bash "$SCRIPT_DIR/check-portable-client.sh" "$extract/squashfs-root" || die "portable client dependency check failed"

	info "AppImage: $image"
	if [[ -n "$OUT_DIR" ]]; then
		mkdir -p -- "$OUT_DIR"
		cp -f -- "$image" "$OUT_DIR/" || die "cannot copy AppImage to $OUT_DIR"
		( cd "$OUT_DIR" && sha256sum -- "$(basename -- "$image")" > "$(basename -- "$image").sha256" ) \
			|| die "cannot write AppImage sha256"
		info "copied to $OUT_DIR/$(basename -- "$image")"
		info "sha256: $(awk '{print $1}' "$OUT_DIR/$(basename -- "$image").sha256")"
	fi
}

main()
{
	info "Ubuntu ${VERSION_ID:-?}, jobs=$JOBS, deps=$DEPS_PREFIX"
	ensure_apt_deps
	mkdir -p -- "$SRC_ROOT" "$ARCHIVE_DIR" "$BUILD_ROOT"
	for name in "${SRC_ORDER[@]}"; do
		fetch_source "$name"
	done
	export PATH="$DEPS_PREFIX/bin:$PATH"
	export PKG_CONFIG_PATH="$DEPS_PREFIX/lib/pkgconfig:/usr/lib/x86_64-linux-gnu/pkgconfig"
	[[ -d "$VULKAN_HEADERS_INC" ]] || die "vendored Vulkan headers not found: $VULKAN_HEADERS_INC"
	build_dav1d
	build_ffmpeg
	build_libplacebo
	build_sdl2
	build_qt
	build_picoquic
	build_client_appimage
	info "done"
}

main
