#!/usr/bin/env bash
# VipleStream — 容器內腳本 test_appimage_container.sh 的離線邏輯單元測試。
# 不跑容器、不需要 root／Qt／SDL／網路：只載入腳本裡的判斷函式，測版號比較、
# 白名單比對、各發行版套件對應、ldd／readelf 輸出解析與 QML 錯誤比對。
# 保持純 LF 換行。
set -u
export LC_ALL=C

SCRIPT_DIR=$(CDPATH= cd -P -- "$(dirname -- "$0")" && pwd) || exit 2
INNER=$SCRIPT_DIR/test_appimage_container.sh
if [[ ! -f "$INNER" ]]; then
  echo "error: test_appimage_container.sh not found" >&2
  exit 2
fi

PASS=0
FAIL=0
ok() {
  PASS=$((PASS + 1))
  printf 'PASS %s\n' "$1"
}
bad() {
  FAIL=$((FAIL + 1))
  printf 'FAIL %s\n' "$1"
}
check() {
  c_desc=$1
  shift
  if "$@"; then ok "$c_desc"; else bad "$c_desc"; fi
}
expect_rc() {
  e_desc=$1
  e_want=$2
  e_got=$3
  if [[ "$e_want" == "$e_got" ]]; then
    ok "$e_desc (rc $e_got)"
  else
    bad "$e_desc (rc $e_got, expected $e_want)"
  fi
}
expect_eq() {
  e_desc=$1
  e_want=$2
  e_got=$3
  if [[ "$e_want" == "$e_got" ]]; then
    ok "$e_desc"
  else
    bad "$e_desc (got '$e_got', expected '$e_want')"
  fi
}

WORK=$(mktemp -d) || exit 2
cleanup() {
  rm -rf -- "$WORK" || true
}
trap cleanup EXIT

PORTABLE_CLIENT_TEST_LIB=1 . "$INNER"

echo "== 1. version comparison"
rc=0; version_gt 2.36 2.35 || rc=$?
expect_rc "2.36 > 2.35" 0 "$rc"
rc=0; version_gt 2.35 2.36 || rc=$?
expect_rc "2.35 > 2.36 is false" 1 "$rc"
rc=0; version_gt 2.35 2.35 || rc=$?
expect_rc "2.35 > 2.35 is false" 1 "$rc"
rc=0; version_gt 3.4.30 3.4.29 || rc=$?
expect_rc "3.4.30 > 3.4.29" 0 "$rc"
rc=0; version_gt 3.4.29 3.4.29 || rc=$?
expect_rc "3.4.29 > 3.4.29 is false" 1 "$rc"
rc=0; version_gt 2.9 2.35 || rc=$?
expect_rc "2.9 > 2.35 is false (numeric, not lexical)" 1 "$rc"
rc=0; version_gt 2.35 2.9 || rc=$?
expect_rc "2.35 > 2.9" 0 "$rc"
rc=0; version_gt 3.4.100 3.4.29 || rc=$?
expect_rc "3.4.100 > 3.4.29" 0 "$rc"
rc=0; version_gt 2.35.0.1 2.35 || rc=$?
expect_rc "2.35.0.1 > 2.35" 0 "$rc"
rc=0; version_gt 2.35 2.35.0 || rc=$?
expect_rc "2.35 > 2.35.0 is false" 1 "$rc"
rc=0; version_gt 02.035 2.35 || rc=$?
expect_rc "leading zeros compare numerically" 1 "$rc"
rc=0; version_gt 2.x 2.35 || rc=$?
expect_rc "non-numeric version returns 2" 2 "$rc"
expect_eq "max GLIBC baseline is 2.35" "2.35" "$MAX_GLIBC"
expect_eq "max GLIBCXX baseline is 3.4.29" "3.4.29" "$MAX_GLIBCXX"

echo "== 2. package family and t64 selection"
expect_eq "ubuntu family is apt" "apt" "$(pkg_family_for_id ubuntu '')"
expect_eq "debian family is apt" "apt" "$(pkg_family_for_id debian '')"
expect_eq "fedora family is dnf" "dnf" "$(pkg_family_for_id fedora '')"
expect_eq "arch family is pacman" "pacman" "$(pkg_family_for_id archlinux '')"
expect_eq "ID_LIKE debian maps to apt" "apt" "$(pkg_family_for_id unknown debian)"
expect_eq "ID_LIKE rhel fedora maps to dnf" "dnf" "$(pkg_family_for_id unknown 'rhel fedora')"
expect_eq "ID_LIKE arch maps to pacman" "pacman" "$(pkg_family_for_id unknown arch)"
rc=0; pkg_family_for_id unknown '' >/dev/null || rc=$?
expect_rc "unknown distribution has no package family" 1 "$rc"
for spec in "ubuntu 22.04 1" "ubuntu 24.04 0" "ubuntu 26.04 0" "debian 12 1" "debian 13 0"; do
  set -- $spec
  rc=0; apt_uses_t64 "$1" "$2" || rc=$?
  expect_rc "$1 $2 t64 flag is $3" "$3" "$rc"
done

echo "== 3. system library whitelist matching"
expect_key() {
  local soname=$1 want=$2 got rc=0
  got=$(soname_key "$soname") || rc=$?
  if [[ $rc -eq 0 && "$got" == "$want" ]]; then
    ok "whitelist accepts $soname -> $want"
  else
    bad "whitelist $soname (rc=$rc, got '$got', expected '$want')"
  fi
}
reject_key() {
  local soname=$1 rc=0
  soname_key "$soname" >/dev/null 2>&1 || rc=$?
  expect_rc "whitelist rejects $soname" 1 "$rc"
}
expect_key libc.so.6 glibc
expect_key libmvec.so.1 glibc
expect_key ld-linux-x86-64.so.2 glibc
expect_key libstdc++.so.6 libstdcxx
expect_key libgcc_s.so.1 libgcc
expect_key libGL.so.1 libgl
expect_key libEGL.so.1 libegl
expect_key libGLX.so.0 libglx
expect_key libGLdispatch.so.0 libgldispatch
expect_key libOpenGL.so.0 libopengl
expect_key libGLESv2.so.2 libgles
expect_key libdrm.so.2 libdrm
expect_key libgbm.so.1 libgbm
expect_key libva.so.2 libva
expect_key libva-drm.so.2 libva_drm
expect_key libva-x11.so.2 libva_x11
expect_key libvdpau.so.1 libvdpau
expect_key libvulkan.so.1 libvulkan
expect_key libX11.so.6 libx11
expect_key libX11-xcb.so.1 libx11_xcb
expect_key libXfixes.so.3 libxfixes
expect_key libXrandr.so.2 libxrandr
expect_key libxcb.so.1 libxcb
expect_key libxcb-shm.so.0 libxcb_ext_shm
expect_key libxcb-icccm.so.4 libxcb_ext_icccm
expect_key libxcb-render-util.so.0 libxcb_ext_render-util
expect_key libxkbcommon.so.0 libxkbcommon
expect_key libxkbcommon-x11.so.0 libxkbcommon_x11
expect_key libwayland-client.so.0 libwayland_client
expect_key libwayland-egl.so.1 libwayland_egl
expect_key libpulse.so.0 libpulse
expect_key libpulse-mainloop-glib.so.0 libpulse_mainloop_glib
expect_key libasound.so.2 libasound
expect_key libpipewire-0.3.so.0 libpipewire
expect_key libudev.so.1 libudev
expect_key libdbus-1.so.3 libdbus
expect_key libsystemd.so.0 libsystemd
expect_key libgio-2.0.so.0 libglib
expect_key libglib-2.0.so.0 libglib
expect_key libfontconfig.so.1 libfontconfig
expect_key libfreetype.so.6 libfreetype
expect_key libharfbuzz.so.0 libharfbuzz
expect_key libfribidi.so.0 libfribidi
expect_key libexpat.so.1 libexpat
expect_key libz.so.1 libz
expect_key libSM.so.6 libsm
expect_key libICE.so.6 libice
expect_key libssl.so.3 libssl
expect_key libcrypto.so.3 libcrypto
reject_key libQt6Core.so.6
reject_key libavcodec.so.62
reject_key libSDL2-2.0.so.0
reject_key libplacebo.so.360
reject_key libdav1d.so.7
reject_key libopus.so.0
reject_key libGLX_nvidia.so.0
reject_key libcuda.so.1
reject_key libssl.so.1.1
reject_key libcrypto.so.1.1
reject_key libXxf86dga.so.1

echo "== 4. per-distribution package mapping"
pkg_is() {
  local family=$1 id=$2 ver=$3 soname=$4 want=$5 got rc=0
  got=$(package_for_soname "$family" "$id" "$ver" "$soname") || rc=$?
  if [[ $rc -eq 0 && "$got" == "$want" ]]; then
    ok "$id $ver $soname -> $want"
  else
    bad "$id $ver $soname (rc=$rc, got '$got', expected '$want')"
  fi
}
pkg_is apt ubuntu 22.04 libGL.so.1 libgl1
pkg_is apt ubuntu 22.04 libEGL.so.1 libegl1
pkg_is apt ubuntu 22.04 libdrm.so.2 libdrm2
pkg_is apt ubuntu 22.04 libX11.so.6 libx11-6
pkg_is apt ubuntu 22.04 libX11-xcb.so.1 libx11-xcb1
pkg_is apt ubuntu 22.04 libxcb-shm.so.0 libxcb-shm0
pkg_is apt ubuntu 22.04 libxcb-icccm.so.4 libxcb-icccm4
pkg_is apt ubuntu 22.04 libxcb-dri2.so.0 libxcb-dri2-0
pkg_is apt ubuntu 22.04 libxcb-render-util.so.0 libxcb-render-util0
pkg_is apt ubuntu 22.04 libxcb-xkb.so.1 libxcb-xkb1
pkg_is apt ubuntu 22.04 libxkbcommon-x11.so.0 libxkbcommon-x11-0
pkg_is apt ubuntu 22.04 libasound.so.2 libasound2
pkg_is apt ubuntu 22.04 libglib-2.0.so.0 libglib2.0-0
pkg_is apt ubuntu 22.04 libpipewire-0.3.so.0 libpipewire-0.3-0
pkg_is apt ubuntu 22.04 libssl.so.3 libssl3
pkg_is apt ubuntu 24.04 libasound.so.2 libasound2t64
pkg_is apt ubuntu 24.04 libglib-2.0.so.0 libglib2.0-0t64
pkg_is apt ubuntu 24.04 libpipewire-0.3.so.0 libpipewire-0.3-0t64
pkg_is apt ubuntu 24.04 libssl.so.3 libssl3t64
pkg_is apt ubuntu 24.04 libGL.so.1 libgl1
pkg_is apt ubuntu 26.04 libasound.so.2 libasound2t64
pkg_is apt ubuntu 26.04 libssl.so.3 libssl3t64
pkg_is apt ubuntu 26.04 libglib-2.0.so.0 libglib2.0-0t64
pkg_is apt debian 12 libasound.so.2 libasound2
pkg_is apt debian 12 libglib-2.0.so.0 libglib2.0-0
pkg_is apt debian 12 libpipewire-0.3.so.0 libpipewire-0.3-0
pkg_is apt debian 12 libssl.so.3 libssl3
pkg_is apt debian 13 libasound.so.2 libasound2t64
pkg_is apt debian 13 libglib-2.0.so.0 libglib2.0-0t64
pkg_is apt debian 13 libpipewire-0.3.so.0 libpipewire-0.3-0t64
pkg_is apt debian 13 libssl.so.3 libssl3t64
pkg_is apt debian 13 libvulkan.so.1 libvulkan1
pkg_is dnf fedora 43 libGL.so.1 mesa-libGL
pkg_is dnf fedora 43 libEGL.so.1 mesa-libEGL
pkg_is dnf fedora 43 libGLX.so.0 libglvnd-glx
pkg_is dnf fedora 43 libOpenGL.so.0 libglvnd-opengl
pkg_is dnf fedora 43 libdrm.so.2 libdrm
pkg_is dnf fedora 43 libgbm.so.1 mesa-libgbm
pkg_is dnf fedora 43 libva.so.2 libva
pkg_is dnf fedora 43 libvdpau.so.1 libvdpau
pkg_is dnf fedora 43 libvulkan.so.1 vulkan-loader
pkg_is dnf fedora 43 libX11.so.6 libX11
pkg_is dnf fedora 43 libX11-xcb.so.1 libX11-xcb
pkg_is dnf fedora 43 libXss.so.1 libXScrnSaver
pkg_is dnf fedora 43 libxcb.so.1 libxcb
pkg_is dnf fedora 43 libxcb-shm.so.0 libxcb
pkg_is dnf fedora 43 libxcb-icccm.so.4 xcb-util-wm
pkg_is dnf fedora 43 libxcb-cursor.so.0 xcb-util-cursor
pkg_is dnf fedora 43 libxkbcommon-x11.so.0 libxkbcommon-x11
pkg_is dnf fedora 43 libwayland-client.so.0 libwayland-client
pkg_is dnf fedora 43 libpulse.so.0 pulseaudio-libs
pkg_is dnf fedora 43 libasound.so.2 alsa-lib
pkg_is dnf fedora 43 libpipewire-0.3.so.0 pipewire-libs
pkg_is dnf fedora 43 libsystemd.so.0 systemd-libs
pkg_is dnf fedora 43 libdbus-1.so.3 dbus-libs
pkg_is dnf fedora 43 libglib-2.0.so.0 glib2
pkg_is dnf fedora 43 libfreetype.so.6 freetype
pkg_is dnf fedora 43 libz.so.1 zlib-ng-compat
pkg_is dnf fedora 43 libssl.so.3 openssl-libs
pkg_is pacman archlinux rolling libGL.so.1 libglvnd
pkg_is pacman archlinux rolling libEGL.so.1 libglvnd
pkg_is pacman archlinux rolling libdrm.so.2 libdrm
pkg_is pacman archlinux rolling libgbm.so.1 mesa
pkg_is pacman archlinux rolling libva-drm.so.2 libva
pkg_is pacman archlinux rolling libvulkan.so.1 vulkan-icd-loader
pkg_is pacman archlinux rolling libX11.so.6 libx11
pkg_is pacman archlinux rolling libX11-xcb.so.1 libx11
pkg_is pacman archlinux rolling libxcb.so.1 libxcb
pkg_is pacman archlinux rolling libxcb-shm.so.0 libxcb
pkg_is pacman archlinux rolling libxcb-icccm.so.4 xcb-util-wm
pkg_is pacman archlinux rolling libxkbcommon.so.0 libxkbcommon
pkg_is pacman archlinux rolling libwayland-client.so.0 wayland
pkg_is pacman archlinux rolling libpulse.so.0 libpulse
pkg_is pacman archlinux rolling libasound.so.2 alsa-lib
pkg_is pacman archlinux rolling libpipewire-0.3.so.0 libpipewire
pkg_is pacman archlinux rolling libudev.so.1 systemd-libs
pkg_is pacman archlinux rolling libdbus-1.so.3 dbus
pkg_is pacman archlinux rolling libglib-2.0.so.0 glib2
pkg_is pacman archlinux rolling libfreetype.so.6 freetype2
pkg_is pacman archlinux rolling libssl.so.3 openssl
rc=0; package_for_soname apt ubuntu 22.04 libQt6Core.so.6 >/dev/null 2>&1 || rc=$?
expect_rc "no package mapping for bundled libQt6Core.so.6" 1 "$rc"
rc=0; package_for_soname dnf fedora 43 libavcodec.so.62 >/dev/null 2>&1 || rc=$?
expect_rc "no package mapping for bundled libavcodec.so.62" 1 "$rc"
expect_eq "apt t64 alternative for libssl3t64" "libssl3" "$(apt_alt_package libssl3t64)"
expect_eq "apt t64 alternative for libasound2" "libasound2t64" "$(apt_alt_package libasound2)"
rc=0; apt_alt_package glibc >/dev/null 2>&1 || rc=$?
expect_rc "apt has no alternative name for glibc" 1 "$rc"
all_samples="libc.so.6 libm.so.6 libmvec.so.1 libdl.so.2 libpthread.so.0 librt.so.1 libresolv.so.2 libutil.so.1 libanl.so.1 libnsl.so.1 libnss_dns.so.2 ld-linux-x86-64.so.2 libstdc++.so.6 libgcc_s.so.1 libGL.so.1 libEGL.so.1 libGLX.so.0 libGLdispatch.so.0 libOpenGL.so.0 libGLESv2.so.2 libdrm.so.2 libgbm.so.1 libva.so.2 libva-drm.so.2 libva-x11.so.2 libva-wayland.so.2 libva-glx.so.2 libvdpau.so.1 libvulkan.so.1 libX11.so.6 libX11-xcb.so.1 libXext.so.6 libXfixes.so.3 libXrender.so.1 libXrandr.so.2 libXi.so.6 libXcursor.so.1 libXtst.so.6 libXss.so.1 libXcomposite.so.1 libXdamage.so.1 libXinerama.so.1 libXxf86vm.so.1 libXau.so.6 libXdmcp.so.6 libxcb.so.1 libxcb-icccm.so.4 libxcb-image.so.0 libxcb-keysyms.so.1 libxcb-render-util.so.0 libxcb-util.so.1 libxcb-cursor.so.0 libxcb-dri2.so.0 libxcb-dri3.so.0 libxcb-sync.so.1 libxcb-xkb.so.1 libxcb-xinerama.so.0 libxcb-xinput.so.0 libxcb-shm.so.0 libxcb-render.so.0 libxcb-randr.so.0 libxcb-shape.so.0 libxcb-xfixes.so.0 libxcb-glx.so.0 libxcb-present.so.0 libxkbcommon.so.0 libxkbcommon-x11.so.0 libwayland-client.so.0 libwayland-cursor.so.0 libwayland-egl.so.1 libwayland-server.so.0 libwayland-other.so.0 libpulse.so.0 libpulse-mainloop-glib.so.0 libpulse-simple.so.0 libasound.so.2 libpipewire-0.3.so.0 libudev.so.1 libdbus-1.so.3 libsystemd.so.0 libgio-2.0.so.0 libgobject-2.0.so.0 libglib-2.0.so.0 libgmodule-2.0.so.0 libfontconfig.so.1 libfreetype.so.6 libharfbuzz.so.0 libfribidi.so.0 libexpat.so.1 libz.so.1 libSM.so.6 libICE.so.6 libssl.so.3 libcrypto.so.3"
missing_maps=0
for spec in "apt ubuntu 22.04" "apt ubuntu 24.04" "apt ubuntu 26.04" "apt debian 12" "apt debian 13" "dnf fedora 43" "pacman archlinux rolling"; do
  set -- $spec
  for sample in $all_samples; do
    if ! package_for_soname "$1" "$2" "$3" "$sample" >/dev/null 2>&1; then
      printf '  NO MAP: %s %s %s %s
' "$1" "$2" "$3" "$sample"
      missing_maps=$((missing_maps + 1))
    fi
  done
done
expect_eq "every whitelisted soname maps to a package on all default distributions" "0" "$missing_maps"
expect_eq "tool package readelf on apt" "binutils" "$(tool_package apt readelf)"
expect_eq "tool package runuser on dnf" "util-linux" "$(tool_package dnf runuser)"
expect_eq "tool package awk on pacman" "gawk" "$(tool_package pacman awk)"

echo "== 5. ldd output parsing"
cat > "$WORK/ldd.out" <<'EOF'
	linux-vdso.so.1 (0x00007fff00000000)
	libGL.so.1 => not found
	libmissing.so.2 => not found
	libGL.so.1 => not found
	libfoo.so.1 => /lib/x86_64-linux-gnu/libfoo.so.1 (0x00007f0000000000)
	/lib64/ld-linux-x86-64.so.2 (0x00007f0000001000)
EOF
parse_missing_libs "$WORK/ldd.out" > "$WORK/missing.txt"
expect_eq "ldd parser finds the two unique missing sonames" \
  "libGL.so.1
libmissing.so.2" "$(cat "$WORK/missing.txt")"
: > "$WORK/ldd.clean"
parse_missing_libs "$WORK/ldd.clean" > "$WORK/missing.clean"
expect_eq "ldd parser returns nothing for a clean output" "" "$(cat "$WORK/missing.clean")"

echo "== 6. readelf version needs parsing"
cat > "$WORK/readelf.ver" <<'EOF'
Version definition section '.gnu.version_d' contains 2 entries:
  000000: Rev: 1  Flags: BASE  Index: 1  Cnt: 1  Name: libfake.so.1
  0x001c: Rev: 1  Flags: none  Index: 2  Cnt: 1  Name: GLIBC_2.99
Version needs section '.gnu.version_r' contains 2 entries:
  000000: Version: 1  File: libc.so.6  Cnt: 2
  0x0010:   Name: GLIBC_2.34  Flags: none  Version: 12
  0x0020:   Name: GLIBC_2.35  Flags: none  Version: 13
  000030: Version: 1  File: libstdc++.so.6  Cnt: 3
  0x0040:   Name: GLIBCXX_3.4.29  Flags: none  Version: 14
  0x0050:   Name: GLIBC_PRIVATE  Flags: none  Version: 15
  0x0060:   Name: GLIBC_ABI_DT_RELR  Flags: none  Version: 16
Version symbols section '.gnu.version' contains 5 entries:
  0x0000:   Name: GLIBC_2.99  Flags: none  Version: 1
EOF
version_needs_list "$WORK/readelf.ver" > "$WORK/versions.txt"
expect_eq "readelf parser reads only Version needs entries (not definitions or symbols)" \
  "GLIBC_2.34
GLIBC_2.35
GLIBCXX_3.4.29
GLIBC_PRIVATE
GLIBC_ABI_DT_RELR" "$(cat "$WORK/versions.txt")"

echo "== 7. QML error log matching"
cat > "$WORK/qml.clean" <<'EOF'
QML debugging is enabled. Only use this in a safe environment.
qt.qpa.offscreen: QOffscreenIntegration
[VIPLE-SF-ENV] runtime=appimage
EOF
rc=0; qml_log_has_error "$WORK/qml.clean" && rc=0 || rc=$?
expect_rc "clean QML log has no problem" 1 "$rc"
cat > "$WORK/qml.installed" <<'EOF'
QQmlApplicationEngine failed to load component
module "QtQuick.Controls" is not installed
EOF
rc=0; qml_log_has_error "$WORK/qml.installed" || rc=$?
expect_rc "log with is not installed is rejected" 0 "$rc"
cat > "$WORK/qml.notfound" <<'EOF'
module "QtQuick.Window" not found
EOF
rc=0; qml_log_has_error "$WORK/qml.notfound" || rc=$?
expect_rc "log with module ... not found is rejected" 0 "$rc"

echo "== 8. ELF magic detection"
printf '\177ELFfixture\n' > "$WORK/elf.bin"
printf 'not an ELF\n' > "$WORK/text.bin"
check "ELF magic is recognized" is_elf "$WORK/elf.bin"
expect_rc "plain text is not an ELF" 1 "$(is_elf "$WORK/text.bin"; echo $?)"

echo "== result: $PASS passed, $FAIL failed, 0 skipped"
if [[ "$FAIL" -gt 0 ]]; then
  exit 1
fi
exit 0
