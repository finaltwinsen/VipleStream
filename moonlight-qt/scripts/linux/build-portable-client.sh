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
# 下載來源一律固定：Qt、linuxdeploy 核對 sha256；其他用 git 的完整 commit 抓（commit 本身就是內容的雜湊）。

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

# ---- 固定版本 ----
# Qt 用 6.8 LTS：QML 用到 6.5 才有的型別；22.04 自己的 6.2 太舊。雜湊是 download.qt.io 同目錄 .sha256 的值。
QT_VERSION="6.8.3"
QT_BASE_URL="https://download.qt.io/archive/qt/6.8/$QT_VERSION/submodules"
QT_MODULES=(qtbase qtshadertools qtsvg qtdeclarative)
declare -A QT_SHA256=(
	[qtbase]="56001b905601bb9023d399f3ba780d7fa940f3e4861e496a7c490331f49e0b80"
	[qtshadertools]="f6ec88bf42deba84d8f6b5d0914636ceed4749ccb51d1945b2f79b322b7ecf47"
	[qtsvg]="35eb516460f00f264eb504baa253432384351cf23fb9980a5857190e8deef438"
	[qtdeclarative]="1f03a2b8f5588b4face7da87926e9b2c1372b3a32157c52df07a75067a9db1af"
)

# git 來源：網址與完整 commit。libplacebo 的子模組由它自己的 commit 釘住。
GIT_ORDER=(dav1d ffmpeg libplacebo sdl2 picotls)
declare -A GIT_URL=(
	[dav1d]="https://code.videolan.org/videolan/dav1d.git"
	[ffmpeg]="https://github.com/FFmpeg/FFmpeg.git"
	[libplacebo]="https://github.com/haasn/libplacebo.git"
	[sdl2]="https://github.com/libsdl-org/SDL.git"
	[picotls]="https://github.com/h2o/picotls.git"
)
declare -A GIT_COMMIT=(
	[dav1d]="54706fc6bc0cdecab7e9593974a4039cc038fca7"       # 1.5.4（同 Flatpak）
	[ffmpeg]="b591b1fc0f69af869a2462963b96ef8aeeb456b6"      # n8.1.4（同 Windows client）
	[libplacebo]="cee9b076f2c63104ccfd497fa79c39a867293ec4"  # v7.360.1（同 Flatpak）
	[sdl2]="5d249570393f7a37e037abf22cd6012a4cc56a71"        # release-2.32.10
	[picotls]="bfa67875982afc4c24f21e146cef4747fa189c2f"     # 同 Flatpak 的 VIPLE_PICOTLS_PIN
)

# linuxdeploy 用有日期的 release，不用會變動的 continuous
LINUXDEPLOY_URL="https://github.com/linuxdeploy/linuxdeploy/releases/download/1-alpha-20251107-1/linuxdeploy-x86_64.AppImage"
LINUXDEPLOY_SHA256="c20cd71e3a4e3b80c3483cef793cda3f4e990aca14014d23c544ca3ce1270b4d"
LINUXDEPLOY_QT_URL="https://github.com/linuxdeploy/linuxdeploy-plugin-qt/releases/download/1-alpha-20250213-1/linuxdeploy-plugin-qt-x86_64.AppImage"
LINUXDEPLOY_QT_SHA256="15106be885c1c48a021198e7e1e9a48ce9d02a86dd0a1848f00bdbf3c1c92724"

# 22.04 的 meson 0.61 編不了 libplacebo
MESON_VERSION="1.7.2"
MESON_SHA256="82c6818dc81743c96de3a458f06175776ebfde4081195ea31ea6971838f25e38"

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

fetch_file()
{
	local out=$1 url=$2 sha=$3
	if [[ -f $out ]] && sha256_file "$out" "$sha" 2>/dev/null; then
		info "using cached $(basename -- "$out")"
		return 0
	fi
	info "downloading $url"
	curl -fL --retry 3 --retry-delay 2 -sS -o "$out.partial" -- "$url" || die "download failed: $url"
	if ! sha256_file "$out.partial" "$sha"; then
		rm -f -- "$out.partial"
		die "sha256 verification failed: $url"
	fi
	mv -f -- "$out.partial" "$out"
}

fetch_qt()
{
	local module=$1 archive="$ARCHIVE_DIR/$1-everywhere-src-$QT_VERSION.tar.xz" dest="$SRC_ROOT/$1"
	fetch_file "$archive" "$QT_BASE_URL/$module-everywhere-src-$QT_VERSION.tar.xz" "${QT_SHA256[$module]}"
	rm -rf -- "$dest"
	mkdir -p -- "$dest"
	tar -xf "$archive" -C "$dest" --strip-components=1 || die "extract failed for $module"
}

fetch_git()
{
	local name=$1 url=${GIT_URL[$1]} commit=${GIT_COMMIT[$1]} dest="$SRC_ROOT/$1"
	if [[ "$(git -C "$dest" rev-parse HEAD 2>/dev/null)" != "$commit" ]]; then
		info "fetching $name $commit"
		rm -rf -- "$dest"
		git init -q "$dest"
		git -C "$dest" remote add origin "$url"
		git -C "$dest" fetch -q --depth 1 origin "$commit" || die "git fetch failed for $name"
		git -C "$dest" checkout -q --detach FETCH_HEAD || die "git checkout failed for $name"
	fi
	[[ "$(git -C "$dest" rev-parse HEAD)" == "$commit" ]] || die "$name is not at $commit"
	git -C "$dest" submodule update -q --init --recursive --depth 1 || die "submodules failed for $name"
}

fetch_tools()
{
	local wheel="$ARCHIVE_DIR/meson-$MESON_VERSION-py3-none-any.whl"
	mkdir -p -- "$DEPS_PREFIX/bin"
	printf 'meson==%s --hash=sha256:%s\n' "$MESON_VERSION" "$MESON_SHA256" > "$ARCHIVE_DIR/meson.txt"
	[[ -f $wheel ]] || python3 -m pip download -q --no-deps --require-hashes -d "$ARCHIVE_DIR" -r "$ARCHIVE_DIR/meson.txt" || die "cannot download meson"
	python3 -m pip install -q --no-index --require-hashes --find-links "$ARCHIVE_DIR" -r "$ARCHIVE_DIR/meson.txt" || die "cannot install meson"
	fetch_file "$DEPS_PREFIX/bin/linuxdeploy" "$LINUXDEPLOY_URL" "$LINUXDEPLOY_SHA256"
	fetch_file "$DEPS_PREFIX/bin/linuxdeploy-plugin-qt" "$LINUXDEPLOY_QT_URL" "$LINUXDEPLOY_QT_SHA256"
	chmod +x "$DEPS_PREFIX/bin/linuxdeploy" "$DEPS_PREFIX/bin/linuxdeploy-plugin-qt"
}

ensure_apt_deps()
{
	[[ "$SKIP_APT" -eq 0 ]] || { info "skipping apt installs (--skip-apt)"; return 0; }
	info "installing Ubuntu 22.04 build dependencies"
	apt-get update
	apt-get install -y --no-install-recommends \
		build-essential pkg-config cmake ninja-build nasm git curl ca-certificates python3-pip \
		xz-utils bzip2 file patch patchelf python3 \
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
		libopus-dev libgnutls28-dev glslang-dev glslang-tools spirv-tools \
		librsvg2-bin fontconfig fonts-noto-cjk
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
	# 元件清單跟 Flatpak 的 FFmpeg 一致（少了 V4L2）：影片播放器要 avformat／swresample 與這些格式
	local src="$SRC_ROOT/ffmpeg"
	(cd "$src" && ./configure \
		--prefix="$DEPS_PREFIX" --libdir="$DEPS_PREFIX/lib" \
		--arch=x86_64 --target-os=linux \
		--cc="$CC" --cxx="$CXX" \
		--enable-shared --disable-static --disable-doc --disable-debug --disable-stripping \
		--disable-autodetect --disable-gpl --disable-nonfree --disable-version3 \
		--enable-runtime-cpudetect --enable-pic \
		--disable-all \
		--enable-avcodec --enable-avformat --enable-avutil --enable-swscale --enable-swresample \
		--enable-network --enable-gnutls --enable-libdav1d \
		--enable-protocol=file,http,https,tls,tcp,hls,crypto,httpproxy,data \
		--enable-demuxer=mov,matroska,mpegts,hls,avi,flv,mp3,aac,ogg,wav,flac \
		--enable-decoder=h264,hevc,av1,libdav1d \
		--enable-decoder=vp9,vp8,mpeg4,mpeg2video,aac,aac_latm,mp3,mp3float,opus,vorbis,ac3,eac3,flac,alac,pcm_s16le,pcm_s24le,pcm_f32le \
		--enable-parser=h264,hevc,av1,vp9,vp8,aac,aac_latm,mpegaudio,opus,vorbis,ac3,flac,mpeg4video,mpegvideo \
		--enable-bsf=h264_mp4toannexb,hevc_mp4toannexb,vp9_superframe_split \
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
	meson setup "$build" "$SRC_ROOT/libplacebo" \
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
	info "building Qt module $module ($QT_VERSION)"
	rm -rf -- "$build"
	mkdir -p -- "$build"
	if [[ $module == qtbase ]]; then
		# client 只用 X11（xcb）與 offscreen。DBus 執行時才載入：中文輸入法（ibus）與系統檔案對話框要用，
		# 沒有 libdbus 的系統照樣能開。
		# 只給 -dbus-runtime 沒有作用（Qt 6.8.3 找得到 libdbus 就直接連結），會把 libsystemd、libgcrypt 一路帶進包裡，
		# 所以另外把 FEATURE_dbus_linked 關掉，再確認真的關了。
		( cd "$build" && "$src/configure" -prefix "$DEPS_PREFIX" -release -opensource -confirm-license \
			-nomake examples -nomake tests -dbus-runtime -xcb -openssl-runtime \
			-- -DFEATURE_dbus_linked=OFF ) || die "Qt $module configure failed"
		grep -q "QT_FEATURE_dbus_linked -1" "$build/src/corelib/global/qconfig_p.h" || die "Qt still links libdbus directly"
	else
		( cd "$build" && "$DEPS_PREFIX/bin/qt-configure-module" "$src" ) || die "Qt $module configure failed"
	fi
	run_limited cmake --build "$build" --parallel "$JOBS" || die "Qt $module build failed"
	cmake --install "$build" || die "Qt $module install failed"
}

build_qt()
{
	for module in "${QT_MODULES[@]}"; do
		build_once "qt-$module" build_qt_module "$module"
	done
}

# 版本、旗標與建法都沒變、上次也裝完的相依不重做（Qt 要編很久，client 自己編失敗時不必從頭來）。
# 前面的相依重做時，後面的也一起重做。
REBUILD_REST=0
build_once()
{
	local name=$1 stamp="$DEPS_PREFIX/.stamps/$1" key
	shift
	key=$({ declare -f "$1"; declare -p GIT_COMMIT QT_SHA256 CFLAGS CXXFLAGS; printf '%s\n' "$@"; } | sha256sum | cut -d' ' -f1)
	if [[ $REBUILD_REST -eq 0 && -f $stamp && $(< "$stamp") == "$key" ]]; then
		info "$name is already built"
		return 0
	fi
	REBUILD_REST=1
	rm -f -- "$stamp"
	"$@"
	mkdir -p -- "$DEPS_PREFIX/.stamps"
	printf '%s\n' "$key" > "$stamp"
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
	command -v linuxdeploy >/dev/null 2>&1 || die "linuxdeploy not found"
	command -v linuxdeploy-plugin-qt >/dev/null 2>&1 || die "linuxdeploy-plugin-qt not found"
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
	# 22.04 的 Vulkan 標頭太舊（H.264 解碼的名稱還是試行版），優先用 repo 內附的
	export CPATH="$VULKAN_HEADERS_INC"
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
	# 原始碼樹可能是別的使用者的（容器內是 root）
	git config --global --add safe.directory '*'
	fetch_tools
	for name in "${GIT_ORDER[@]}"; do
		fetch_git "$name"
	done
	for name in "${QT_MODULES[@]}"; do
		fetch_qt "$name"
	done
	export PATH="$DEPS_PREFIX/bin:$PATH"
	export PKG_CONFIG_PATH="$DEPS_PREFIX/lib/pkgconfig:/usr/lib/x86_64-linux-gnu/pkgconfig"
	[[ -d "$VULKAN_HEADERS_INC" ]] || die "vendored Vulkan headers not found: $VULKAN_HEADERS_INC"
	build_once dav1d build_dav1d
	build_once ffmpeg build_ffmpeg
	build_once libplacebo build_libplacebo
	build_once sdl2 build_sdl2
	build_qt
	build_picoquic
	build_client_appimage
	info "BUILD_PORTABLE_CLIENT_DONE rc=0"
}

main
