#!/bin/sh
# VipleStream § LINUX-PORTABLE §6 — 在一個用完就丟的容器裡安裝並驗證薄殼 .deb。
#
# 由 run_deb_containers.sh 掛進容器執行：/src 是唯讀的 Sunshine 原始碼，/input/package.deb 是要測的套件。
# 只動這個容器；需要 apt-get、dpkg-deb、bash、sha256sum、tar、timeout、ldd、libcap2-bin。
# 第二個版號是從同一個 .deb 的 payload 改 VERSION 再重新組包，不重新編譯。
# POSIX sh；不用 local。

set -u
export LC_ALL=C
export DEBIAN_FRONTEND=noninteractive
PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export PATH

DEB=${1:-}
if [ -z "$DEB" ] || [ ! -f "$DEB" ]; then
  echo "usage: test_portable_deb_container.sh <deb inside the container>" >&2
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

for tool in apt-get dpkg dpkg-deb dpkg-query sha256sum find sort comm grep sed tar gzip timeout ldd getent; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    echo "error: required tool not found in the container: $tool" >&2
    exit 2
  fi
done

PASS=0
FAIL=0
SKIP=0
ok() {
  PASS=$((PASS + 1))
  printf 'PASS %s\n' "$1"
}
bad() {
  FAIL=$((FAIL + 1))
  printf 'FAIL %s\n' "$1"
}
skip() {
  SKIP=$((SKIP + 1))
  printf 'SKIP %s\n' "$1"
}
check() {
  c_desc=$1
  shift
  if "$@"; then
    ok "$c_desc"
  else
    bad "$c_desc"
  fi
}
expect_rc() {
  e_desc=$1
  e_want=$2
  e_got=$3
  if [ "$e_want" = "$e_got" ]; then
    ok "$e_desc (rc $e_got)"
  else
    bad "$e_desc (rc $e_got, expected $e_want)"
  fi
}
has() {
  grep -F -q -- "$2" "$1"
}
lacks() {
  ! grep -F -q -- "$2" "$1"
}
show() {
  sed 's/^/    | /' "$1"
}
not_installed() {
  ! portable_installed
}
portable_installed() {
  dpkg-query -W -f '${Status}' viplestream-server-portable 2>/dev/null | grep -q 'install ok installed'
}
official_installed() {
  dpkg-query -W -f '${Status}' viplestream-server 2>/dev/null | grep -q 'install ok installed'
}
official_not_installed() {
  ! official_installed
}
pkg_version() {
  dpkg-query -W -f '${Version}' viplestream-server-portable 2>/dev/null || true
}
installed_packages() {
  dpkg-query -W -f '${Package} ${Status}\n' 2>/dev/null \
    | grep ' install ok installed$' | sed 's/ .*//' | LC_ALL=C sort -u
}

WORK=$(mktemp -d) || exit 2
cleanup() {
  rm -rf -- "$WORK" || true
}
trap cleanup EXIT

SYS=/opt/viplestream-server
RULES=/etc/udev/rules.d/60-viplestream.rules
MODULES=/etc/modules-load.d/60-viplestream.conf

echo "== environment"
if [ -r /etc/os-release ]; then
  grep -E '^(PRETTY_NAME|VERSION_ID|ID)=' /etc/os-release | sed 's/^/    /' || true
fi
echo "    deb: $DEB"
echo "    dpkg: $(dpkg --version 2>&1 | head -n 1)"
if [ -d /run/systemd/system ]; then
  echo "    systemd: running"
else
  echo "    systemd: not running"
fi

# 套件控制檔本身。
PKG=$(dpkg-deb -f "$DEB" Package 2>/dev/null || true)
VER=$(dpkg-deb -f "$DEB" Version 2>/dev/null || true)
ARCH=$(dpkg-deb -f "$DEB" Architecture 2>/dev/null || true)
DEPS=$(dpkg-deb -f "$DEB" Depends 2>/dev/null || true)
CONFLICTS=$(dpkg-deb -f "$DEB" Conflicts 2>/dev/null || true)
echo "    Package: $PKG"
echo "    Version: $VER"
echo "    Depends: $DEPS"
echo "    Conflicts: $CONFLICTS"
check "Package is viplestream-server-portable" test "$PKG" = "viplestream-server-portable"
check "Version is non-empty" test -n "$VER"
check "Architecture is amd64" test "$ARCH" = "amd64"
case "$CONFLICTS" in
  *viplestream-server*) ok "Conflicts names viplestream-server" ;;
  *) bad "Conflicts names viplestream-server" ;;
esac
case "$DEPS" in
  *"libc6 (>= 2.35)"*) ok "Depends requires libc6 >= 2.35" ;;
  *) bad "Depends requires libc6 >= 2.35" ;;
esac
case "$DEPS" in
  *"libasound2t64 | libasound2"*) ok "Depends has the libasound2 t64 alternative" ;;
  *) bad "Depends has the libasound2 t64 alternative" ;;
esac
case "$DEPS" in
  *"libglib2.0-0t64 | libglib2.0-0"*) ok "Depends has the libglib2.0-0 t64 alternative" ;;
  *) bad "Depends has the libglib2.0-0 t64 alternative" ;;
esac
case "$DEPS" in
  *"libva-x11-2"*) ok "Depends includes libva-x11-2" ;;
  *) bad "Depends includes libva-x11-2" ;;
esac
case "$DEPS" in
  *"libxcb-shm0"*) ok "Depends includes libxcb-shm0" ;;
  *) bad "Depends includes libxcb-shm0" ;;
esac
if [ -z "$VER" ]; then
  echo "== result: $PASS passed, $FAIL failed, $SKIP skipped"
  exit 1
fi

# 先裝測試要用的工具；這些不算套件拉進來的相依。
echo "== 0. install test tools and a test user"
apt-get update > "$WORK/apt-update.log" 2>&1
rc=$?
if [ "$rc" -ne 0 ]; then
  show "$WORK/apt-update.log"
  bad "apt-get update"
  echo "== result: $PASS passed, $FAIL failed, $SKIP skipped"
  exit 1
fi
ok "apt-get update"

apt-get install -y --no-install-recommends libcap2-bin mawk passwd util-linux > "$WORK/apt-tools.log" 2>&1
rc=$?
expect_rc "install libcap2-bin, mawk, passwd, and util-linux for the test" 0 "$rc"
if [ "$rc" -ne 0 ]; then
  show "$WORK/apt-tools.log"
  echo "== result: $PASS passed, $FAIL failed, $SKIP skipped"
  exit 1
fi
check "setcap is available" sh -c 'command -v setcap >/dev/null 2>&1 || [ -x /usr/sbin/setcap ]'
check "getcap is available" sh -c 'command -v getcap >/dev/null 2>&1 || [ -x /usr/sbin/getcap ]'
check "useradd is available" command -v useradd
check "runuser is available" command -v runuser

TEST_USER=vipledeb
if ! id "$TEST_USER" >/dev/null 2>&1; then
  useradd -m -s /bin/sh "$TEST_USER" || {
    echo "useradd failed" >&2
    exit 2
  }
fi
TEST_HOME=$(getent passwd "$TEST_USER" | cut -d: -f6)
check "test user home exists" test -d "$TEST_HOME"
UNIT_DIR=$TEST_HOME/.config/systemd/user
UNIT_NAME=app-app.viplestream.server.service
UNIT_ALIAS=sunshine.service

# SUDO_USER 讓 postinst 像使用者跑 sudo apt 一樣處理使用者 unit；容器裡直接以 root 執行 apt。
apt_pkg() {
  ap_log=$1
  shift
  (
    CDPATH= cd -P -- "$WORK" &&
      env -u SUDO_UID -u PKEXEC_UID SUDO_USER="$TEST_USER" apt-get "$@"
  ) > "$ap_log" 2>&1
}

echo "== 1. apt-get install ./<deb> resolves dependencies"
cp -- "$DEB" "$WORK/base.deb"
installed_packages > "$WORK/pkgs-before.txt"
apt_pkg "$WORK/apt-install.log" install -y ./base.deb
rc=$?
expect_rc "apt-get install ./base.deb" 0 "$rc"
if [ "$rc" -ne 0 ]; then
  show "$WORK/apt-install.log"
fi
if [ "$rc" -eq 0 ]; then
  installed_packages > "$WORK/pkgs-after.txt"
  comm -13 "$WORK/pkgs-before.txt" "$WORK/pkgs-after.txt" > "$WORK/pkgs-extra.txt"
  if [ -s "$WORK/pkgs-extra.txt" ]; then
    echo "    packages installed for the .deb:"
    sed 's/^/      /' "$WORK/pkgs-extra.txt"
    ok "dependency resolution installed extra packages ($(wc -l < "$WORK/pkgs-extra.txt" | tr -d ' '))"
  else
    echo "    packages installed for the .deb: none"
    skip "dependency resolution installed no extra packages"
  fi
fi
check "package is installed and configured" portable_installed
check "dpkg Version is $VER" test "$(pkg_version)" = "$VER"

echo "== 2. version directory and current"
check "version directory exists" test -d "$SYS/$VER"
check "payload includes install.sh and the server binary" sh -c 'test -f "$1/install.sh" && test -f "$1/bin/viplestream-server"' _ "$SYS/$VER"
check "current is a symlink" test -L "$SYS/current"
check "current points at $VER" test "$(readlink "$SYS/current" 2>/dev/null || true)" = "$VER"
check "current/bin/viplestream-server resolves" test -x "$SYS/current/bin/viplestream-server"

echo "== 3. owners, permissions, and setcap"
check "install tree is owned by root:root" sh -c 'test -z "$(find "$1" \( ! -user 0 -o ! -group 0 \) -print 2>/dev/null)"' _ "$SYS"
check "install tree is not group/other writable" sh -c 'test -z "$(find "$1" ! -type l -perm /022 -print 2>/dev/null)"' _ "$SYS"
check "install.sh is executable" test -x "$SYS/$VER/install.sh"
check "server binary is executable" test -x "$SYS/$VER/bin/viplestream-server"
GETCAP=$(command -v getcap 2>/dev/null || true)
if [ -z "$GETCAP" ] && [ -x /usr/sbin/getcap ]; then
  GETCAP=/usr/sbin/getcap
fi
CAPS=""
if [ -n "$GETCAP" ]; then
  CAPS=$("$GETCAP" "$SYS/current/bin/viplestream-server" 2>&1 || true)
fi
echo "    getcap: ${CAPS:-<none>}"
if [ -n "$GETCAP" ] && printf '%s\n' "$CAPS" | grep -F -q 'cap_sys_admin' \
  && printf '%s\n' "$CAPS" | grep -F -q 'cap_sys_nice'; then
  ok "setcap applied cap_sys_admin and cap_sys_nice"
elif grep -E -q 'setcap failed|setcap was not found|not setting file capabilities' "$WORK/apt-install.log"; then
  skip "container could not apply file capabilities (install.sh reported a warning)"
else
  bad "setcap applied cap_sys_admin and cap_sys_nice"
fi

echo "== 4. --version and ldd"
mkdir -p "$WORK/home" "$WORK/xdg"
HOME=$WORK/home XDG_CONFIG_HOME=$WORK/xdg CONFIGURATION_DIRECTORY= \
  timeout -k 5 30 "$SYS/current/bin/viplestream-server" --version > "$WORK/version.out" 2>&1
rc=$?
expect_rc "server --version exits 0" 0 "$rc"
if [ "$rc" -ne 0 ]; then
  show "$WORK/version.out"
fi
if has "$WORK/version.out" "$VER"; then
  ok "server --version reports $VER"
else
  bad "server --version reports $VER"
  show "$WORK/version.out"
fi
ldd "$SYS/current/bin/viplestream-server" > "$WORK/ldd.out" 2>&1
rc=$?
expect_rc "ldd exits 0" 0 "$rc"
if lacks "$WORK/ldd.out" "not found"; then
  ok "ldd reports no missing libraries"
else
  bad "ldd reports no missing libraries"
  show "$WORK/ldd.out"
fi
if [ "$rc" -ne 0 ]; then
  show "$WORK/ldd.out"
fi

# 沒有 systemd 的容器裡 postinst 不可以失敗：apt 安裝已回 0，這裡再檢查一次狀態。
if [ -d /run/systemd/system ]; then
  echo "    note: systemd is running in this container"
else
  check "postinst succeeded without systemd" portable_installed
fi

echo "== 5. derive a second version from the same .deb payload (no rebuild)"
mkdir -p "$WORK/extract"
dpkg-deb -x "$WORK/base.deb" "$WORK/extract"
TREE=$WORK/extract$SYS/$VER
check "extracted payload tree exists" test -d "$TREE"
if [ ! -d "$TREE" ]; then
  echo "== result: $PASS passed, $FAIL failed, $SKIP skipped"
  exit 1
fi
VER_LINE=$(sed -n '1p' "$TREE/VERSION" 2>/dev/null || true)
VER_FIELD=${VER_LINE%% *}
NEWVER=$(printf '%s\n' "$VER_FIELD" | awk -F. 'BEGIN { OFS = "." }
{
  n = $NF
  if (n !~ /^[0-9]+$/) exit 1
  $NF = n + 1
  print
}' 2>/dev/null || true)
if [ -z "$NEWVER" ]; then
  NEWVER="${VER_FIELD}.1"
fi
echo "    second version: $NEWVER"
if [ -n "$VER_FIELD" ] && [ "$NEWVER" != "$VER_FIELD" ] && ! printf '%s' "$NEWVER" | grep -q '[^0-9.]'; then
  ok "derived a different second version ($NEWVER)"
else
  bad "derived a different second version"
fi
NEWTREE=$WORK/portable-$NEWVER
cp -a -- "$TREE" "$NEWTREE"
VER_SUFFIX=${VER_LINE#"$VER_FIELD"}
printf '%s%s\n' "$NEWVER" "$VER_SUFFIX" > "$NEWTREE/VERSION"
rm -f -- "$NEWTREE/MANIFEST.sha256"
(
  CDPATH= cd -P -- "$NEWTREE" || exit 1
  find . -type f ! -name MANIFEST.sha256 | sed 's|^\./||' | LC_ALL=C sort > "$WORK/new-list.txt"
  : > MANIFEST.sha256
  while IFS= read -r mf_f; do
    [ -n "$mf_f" ] || continue
    sha256sum -- "$mf_f" >> MANIFEST.sha256 || exit 1
  done < "$WORK/new-list.txt"
)
mkdir -p "$WORK/debs"
/bin/bash /src/scripts/linux/build-portable-deb.sh "$NEWTREE" -o "$WORK/debs" > "$WORK/build-second.log" 2>&1
rc=$?
expect_rc "build-portable-deb.sh builds the second version without rebuilding the server" 0 "$rc"
if [ "$rc" -ne 0 ]; then
  show "$WORK/build-second.log"
fi
SECOND_DEB=$WORK/debs/VipleStream-Server-$NEWVER-linux-x64-portable.deb
check "second .deb exists" test -s "$SECOND_DEB"

echo "== 6. upgrade to $NEWVER, downgrade to $VER, and reinstall"
if [ -s "$SECOND_DEB" ]; then
  apt_pkg "$WORK/apt-upgrade.log" install -y "./debs/VipleStream-Server-$NEWVER-linux-x64-portable.deb"
  rc=$?
  expect_rc "apt-get install the second version (upgrade)" 0 "$rc"
  if [ "$rc" -ne 0 ]; then
    show "$WORK/apt-upgrade.log"
  fi
  check "upgrade sets dpkg Version to $NEWVER" test "$(pkg_version)" = "$NEWVER"
  check "upgrade points current at $NEWVER" test "$(readlink "$SYS/current" 2>/dev/null || true)" = "$NEWVER"
  check "upgrade keeps the $NEWVER payload" test -x "$SYS/$NEWVER/bin/viplestream-server"
  check "upgrade keeps udev rules" test -f "$RULES"
  check "upgrade keeps modules-load" test -f "$MODULES"
else
  bad "skipping upgrade because the second .deb was not built"
fi

apt_pkg "$WORK/apt-downgrade.log" install -y --allow-downgrades ./base.deb
rc=$?
expect_rc "apt-get install the first version (downgrade)" 0 "$rc"
if [ "$rc" -ne 0 ]; then
  show "$WORK/apt-downgrade.log"
fi
check "downgrade sets dpkg Version to $VER" test "$(pkg_version)" = "$VER"
check "downgrade points current at $VER" test "$(readlink "$SYS/current" 2>/dev/null || true)" = "$VER"

apt_pkg "$WORK/apt-reinstall.log" install -y --reinstall ./base.deb
rc=$?
expect_rc "apt-get --reinstall the same version" 0 "$rc"
if [ "$rc" -ne 0 ]; then
  show "$WORK/apt-reinstall.log"
fi
check "reinstall keeps dpkg Version at $VER" test "$(pkg_version)" = "$VER"
check "reinstall keeps current at $VER" test "$(readlink "$SYS/current" 2>/dev/null || true)" = "$VER"
check "reinstall leaves no hidden temp entries in $SYS" sh -c 'test -z "$(find "$1" -maxdepth 1 -name ".*" ! -name . -print 2>/dev/null)"' _ "$SYS"

echo "== 7. Conflicts with the official viplestream-server package"
OFFICIAL=$WORK/official
mkdir -p "$OFFICIAL/DEBIAN" "$OFFICIAL/usr/share/doc/viplestream-server"
cat > "$OFFICIAL/DEBIAN/control" <<'EOF'
Package: viplestream-server
Version: 0.0.1
Section: games
Priority: optional
Architecture: amd64
Maintainer: VipleStream Test <noreply@example.invalid>
Description: fake official package for the Conflicts test
EOF
printf 'conflict test\n' > "$OFFICIAL/usr/share/doc/viplestream-server/README"
DPKG_OFFICIAL=$WORK/viplestream-server-official.deb
dpkg-deb --root-owner-group -Zgzip --build "$OFFICIAL" "$DPKG_OFFICIAL" > "$WORK/official-build.log" 2>&1
rc=$?
expect_rc "build the fake official viplestream-server package" 0 "$rc"
if [ "$rc" -eq 0 ]; then
  dpkg -i "$DPKG_OFFICIAL" > "$WORK/official-install.log" 2>&1
  rc=$?
  if [ "$rc" -ne 0 ]; then
    ok "dpkg -i viplestream-server is refused while the portable package is installed"
  else
    bad "dpkg -i viplestream-server is refused while the portable package is installed"
    show "$WORK/official-install.log"
  fi
  if grep -i -q 'conflict' "$WORK/official-install.log"; then
    ok "refusal explains the Conflicts relationship"
  else
    bad "refusal explains the Conflicts relationship"
    show "$WORK/official-install.log"
  fi
  check "official package was not installed" official_not_installed
  check "portable package is still installed" portable_installed
else
  show "$WORK/official-build.log"
fi

echo "== 8. remove and purge keep configuration and pairing data, leave no udev rules or unit"
CFG=$TEST_HOME/.config/sunshine
rm -rf -- "$CFG"
mkdir -p "$CFG/credentials"
printf 'port = 47989\n' > "$CFG/sunshine.conf"
printf '{"paired":true}\n' > "$CFG/sunshine_state.json"
printf 'dummy-pairing-key\n' > "$CFG/credentials/cakey.pem"
chown -R -- "$TEST_USER:$TEST_USER" "$CFG"

apt_pkg "$WORK/apt-remove.log" remove -y viplestream-server-portable
rc=$?
expect_rc "apt-get remove viplestream-server-portable" 0 "$rc"
if [ "$rc" -ne 0 ]; then
  show "$WORK/apt-remove.log"
fi
check "remove uninstalls the package" not_installed
check "remove keeps sunshine.conf" test -f "$CFG/sunshine.conf"
check "remove keeps sunshine.conf contents" has "$CFG/sunshine.conf" "port = 47989"
check "remove keeps pairing state" test -f "$CFG/sunshine_state.json"
check "remove keeps credentials" test -f "$CFG/credentials/cakey.pem"
check "remove leaves no udev rules" test ! -e "$RULES"
check "remove leaves no modules-load file" test ! -e "$MODULES"
check "remove leaves no user unit" test ! -e "$UNIT_DIR/$UNIT_NAME"
check "remove leaves no unit alias" test ! -L "$UNIT_DIR/$UNIT_ALIAS"
check "remove leaves no wants link" test ! -L "$UNIT_DIR/graphical-session.target.wants/$UNIT_NAME"
check "remove leaves no install root" test ! -e "$SYS"
check "remove leaves no CLI symlink" test ! -L /usr/local/bin/viplestream-server

apt_pkg "$WORK/apt-reinstall-remove.log" install -y ./base.deb
rc=$?
expect_rc "reinstall before testing purge" 0 "$rc"
if [ "$rc" -ne 0 ]; then
  show "$WORK/apt-reinstall-remove.log"
fi
check "reinstall before purge restores the install root" test -L "$SYS/current"
check "configuration is still present before purge" test -f "$CFG/sunshine.conf"

apt_pkg "$WORK/apt-purge.log" purge -y viplestream-server-portable
rc=$?
expect_rc "apt-get purge viplestream-server-portable" 0 "$rc"
if [ "$rc" -ne 0 ]; then
  show "$WORK/apt-purge.log"
fi
check "purge uninstalls the package" not_installed
check "purge keeps sunshine.conf" test -f "$CFG/sunshine.conf"
check "purge keeps sunshine.conf contents" has "$CFG/sunshine.conf" "port = 47989"
check "purge keeps pairing state" test -f "$CFG/sunshine_state.json"
check "purge keeps credentials" test -f "$CFG/credentials/cakey.pem"
check "purge leaves no udev rules" test ! -e "$RULES"
check "purge leaves no modules-load file" test ! -e "$MODULES"
check "purge leaves no user unit" test ! -e "$UNIT_DIR/$UNIT_NAME"
check "purge leaves no unit alias" test ! -L "$UNIT_DIR/$UNIT_ALIAS"
check "purge leaves no wants link" test ! -L "$UNIT_DIR/graphical-session.target.wants/$UNIT_NAME"
check "purge leaves no install root" test ! -e "$SYS"

echo "== 9. missing dependency produces an error message"
MISSING_DIR=$WORK/missing-dep
dpkg-deb -R "$WORK/base.deb" "$MISSING_DIR"
CTRL=$MISSING_DIR/DEBIAN/control
if grep -q '^Depends: ' "$CTRL"; then
  sed '/^Depends: /s/$/, viplestream-test-missing-dependency/' "$CTRL" > "$CTRL.new" && mv "$CTRL.new" "$CTRL"
else
  printf 'Depends: viplestream-test-missing-dependency\n' >> "$CTRL"
fi
MISSING_DEB=$WORK/missing-dep.deb
dpkg-deb --root-owner-group -Zgzip --build "$MISSING_DIR" "$MISSING_DEB" > "$WORK/missing-build.log" 2>&1
rc=$?
expect_rc "build a copy with an unsatisfiable dependency" 0 "$rc"
if [ "$rc" -eq 0 ]; then
  apt_pkg "$WORK/apt-missing.log" install -y ./missing-dep.deb
  rc=$?
  if [ "$rc" -ne 0 ]; then
    ok "apt-get install fails when a dependency is missing (rc $rc)"
  else
    bad "apt-get install fails when a dependency is missing"
  fi
  if has "$WORK/apt-missing.log" "viplestream-test-missing-dependency"; then
    ok "error message names the missing dependency"
  else
    bad "error message names the missing dependency"
    show "$WORK/apt-missing.log"
  fi
  if grep -E -q 'unmet dependencies|not installable|Depends:' "$WORK/apt-missing.log"; then
    ok "error message explains the unmet dependency"
  else
    bad "error message explains the unmet dependency"
    show "$WORK/apt-missing.log"
  fi
  check "package is not left installed after the failed dependency check" not_installed
else
  show "$WORK/missing-build.log"
fi

echo "== result: $PASS passed, $FAIL failed, $SKIP skipped"
if [ "$FAIL" -gt 0 ]; then
  exit 1
fi
exit 0
