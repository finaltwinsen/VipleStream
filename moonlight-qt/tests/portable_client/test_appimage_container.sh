#!/bin/sh
# VipleStream：在一個用完就丟的容器裡檢查可攜 x64 client AppImage。
# 由 run_appimage_containers.sh 以 root 掛進容器執行：
#   /tests 是唯讀的測試資料夾，/input/client.AppImage 是要測的 AppImage。
# 只動這個容器；沒有 FUSE 也能跑（用 --appimage-extract 解到容器自己的暫存目錄）。
# 會依缺少的系統函式庫安裝必要的發行版套件並記錄，之後用一般使用者跑
# --version／--help 與 QT_QPA_PLATFORM=offscreen 的主介面。
# POSIX sh；不用 local。
set -u
export LC_ALL=C
PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export PATH

MAX_GLIBC=2.35
MAX_GLIBCXX=3.4.30

# 數字點版號比較；$1 > $2 回 0。非數字回 2。
version_gt()
{
  vg_a=$1
  vg_b=$2
  while [ -n "$vg_a" ] || [ -n "$vg_b" ]; do
    case "$vg_a" in
      *.*) vg_x=${vg_a%%.*}; vg_a=${vg_a#*.} ;;
      *) vg_x=$vg_a; vg_a= ;;
    esac
    case "$vg_b" in
      *.*) vg_y=${vg_b%%.*}; vg_b=${vg_b#*.} ;;
      *) vg_y=$vg_b; vg_b= ;;
    esac
    [ -n "$vg_x" ] || vg_x=0
    [ -n "$vg_y" ] || vg_y=0
    case "$vg_x" in *[!0-9]*) return 2 ;; esac
    case "$vg_y" in *[!0-9]*) return 2 ;; esac
    while [ "${vg_x#0}" != "$vg_x" ]; do vg_x=${vg_x#0}; done
    while [ "${vg_y#0}" != "$vg_y" ]; do vg_y=${vg_y#0}; done
    [ -n "$vg_x" ] || vg_x=0
    [ -n "$vg_y" ] || vg_y=0
    if [ "$vg_x" -gt "$vg_y" ]; then
      return 0
    fi
    if [ "$vg_x" -lt "$vg_y" ]; then
      return 1
    fi
  done
  return 1
}

# Debian／Ubuntu 的 t64 過渡命名（24.04／Debian 13 起）。
apt_uses_t64()
{
  au_id=$1
  au_ver=$2
  case "$au_id" in
    ubuntu)
      if version_gt "24.04" "$au_ver"; then
        return 1
      fi
      return 0
      ;;
    debian)
      if version_gt "13" "$au_ver"; then
        return 1
      fi
      return 0
      ;;
    *)
      if version_gt "24" "$au_ver"; then
        return 1
      fi
      return 0
      ;;
  esac
}

pkg_family_for_id()
{
  pf_id=$1
  pf_like=$2
  case "$pf_id" in
    ubuntu|debian|linuxmint|pop) echo apt; return 0 ;;
    fedora|rhel|centos|rocky|almalinux|nobara) echo dnf; return 0 ;;
    arch|archlinux|manjaro|endeavouros|cachyos) echo pacman; return 0 ;;
  esac
  case " $pf_like " in
    *" debian "*|*" ubuntu "*) echo apt; return 0 ;;
  esac
  case " $pf_like " in
    *" fedora "*|*" rhel "*|*" centos "*) echo dnf; return 0 ;;
  esac
  case " $pf_like " in
    *" arch "*) echo pacman; return 0 ;;
  esac
  return 1
}

# 系統提供、可以和主機驅動／桌面服務綁在一起的函式庫（不含廠商驅動本身）。
# 清單對齊 scripts/linux/check-portable-client.sh 的 needed_system_ok；Qt、FFmpeg、
# libplacebo、dav1d、SDL2、Opus 等必須包在 AppImage 裡，不在這裡。
soname_key()
{
  sk_base=$1
  case "$sk_base" in
    libc.so.*|libm.so.*|libmvec.so.*|libdl.so.*|libpthread.so.*|librt.so.*|libresolv.so.*|libutil.so.*|libanl.so.*|libnsl.so.*|libnss_*.so.*|ld-linux*.so.*)
      echo glibc ;;
    libstdc++.so.*)
      echo libstdcxx ;;
    libgcc_s.so.*)
      echo libgcc ;;
    libGL.so.*)
      echo libgl ;;
    libEGL.so.*)
      echo libegl ;;
    libGLX.so.*)
      echo libglx ;;
    libGLdispatch.so.*)
      echo libgldispatch ;;
    libOpenGL.so.*)
      echo libopengl ;;
    libGLESv2.so.*)
      echo libgles ;;
    libdrm.so.*)
      echo libdrm ;;
    libgbm.so.*)
      echo libgbm ;;
    libva.so.*)
      echo libva ;;
    libva-drm.so.*)
      echo libva_drm ;;
    libva-x11.so.*)
      echo libva_x11 ;;
    libva-wayland.so.*)
      echo libva_wayland ;;
    libva-*.so.*)
      echo libva_other ;;
    libvdpau.so.*)
      echo libvdpau ;;
    libvulkan.so.*)
      echo libvulkan ;;
    libX11.so.*)
      echo libx11 ;;
    libX11-xcb.so.*)
      echo libx11_xcb ;;
    libXext.so.*)
      echo libxext ;;
    libXfixes.so.*)
      echo libxfixes ;;
    libXrender.so.*)
      echo libxrender ;;
    libXrandr.so.*)
      echo libxrandr ;;
    libXi.so.*)
      echo libxi ;;
    libXcursor.so.*)
      echo libxcursor ;;
    libXtst.so.*)
      echo libxtst ;;
    libXss.so.*)
      echo libxss ;;
    libXcomposite.so.*)
      echo libxcomposite ;;
    libXdamage.so.*)
      echo libxdamage ;;
    libXinerama.so.*)
      echo libxinerama ;;
    libXxf86vm.so.*)
      echo libxxf86vm ;;
    libXau.so.*)
      echo libxau ;;
    libXdmcp.so.*)
      echo libxdmcp ;;
    libxcb.so.*)
      echo libxcb ;;
    libxcb-*.so.*)
      sk_ext=${sk_base#libxcb-}
      sk_ext=${sk_ext%%.so.*}
      echo "libxcb_ext_$sk_ext" ;;
    libxkbcommon-x11.so.*)
      echo libxkbcommon_x11 ;;
    libxkbcommon.so.*)
      echo libxkbcommon ;;
    libwayland-client.so.*)
      echo libwayland_client ;;
    libwayland-cursor.so.*)
      echo libwayland_cursor ;;
    libwayland-egl.so.*)
      echo libwayland_egl ;;
    libwayland-server.so.*)
      echo libwayland_server ;;
    libwayland-*.so.*)
      echo libwayland_other ;;
    libpulse-mainloop-glib.so.*)
      echo libpulse_mainloop_glib ;;
    libpulse.so.*)
      echo libpulse ;;
    libpulse-*.so.*)
      echo libpulse_other ;;
    libasound.so.*)
      echo libasound ;;
    libpipewire-*.so.*)
      echo libpipewire ;;
    libudev.so.*)
      echo libudev ;;
    libdbus-1.so.*)
      echo libdbus ;;
    libsystemd.so.*)
      echo libsystemd ;;
    libgio-2.0.so.*|libgobject-2.0.so.*|libglib-2.0.so.*|libgmodule-2.0.so.*)
      echo libglib ;;
    libfontconfig.so.*)
      echo libfontconfig ;;
    libfreetype.so.*)
      echo libfreetype ;;
    libharfbuzz.so.*)
      echo libharfbuzz ;;
    libfribidi.so.*)
      echo libfribidi ;;
    libexpat.so.*)
      echo libexpat ;;
    libz.so.*)
      echo libz ;;
    libSM.so.*)
      echo libsm ;;
    libICE.so.*)
      echo libice ;;
    libssl.so.3)
      echo libssl ;;
    libcrypto.so.3)
      echo libcrypto ;;
    *)
      return 1 ;;
  esac
}

apt_alt_package()
{
  case "$1" in
    libasound2t64) echo libasound2 ;;
    libasound2) echo libasound2t64 ;;
    libglib2.0-0t64) echo libglib2.0-0 ;;
    libglib2.0-0) echo libglib2.0-0t64 ;;
    libpipewire-0.3-0t64) echo libpipewire-0.3-0 ;;
    libpipewire-0.3-0) echo libpipewire-0.3-0t64 ;;
    libssl3t64) echo libssl3 ;;
    libssl3) echo libssl3t64 ;;
    *) return 1 ;;
  esac
}

# soname 對應到目前發行版要裝的套件。印出單一套件名；沒有對應回 1。
package_for_key()
{
  pk_family=$1
  pk_id=$2
  pk_ver=$3
  pk_key=$4
  pk_t64=0
  if [ "$pk_family" = apt ]; then
    if apt_uses_t64 "$pk_id" "$pk_ver"; then
      pk_t64=1
    fi
  fi
  case "$pk_family" in
    apt)
      case "$pk_key" in
        glibc) echo libc6 ;;
        libstdcxx) echo libstdc++6 ;;
        libgcc) echo libgcc-s1 ;;
        libgl) echo libgl1 ;;
        libegl) echo libegl1 ;;
        libglx) echo libglx0 ;;
        libgldispatch) echo libglvnd0 ;;
        libopengl) echo libopengl0 ;;
        libgles) echo libgles2 ;;
        libdrm) echo libdrm2 ;;
        libgbm) echo libgbm1 ;;
        libva|libva_other) echo libva2 ;;
        libva_drm) echo libva-drm2 ;;
        libva_x11) echo libva-x11-2 ;;
        libva_wayland) echo libva-wayland2 ;;
        libvdpau) echo libvdpau1 ;;
        libvulkan) echo libvulkan1 ;;
        libx11) echo libx11-6 ;;
        libx11_xcb) echo libx11-xcb1 ;;
        libxext) echo libxext6 ;;
        libxfixes) echo libxfixes3 ;;
        libxrender) echo libxrender1 ;;
        libxrandr) echo libxrandr2 ;;
        libxi) echo libxi6 ;;
        libxcursor) echo libxcursor1 ;;
        libxtst) echo libxtst6 ;;
        libxss) echo libxss1 ;;
        libxcomposite) echo libxcomposite1 ;;
        libxdamage) echo libxdamage1 ;;
        libxinerama) echo libxinerama1 ;;
        libxxf86vm) echo libxxf86vm1 ;;
        libxau) echo libxau6 ;;
        libxdmcp) echo libxdmcp6 ;;
        libxcb) echo libxcb1 ;;
        libxkbcommon) echo libxkbcommon0 ;;
        libxkbcommon_x11) echo libxkbcommon-x11-0 ;;
        libwayland_client) echo libwayland-client0 ;;
        libwayland_cursor) echo libwayland-cursor0 ;;
        libwayland_egl) echo libwayland-egl1 ;;
        libwayland_server) echo libwayland-server0 ;;
        libwayland_other) echo libwayland-client0 ;;
        libpulse|libpulse_other) echo libpulse0 ;;
        libpulse_mainloop_glib) echo libpulse-mainloop-glib0 ;;
        libasound)
          if [ "$pk_t64" = 1 ]; then echo libasound2t64; else echo libasound2; fi ;;
        libpipewire)
          if [ "$pk_t64" = 1 ]; then echo libpipewire-0.3-0t64; else echo libpipewire-0.3-0; fi ;;
        libudev) echo libudev1 ;;
        libdbus) echo libdbus-1-3 ;;
        libsystemd) echo libsystemd0 ;;
        libglib)
          if [ "$pk_t64" = 1 ]; then echo libglib2.0-0t64; else echo libglib2.0-0; fi ;;
        libfontconfig) echo libfontconfig1 ;;
        libfreetype) echo libfreetype6 ;;
        libharfbuzz) echo libharfbuzz0b ;;
        libfribidi) echo libfribidi0 ;;
        libexpat) echo libexpat1 ;;
        libz) echo zlib1g ;;
        libsm) echo libsm6 ;;
        libice) echo libice6 ;;
        libssl|libcrypto)
          if [ "$pk_t64" = 1 ]; then echo libssl3t64; else echo libssl3; fi ;;
        libxcb_ext_*)
          pk_ext=${pk_key#libxcb_ext_}
          case "$pk_ext" in
            icccm) echo libxcb-icccm4 ;;
            image) echo libxcb-image0 ;;
            keysyms) echo libxcb-keysyms1 ;;
            render-util) echo libxcb-render-util0 ;;
            util) echo libxcb-util1 ;;
            cursor) echo libxcb-cursor0 ;;
            dri2|dri3) echo "libxcb-${pk_ext}-0" ;;
            sync|xkb) echo "libxcb-${pk_ext}1" ;;
            *) echo "libxcb-${pk_ext}0" ;;
          esac ;;
        *) return 1 ;;
      esac ;;
    dnf)
      case "$pk_key" in
        glibc) echo glibc ;;
        libstdcxx) echo libstdc++ ;;
        libgcc) echo libgcc ;;
        libgl) echo mesa-libGL ;;
        libegl) echo mesa-libEGL ;;
        libglx) echo libglvnd-glx ;;
        libopengl) echo libglvnd-opengl ;;
        libgldispatch) echo libglvnd ;;
        libgles) echo mesa-libGLES ;;
        libdrm) echo libdrm ;;
        libgbm) echo mesa-libgbm ;;
        libva|libva_drm|libva_x11|libva_wayland|libva_other) echo libva ;;
        libvdpau) echo libvdpau ;;
        libvulkan) echo vulkan-loader ;;
        libx11) echo libX11 ;;
        libx11_xcb) echo libX11-xcb ;;
        libxext) echo libXext ;;
        libxfixes) echo libXfixes ;;
        libxrender) echo libXrender ;;
        libxrandr) echo libXrandr ;;
        libxi) echo libXi ;;
        libxcursor) echo libXcursor ;;
        libxtst) echo libXtst ;;
        libxss) echo libXScrnSaver ;;
        libxcomposite) echo libXcomposite ;;
        libxdamage) echo libXdamage ;;
        libxinerama) echo libXinerama ;;
        libxxf86vm) echo libXxf86vm ;;
        libxau) echo libXau ;;
        libxdmcp) echo libXdmcp ;;
        libxcb) echo libxcb ;;
        libxkbcommon) echo libxkbcommon ;;
        libxkbcommon_x11) echo libxkbcommon-x11 ;;
        libwayland_client|libwayland_other) echo libwayland-client ;;
        libwayland_cursor) echo libwayland-cursor ;;
        libwayland_egl) echo libwayland-egl ;;
        libwayland_server) echo libwayland-server ;;
        libpulse|libpulse_other|libpulse_mainloop_glib) echo pulseaudio-libs ;;
        libasound) echo alsa-lib ;;
        libpipewire) echo pipewire-libs ;;
        libudev|libsystemd) echo systemd-libs ;;
        libdbus) echo dbus-libs ;;
        libglib) echo glib2 ;;
        libfontconfig) echo fontconfig ;;
        libfreetype) echo freetype ;;
        libharfbuzz) echo harfbuzz ;;
        libfribidi) echo fribidi ;;
        libexpat) echo expat ;;
        libz) echo zlib-ng-compat ;;
        libsm) echo libSM ;;
        libice) echo libICE ;;
        libssl|libcrypto) echo openssl-libs ;;
        libxcb_ext_*)
          pk_ext=${pk_key#libxcb_ext_}
          case "$pk_ext" in
            icccm) echo xcb-util-wm ;;
            image) echo xcb-util-image ;;
            keysyms) echo xcb-util-keysyms ;;
            render-util) echo xcb-util-renderutil ;;
            util) echo xcb-util ;;
            cursor) echo xcb-util-cursor ;;
            *) echo libxcb ;;
          esac ;;
        *) return 1 ;;
      esac ;;
    pacman)
      case "$pk_key" in
        glibc) echo glibc ;;
        libstdcxx|libgcc) echo gcc-libs ;;
        libgl|libegl|libglx|libgldispatch|libopengl|libgles) echo libglvnd ;;
        libdrm) echo libdrm ;;
        libgbm) echo mesa ;;
        libva|libva_drm|libva_x11|libva_wayland|libva_other) echo libva ;;
        libvdpau) echo libvdpau ;;
        libvulkan) echo vulkan-icd-loader ;;
        libx11|libx11_xcb) echo libx11 ;;
        libxext) echo libxext ;;
        libxfixes) echo libxfixes ;;
        libxrender) echo libxrender ;;
        libxrandr) echo libxrandr ;;
        libxi) echo libxi ;;
        libxcursor) echo libxcursor ;;
        libxtst) echo libxtst ;;
        libxss) echo libxss ;;
        libxcomposite) echo libxcomposite ;;
        libxdamage) echo libxdamage ;;
        libxinerama) echo libxinerama ;;
        libxxf86vm) echo libxxf86vm ;;
        libxau) echo libxau ;;
        libxdmcp) echo libxdmcp ;;
        libxcb) echo libxcb ;;
        libxkbcommon) echo libxkbcommon ;;
        libxkbcommon_x11) echo libxkbcommon-x11 ;;
        libwayland_client|libwayland_cursor|libwayland_egl|libwayland_server|libwayland_other) echo wayland ;;
        libpulse|libpulse_other|libpulse_mainloop_glib) echo libpulse ;;
        libasound) echo alsa-lib ;;
        libpipewire) echo libpipewire ;;
        libudev|libsystemd) echo systemd-libs ;;
        libdbus) echo dbus ;;
        libglib) echo glib2 ;;
        libfontconfig) echo fontconfig ;;
        libfreetype) echo freetype2 ;;
        libharfbuzz) echo harfbuzz ;;
        libfribidi) echo fribidi ;;
        libexpat) echo expat ;;
        libz) echo zlib ;;
        libsm) echo libsm ;;
        libice) echo libice ;;
        libssl|libcrypto) echo openssl ;;
        libxcb_ext_*)
          pk_ext=${pk_key#libxcb_ext_}
          case "$pk_ext" in
            icccm) echo xcb-util-wm ;;
            image) echo xcb-util-image ;;
            keysyms) echo xcb-util-keysyms ;;
            render-util) echo xcb-util-renderutil ;;
            util) echo xcb-util ;;
            cursor) echo xcb-util-cursor ;;
            *) echo libxcb ;;
          esac ;;
        *) return 1 ;;
      esac ;;
    *)
      return 1 ;;
  esac
  return 0
}

package_for_soname()
{
  ps_key=$(soname_key "$4") || return 1
  package_for_key "$1" "$2" "$3" "$ps_key"
}

tool_package()
{
  tp_family=$1
  tp_cmd=$2
  case "$tp_cmd" in
    readelf) echo binutils ;;
    runuser|setpriv) echo util-linux ;;
    awk) echo gawk ;;
    comm) echo coreutils ;;
    find) echo findutils ;;
    grep) echo grep ;;
    sed) echo sed ;;
    ldd)
      case "$tp_family" in
        apt) echo libc-bin ;;
        dnf) echo glibc-common ;;
        pacman) echo glibc ;;
      esac ;;
    *) return 1 ;;
  esac
}

parse_missing_libs()
{
  LC_ALL=C sed -n 's/^[[:space:]]*\([^[:space:]]*\) => not found.*/\1/p' "$1" | LC_ALL=C sort -u
}

version_needs_list()
{
  LC_ALL=C awk '
    /Version needs section/ { in_needs = 1; next }
    in_needs && /Version (definition|symbols) section/ { in_needs = 0 }
    in_needs && /Name:[[:space:]]*GLIBC/ {
      v = $0
      sub(/.*Name:[[:space:]]*/, "", v)
      sub(/[[:space:]].*/, "", v)
      if (v ~ /^GLIBC(XX)?_[0-9]/ || v == "GLIBC_PRIVATE" || v ~ /^GLIBC_ABI_/)
        print v
    }
  ' "$1"
}

qml_log_has_error()
{
  grep -E -q 'is not installed|module .* not found' "$1"
}

is_elf()
{
  ie_magic=$(LC_ALL=C od -An -tx1 -N4 -- "$1" 2>/dev/null | tr -d ' \n')
  [ "$ie_magic" = "7f454c46" ]
}

cleanup()
{
  case "${WORK:-}" in
    /tmp/*|/var/tmp/*)
      if [ -n "${WORK:-}" ] && [ -d "$WORK" ] && [ ! -L "$WORK" ]; then
        rm -rf -- "$WORK" 2>/dev/null || true
      fi
      ;;
  esac
}

PASS=0
FAIL=0
SKIP=0

ok()
{
  PASS=$((PASS + 1))
  printf 'PASS %s\n' "$1"
}

bad()
{
  FAIL=$((FAIL + 1))
  printf 'FAIL %s\n' "$1"
}

skip()
{
  SKIP=$((SKIP + 1))
  printf 'SKIP %s\n' "$1"
}

finish()
{
  printf '== result: %s passed, %s failed, %s skipped\n' "$PASS" "$FAIL" "$SKIP"
  if [ "$FAIL" -gt 0 ]; then
    exit 1
  fi
  exit 0
}

show_log()
{
  tail -n "${2:-30}" "$1" 2>/dev/null | sed 's/^/    | /' || true
}

add_requested()
{
  [ -n "${1:-}" ] || return 0
  printf '%s\n' "$1" >> "$WORK/requested.raw"
}

installed_packages()
{
  case "$PKG_FAMILY" in
    apt)
      dpkg-query -W -f '${Package} ${Status}\n' 2>/dev/null \
        | awk '$2 == "install" && $3 == "ok" && $4 == "installed" { print $1 }' \
        | LC_ALL=C sort -u ;;
    dnf)
      rpm -qa --qf '%{NAME}\n' 2>/dev/null | LC_ALL=C sort -u ;;
    pacman)
      pacman -Qq 2>/dev/null | LC_ALL=C sort -u ;;
  esac
}

pick_test_user()
{
  for ptu_user in nobody daemon; do
    if id "$ptu_user" >/dev/null 2>&1; then
      ptu_uid=$(id -u "$ptu_user" 2>/dev/null || echo 0)
      if [ "$ptu_uid" != "0" ]; then
        echo "$ptu_user"
        return 0
      fi
    fi
  done
  return 1
}

run_as_user()
{
  if [ "${RUN_AS_KIND:-}" = runuser ]; then
    runuser -u "$TEST_USER" -- env \
      HOME="$USER_HOME" \
      XDG_CONFIG_HOME="$USER_CONFIG" \
      XDG_CACHE_HOME="$USER_CACHE" \
      XDG_DATA_HOME="$USER_DATA" \
      XDG_RUNTIME_DIR="$USER_RUNTIME" \
      TMPDIR="$USER_TMP" \
      APPDIR="$APP_DIR" \
      PATH="$PATH" \
      QT_QPA_PLATFORM=offscreen \
      SDL_VIDEODRIVER=offscreen \
      SDL_AUDIODRIVER=dummy \
      "$@"
  else
    setpriv --reuid="$TEST_UID" --regid="$TEST_GID" --clear-groups -- env \
      HOME="$USER_HOME" \
      XDG_CONFIG_HOME="$USER_CONFIG" \
      XDG_CACHE_HOME="$USER_CACHE" \
      XDG_DATA_HOME="$USER_DATA" \
      XDG_RUNTIME_DIR="$USER_RUNTIME" \
      TMPDIR="$USER_TMP" \
      APPDIR="$APP_DIR" \
      PATH="$PATH" \
      QT_QPA_PLATFORM=offscreen \
      SDL_VIDEODRIVER=offscreen \
      SDL_AUDIODRIVER=dummy \
      "$@"
  fi
}

main()
{
  APPIMAGE=${1:-}
  EXPECTED_VERSION=${EXPECTED_VERSION:-}
  if [ -z "$APPIMAGE" ] || [ ! -f "$APPIMAGE" ] || [ ! -r "$APPIMAGE" ] || [ ! -s "$APPIMAGE" ]; then
    echo "usage: test_appimage_container.sh <AppImage inside container> (EXPECTED_VERSION required)" >&2
    exit 2
  fi
  if [ -z "$EXPECTED_VERSION" ]; then
    echo "error: EXPECTED_VERSION is required" >&2
    exit 2
  fi
  if [ ! -e /run/.containerenv ] && [ ! -e /.dockerenv ]; then
    echo "refusing to run outside a container" >&2
    exit 2
  fi
  if [ "$(id -u)" -ne 0 ]; then
    echo "run as root inside the container" >&2
    exit 2
  fi

  for tool in find sort od tr sed grep ldd mktemp timeout chown cp chmod mkdir rm id head tail; do
    if ! command -v "$tool" >/dev/null 2>&1; then
      echo "error: required base tool not found in the container: $tool" >&2
      exit 2
    fi
  done

  DISTRO_ID=unknown
  DISTRO_VERSION=unknown
  DISTRO_LIKE=
  if [ -r /etc/os-release ]; then
    DISTRO_ID=$(sed -n 's/^ID=//p' /etc/os-release | head -n 1 | tr -d '"' | tr -d "'")
    DISTRO_VERSION=$(sed -n 's/^VERSION_ID=//p' /etc/os-release | head -n 1 | tr -d '"' | tr -d "'")
    DISTRO_LIKE=$(sed -n 's/^ID_LIKE=//p' /etc/os-release | head -n 1 | tr -d '"' | tr -d "'")
  fi
  if ! PKG_FAMILY=$(pkg_family_for_id "$DISTRO_ID" "$DISTRO_LIKE"); then
    echo "error: unsupported distribution: ID=$DISTRO_ID ID_LIKE=$DISTRO_LIKE" >&2
    exit 2
  fi
  case "$PKG_FAMILY" in
    apt)
      for tool in apt-get dpkg-query apt-cache; do
        command -v "$tool" >/dev/null 2>&1 || { echo "error: missing package tool: $tool" >&2; exit 2; }
      done ;;
    dnf)
      for tool in dnf rpm; do
        command -v "$tool" >/dev/null 2>&1 || { echo "error: missing package tool: $tool" >&2; exit 2; }
      done ;;
    pacman)
      command -v pacman >/dev/null 2>&1 || { echo "error: missing package tool: pacman" >&2; exit 2; } ;;
  esac

  echo "== environment"
  echo "    distro: $DISTRO_ID $DISTRO_VERSION (package family: $PKG_FAMILY)"
  echo "    expected version: $EXPECTED_VERSION"
  echo "    appimage: $APPIMAGE"

  WORK=$(mktemp -d) || { echo "error: mktemp failed" >&2; exit 2; }
  trap cleanup 0
  ROOT=$WORK/extract/squashfs-root
  APP_DIR=$ROOT

  echo "== 1. extract AppImage with --appimage-extract (no FUSE)"
  if ! cp -- "$APPIMAGE" "$WORK/client.AppImage" >/dev/null 2>&1; then
    bad "copy AppImage into the container temp directory"
    finish
  fi
  chmod 755 "$WORK/client.AppImage" || true
  mkdir -p "$WORK/extract" || true
  if ( cd "$WORK/extract" && timeout -k 10 120 "$WORK/client.AppImage" --appimage-extract ) >"$WORK/extract.log" 2>&1; then
    ok "AppImage --appimage-extract exits 0"
  else
    bad "AppImage --appimage-extract exits 0"
    show_log "$WORK/extract.log"
    finish
  fi
  if [ -x "$ROOT/AppRun" ]; then
    ok "extracted AppRun is executable"
  else
    bad "extracted AppRun is executable"
    show_log "$WORK/extract.log"
    finish
  fi

  echo "== 2. collect ELF files"
  find "$ROOT" -type f | LC_ALL=C sort > "$WORK/files"
  : > "$WORK/elfs"
  ELF_COUNT=0
  while IFS= read -r elf_path; do
    [ -n "$elf_path" ] || continue
    if is_elf "$elf_path"; then
      printf '%s\n' "$elf_path" >> "$WORK/elfs"
      ELF_COUNT=$((ELF_COUNT + 1))
    fi
  done < "$WORK/files"
  if [ "$ELF_COUNT" -gt 0 ]; then
    ok "found $ELF_COUNT ELF file(s) in the AppImage"
  else
    bad "found ELF files in the AppImage"
    finish
  fi

  echo "== 3. discover missing system libraries with ldd"
  : > "$WORK/requested.raw"
  MISSING_COUNT=0
  while IFS= read -r elf_path; do
    [ -n "$elf_path" ] || continue
    rel=${elf_path#"$ROOT"/}
    LC_ALL=C ldd "$elf_path" > "$WORK/ldd.out" 2>&1
    ldd_rc=$?
    parse_missing_libs "$WORK/ldd.out" > "$WORK/missing.one"
    if [ -s "$WORK/missing.one" ]; then
      while IFS= read -r soname; do
        [ -n "$soname" ] || continue
        MISSING_COUNT=$((MISSING_COUNT + 1))
        base=${soname##*/}
        if pkg=$(package_for_soname "$PKG_FAMILY" "$DISTRO_ID" "$DISTRO_VERSION" "$base"); then
          add_requested "$pkg"
          ok "LDD $rel: $base not found -> allowed system library ($pkg)"
        else
          bad "LDD $rel: $base not found and not on the system allowlist"
        fi
      done < "$WORK/missing.one"
    elif [ "$ldd_rc" -ne 0 ]; then
      if grep -E -q 'statically linked|not a dynamic executable' "$WORK/ldd.out"; then
        :
      else
        bad "LDD $rel: ldd failed (rc $ldd_rc)"
        show_log "$WORK/ldd.out" 5
      fi
    fi
  done < "$WORK/elfs"
  if [ "$MISSING_COUNT" -eq 0 ]; then
    ok "ldd found no missing libraries before installing packages"
  fi
  if [ "$FAIL" -gt 0 ]; then
    echo "== packages requested: (skipped: dependency discovery failed)"
    finish
  fi

  echo "== 4. install packages needed by this test only"
  for tool in readelf awk comm; do
    if ! command -v "$tool" >/dev/null 2>&1; then
      if pkg=$(tool_package "$PKG_FAMILY" "$tool"); then
        add_requested "$pkg"
      else
        bad "required test command missing and no package mapping: $tool"
      fi
    fi
  done
  if ! command -v runuser >/dev/null 2>&1 && ! command -v setpriv >/dev/null 2>&1; then
    add_requested "$(tool_package "$PKG_FAMILY" runuser)"
  fi
  LC_ALL=C sort -u "$WORK/requested.raw" > "$WORK/requested" 2>/dev/null || : > "$WORK/requested"
  echo "    requested packages:"
  if [ -s "$WORK/requested" ]; then
    sed 's/^/      /' "$WORK/requested"
  else
    echo "      (none)"
  fi
  if [ -s "$WORK/requested" ]; then
    installed_packages > "$WORK/pkgs-before"
    PKGS=$(tr '\n' ' ' < "$WORK/requested")
    install_rc=0
    case "$PKG_FAMILY" in
      apt)
        export DEBIAN_FRONTEND=noninteractive
        apt-get update -qq > "$WORK/pkg.log" 2>&1 || install_rc=$?
        if [ "$install_rc" -eq 0 ]; then
          # t64 過渡期的套件名以實際 apt 提供的為準，另一個名稱當備援。
          : > "$WORK/requested.resolved.raw"
          while IFS= read -r req_pkg; do
            [ -n "$req_pkg" ] || continue
            resolved_pkg=$req_pkg
            if ! apt-cache pkgnames "$req_pkg" 2>/dev/null | grep -F -x -q -- "$req_pkg"; then
              if alt_pkg=$(apt_alt_package "$req_pkg"); then
                if apt-cache pkgnames "$alt_pkg" 2>/dev/null | grep -F -x -q -- "$alt_pkg"; then
                  resolved_pkg=$alt_pkg
                fi
              fi
            fi
            printf '%s\n' "$resolved_pkg" >> "$WORK/requested.resolved.raw"
          done < "$WORK/requested"
          LC_ALL=C sort -u "$WORK/requested.resolved.raw" > "$WORK/requested.resolved"
          echo "    resolved apt packages:"
          sed 's/^/      /' "$WORK/requested.resolved"
          PKGS=$(tr '\n' ' ' < "$WORK/requested.resolved")
          # shellcheck disable=SC2086
          apt-get install -y --no-install-recommends $PKGS >> "$WORK/pkg.log" 2>&1 || install_rc=$?
        fi ;;
      dnf)
        # shellcheck disable=SC2086
        dnf install -y --setopt=install_weak_deps=False $PKGS > "$WORK/pkg.log" 2>&1 || install_rc=$? ;;
      pacman)
        # shellcheck disable=SC2086
        pacman -Sy --needed --noconfirm $PKGS > "$WORK/pkg.log" 2>&1 || install_rc=$? ;;
    esac
    installed_packages > "$WORK/pkgs-after"
    if [ -s "$WORK/pkgs-before" ] && [ -s "$WORK/pkgs-after" ]; then
      LC_ALL=C comm -13 "$WORK/pkgs-before" "$WORK/pkgs-after" > "$WORK/pkgs-new"
    else
      : > "$WORK/pkgs-new"
    fi
    echo "    newly installed packages:"
    if [ -s "$WORK/pkgs-new" ]; then
      sed 's/^/      /' "$WORK/pkgs-new"
    else
      echo "      (none)"
    fi
    if [ "$install_rc" -ne 0 ]; then
      bad "package installation exited 0"
      show_log "$WORK/pkg.log" 30
      finish
    fi
    ok "installed packages needed by the test"
  else
    echo "    newly installed packages: (none)"
    ok "no packages needed installation"
  fi

  for tool in readelf awk comm; do
    if ! command -v "$tool" >/dev/null 2>&1; then
      bad "required test command still missing after install: $tool"
    fi
  done
  if ! command -v runuser >/dev/null 2>&1 && ! command -v setpriv >/dev/null 2>&1; then
    bad "no runuser or setpriv available to run as a non-root user"
  fi
  if [ "$FAIL" -gt 0 ]; then
    finish
  fi

  echo "== 5. verify every ELF has no missing libraries"
  VERIFY_BAD=0
  while IFS= read -r elf_path; do
    [ -n "$elf_path" ] || continue
    rel=${elf_path#"$ROOT"/}
    LC_ALL=C ldd "$elf_path" > "$WORK/ldd.out" 2>&1
    ldd_rc=$?
    parse_missing_libs "$WORK/ldd.out" > "$WORK/missing.one"
    if [ -s "$WORK/missing.one" ]; then
      while IFS= read -r soname; do
        [ -n "$soname" ] || continue
        bad "LDD $rel: $soname still not found after installing packages"
        VERIFY_BAD=1
      done < "$WORK/missing.one"
    elif [ "$ldd_rc" -ne 0 ] && ! grep -E -q 'statically linked|not a dynamic executable' "$WORK/ldd.out"; then
      bad "LDD $rel: ldd failed (rc $ldd_rc)"
      show_log "$WORK/ldd.out" 5
      VERIFY_BAD=1
    else
      ok "LDD $rel: no not found libraries"
    fi
  done < "$WORK/elfs"
  if [ "$VERIFY_BAD" -eq 0 ]; then
    ok "all $ELF_COUNT ELF file(s) resolve every dependency with ldd"
  fi

  echo "== 6. GLIBC/GLIBCXX required versions (max GLIBC $MAX_GLIBC, max GLIBCXX $MAX_GLIBCXX)"
  overall_glibc=-
  overall_glibcxx=-
  c_bad=0
  while IFS= read -r elf_path; do
    [ -n "$elf_path" ] || continue
    rel=${elf_path#"$ROOT"/}
    if ! readelf -V -- "$elf_path" > "$WORK/readelf.ver" 2> "$WORK/readelf.err"; then
      bad "readelf -V $rel"
      c_bad=1
      show_log "$WORK/readelf.err" 10
      continue
    fi
    version_needs_list "$WORK/readelf.ver" > "$WORK/versions"
    file_glibc=-
    file_glibcxx=-
    file_bad=0
    while IFS= read -r ver; do
      [ -n "$ver" ] || continue
      case "$ver" in
        GLIBC_PRIVATE)
          bad "GLIBC $rel: GLIBC_PRIVATE is required"
          file_bad=1
          c_bad=1 ;;
        GLIBC_ABI_*)
          bad "GLIBC $rel: $ver requires a newer glibc than $MAX_GLIBC"
          file_bad=1
          c_bad=1 ;;
        GLIBC_*)
          v=${ver#GLIBC_}
          if version_gt "$v" "$MAX_GLIBC"; then
            bad "GLIBC $rel: $ver > $MAX_GLIBC"
            file_bad=1
            c_bad=1
          elif [ "$file_glibc" = - ] || version_gt "$v" "$file_glibc"; then
            file_glibc=$v
          fi ;;
        GLIBCXX_*)
          v=${ver#GLIBCXX_}
          if version_gt "$v" "$MAX_GLIBCXX"; then
            bad "GLIBCXX $rel: $ver > $MAX_GLIBCXX"
            file_bad=1
            c_bad=1
          elif [ "$file_glibcxx" = - ] || version_gt "$v" "$file_glibcxx"; then
            file_glibcxx=$v
          fi ;;
      esac
    done < "$WORK/versions"
    if [ "$file_bad" -eq 0 ]; then
      ok "ELF $rel: GLIBC max $file_glibc, GLIBCXX max $file_glibcxx"
    fi
    if [ "$file_glibc" != - ] && { [ "$overall_glibc" = - ] || version_gt "$file_glibc" "$overall_glibc"; }; then
      overall_glibc=$file_glibc
    fi
    if [ "$file_glibcxx" != - ] && { [ "$overall_glibcxx" = - ] || version_gt "$file_glibcxx" "$overall_glibcxx"; }; then
      overall_glibcxx=$file_glibcxx
    fi
  done < "$WORK/elfs"
  if [ "$c_bad" -eq 0 ]; then
    ok "overall GLIBC max $overall_glibc <= $MAX_GLIBC, GLIBCXX max $overall_glibcxx <= $MAX_GLIBCXX"
  fi

  echo "== 7. run --version and --help twice each as a non-root user"
  if ! TEST_USER=$(pick_test_user); then
    bad "found an unprivileged user in the container"
    finish
  fi
  TEST_UID=$(id -u "$TEST_USER")
  TEST_GID=$(id -g "$TEST_USER")
  if [ "$TEST_UID" -eq 0 ]; then
    bad "test user $TEST_USER has nonzero uid"
    finish
  fi
  if command -v runuser >/dev/null 2>&1; then
    RUN_AS_KIND=runuser
  elif command -v setpriv >/dev/null 2>&1; then
    RUN_AS_KIND=setpriv
  else
    bad "runuser or setpriv available"
    finish
  fi
  USER_HOME=$WORK/home
  USER_CONFIG=$WORK/xdg-config
  USER_CACHE=$WORK/xdg-cache
  USER_DATA=$WORK/xdg-data
  USER_RUNTIME=$WORK/run
  USER_TMP=$WORK/tmp
  mkdir -p "$USER_HOME" "$USER_CONFIG" "$USER_CACHE" "$USER_DATA" "$USER_RUNTIME" "$USER_TMP"
  chmod 755 "$WORK" "$WORK/extract"
  chmod 700 "$USER_RUNTIME" "$USER_HOME" "$USER_TMP"
  chown -R "$TEST_UID:$TEST_GID" "$ROOT" "$USER_HOME" "$USER_CONFIG" "$USER_CACHE" "$USER_DATA" "$USER_RUNTIME" "$USER_TMP"
  seen_uid=$(run_as_user id -u 2>/dev/null || true)
  if [ "$seen_uid" = "$TEST_UID" ] && [ "$seen_uid" != 0 ]; then
    ok "test commands run as $TEST_USER (uid $seen_uid, not root)"
  else
    bad "test commands run as $TEST_USER (got uid '$seen_uid', expected $TEST_UID)"
  fi

  for arg in --version --help; do
    arg_name=${arg#--}
    i=1
    while [ "$i" -le 2 ]; do
      out_base=$WORK/$arg_name.$i
      if run_as_user "$APP_DIR/AppRun" "$arg" > "$out_base.out" 2> "$out_base.err"; then
        cmd_rc=0
      else
        cmd_rc=$?
      fi
      if [ "$cmd_rc" -ne 0 ]; then
        bad "$arg run $i exits 0 as $TEST_USER (rc $cmd_rc)"
        show_log "$out_base.out" 10
        show_log "$out_base.err" 10
      elif [ "$arg" = "--version" ]; then
        if grep -F -x -q "VipleStream $EXPECTED_VERSION" "$out_base.out"; then
          ok "$arg run $i exits 0 and reports VipleStream $EXPECTED_VERSION as $TEST_USER"
        else
          bad "$arg run $i reports VipleStream $EXPECTED_VERSION (got: $(head -n 1 "$out_base.out" 2>/dev/null || true))"
          show_log "$out_base.err" 10
        fi
      else
        if [ -s "$out_base.out" ]; then
          ok "$arg run $i exits 0 and prints help as $TEST_USER"
        else
          bad "$arg run $i exits 0 and prints help"
        fi
      fi
      i=$((i + 1))
    done
  done

  echo "== 8. start main interface offscreen for 10 seconds as a non-root user"
  if run_as_user timeout -k 5 10 "$APP_DIR/AppRun" > "$WORK/ui.out" 2> "$WORK/ui.err"; then
    ui_rc=0
  else
    ui_rc=$?
  fi
  cat "$WORK/ui.out" "$WORK/ui.err" > "$WORK/ui.log" 2>/dev/null || true
  if [ "$ui_rc" -eq 124 ]; then
    ok "main UI stayed alive for 10s with QT_QPA_PLATFORM=offscreen as $TEST_USER"
  else
    bad "main UI stayed alive for 10s with QT_QPA_PLATFORM=offscreen (rc $ui_rc, expected timeout rc 124)"
    show_log "$WORK/ui.log" 30
  fi
  if qml_log_has_error "$WORK/ui.log"; then
    bad "QML output has no 'is not installed' or 'module ... not found'"
    grep -E 'is not installed|module .* not found' "$WORK/ui.log" | head -n 20 | sed 's/^/    | /'
  else
    ok "QML output has no 'is not installed' or 'module ... not found'"
  fi

  finish
}

if [ "${PORTABLE_CLIENT_TEST_LIB:-0}" != "1" ]; then
  main "$@"
fi
