#!/bin/sh
# VipleStream § LINUX-PORTABLE — install.sh 與 layout-common.sh 的容器內測試。
#
# 只能在用完就丟的容器裡以 root 執行：會建帳號、寫 sudoers、把 setcap 換成只記錄參數的替身、
# 安裝到 /opt。不在容器裡會直接拒絕。由旁邊的 run_containers.sh 呼叫。
#
#   test_portable_install.sh <portable 目錄> <self-update-helper.sh>
#
# 伺服器執行檔用一支 shell 替身（--version 印一行）。這裡驗的是腳本：檢查、安裝、擁有者、
# 換版、失敗後重試、清單核對、移除。真正的伺服器能不能在各發行版啟動不在這裡驗。
#
# 需要：sha256sum、tar、zstd、find、useradd、runuser。有 sudo 才跑「自己 sudo 替自己安裝」那幾項。
# POSIX sh；不用 local。

set -u
umask 022
export LC_ALL=C

SRC=${1:-}
HELPER_SRC=${2:-}
if [ -z "$SRC" ] || [ ! -f "$SRC/install.sh" ] || [ ! -f "$SRC/layout-common.sh" ] || [ ! -f "$HELPER_SRC" ]; then
  echo "usage: test_portable_install.sh <portable dir> <self-update-helper.sh>" >&2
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
# check <說明> <指令…>：指令回 0 算通過。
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

WORK=/srv/viple-portable-test
rm -rf "$WORK"
mkdir -p "$WORK"
chmod 755 "$WORK"
OUT=$WORK/out.txt
SETCAP_LOG=$WORK/setcap.log
: > "$SETCAP_LOG"
chmod 666 "$SETCAP_LOG"

# setcap 換成只記錄參數的替身：容器裡不一定能真的設 file capability，而且要看的是「有沒有被呼叫」。
for sc in /usr/sbin/setcap /usr/bin/setcap /sbin/setcap; do
  if [ -e "$sc" ] && [ ! -L "$sc" ]; then
    mv "$sc" "$sc.real"
  fi
done
mkdir -p /usr/sbin
cat > /usr/sbin/setcap <<EOF
#!/bin/sh
echo "\$*" >> $SETCAP_LOG
exit 0
EOF
chmod 755 /usr/sbin/setcap
setcap_calls() {
  grep -c -F -- "$1" "$SETCAP_LOG" 2>/dev/null || true
}

TESTER=vipletest
if ! id "$TESTER" >/dev/null 2>&1; then
  useradd -m -s /bin/sh "$TESTER" || {
    echo "useradd failed" >&2
    exit 2
  }
fi
THOME=$(getent passwd "$TESTER" | cut -d: -f6)
TUID=$(id -u "$TESTER")
as_tester() {
  (cd / && runuser -u "$TESTER" -- env HOME="$THOME" USER="$TESTER" LOGNAME="$TESTER" "$@")
}
HAVE_SUDO=0
if command -v sudo >/dev/null 2>&1; then
  mkdir -p /etc/sudoers.d
  printf '%s ALL=(ALL) NOPASSWD: ALL\n' "$TESTER" > /etc/sudoers.d/viple-test
  chmod 440 /etc/sudoers.d/viple-test
  if as_tester sudo -n true 2>/dev/null; then
    HAVE_SUDO=1
  fi
fi

# make_pkg <目錄> <版號> <--version 的結束碼>
make_pkg() {
  mp_dir=$1
  mp_ver=$2
  mp_rc=$3
  rm -rf "$mp_dir"
  mkdir -p "$mp_dir/bin" "$mp_dir/share/viplestream-server"
  cat > "$mp_dir/bin/viplestream-server" <<EOF
#!/bin/sh
if [ "\${1:-}" = "--version" ]; then
  echo "viplestream-server stub $mp_ver"
  exit $mp_rc
fi
echo "stub started"
exit 0
EOF
  chmod 755 "$mp_dir/bin/viplestream-server"
  cp "$SRC/install.sh" "$SRC/layout-common.sh" "$mp_dir/"
  chmod 755 "$mp_dir/install.sh"
  chmod 644 "$mp_dir/layout-common.sh"
  printf '%s test\n' "$mp_ver" > "$mp_dir/VERSION"
  echo "asset" > "$mp_dir/share/viplestream-server/asset.txt"
  write_manifest "$mp_dir"
  chmod -R a+rX "$mp_dir"
}
write_manifest() {
  wm_dir=$1
  (
    cd "$wm_dir" || exit 1
    : > MANIFEST.sha256.tmp
    find . -type f ! -name MANIFEST.sha256 ! -name MANIFEST.sha256.tmp | sed 's|^\./||' | sort > list.tmp
    while IFS= read -r wm_f; do
      [ "$wm_f" = list.tmp ] && continue
      sha256sum -- "$wm_f" >> MANIFEST.sha256.tmp
    done < list.tmp
    rm -f list.tmp
    mv MANIFEST.sha256.tmp MANIFEST.sha256
  )
}
# make_archive <套件目錄> <輸出檔>：外面包一層 viplestream-server，擁有者故意不是 root（模擬建置機的 uid）。
make_archive() {
  ma_dir=$1
  ma_out=$2
  ma_stage=$WORK/stage.$$
  rm -rf "$ma_stage"
  mkdir -p "$ma_stage"
  cp -a "$ma_dir" "$ma_stage/viplestream-server"
  chown -R 1234:1234 "$ma_stage/viplestream-server"
  tar -C "$ma_stage" -cf - viplestream-server | zstd -q -f -o "$ma_out"
  rm -rf "$ma_stage"
  chmod 644 "$ma_out"
  ma_sum=$(sha256sum -- "$ma_out")
  ARCHIVE_SHA=${ma_sum%% *}
}

HELPER_DIR=$WORK/helper
mkdir -p "$HELPER_DIR"
cp "$HELPER_SRC" "$HELPER_DIR/self-update"
cp "$SRC/layout-common.sh" "$HELPER_DIR/layout-common.sh"
chmod 755 "$HELPER_DIR" "$HELPER_DIR/self-update"
chmod 644 "$HELPER_DIR/layout-common.sh"
HELPER=$HELPER_DIR/self-update

SYSROOT=/opt/viplestream-server
USERROOT=$THOME/.local/opt/viplestream-server
not_owned_by_tester() {
  find "$THOME" ! -user "$TESTER" -print 2>/dev/null
}

echo "== environment"
if [ -r /etc/os-release ]; then
  grep -E '^(PRETTY_NAME|VERSION_ID)=' /etc/os-release | sed 's/^/    /'
fi
(sha256sum --version 2>&1 | head -n 1 | sed 's/^/    sha256sum: /') || true
(mv --version 2>&1 | head -n 1 | sed 's/^/    mv: /') || true
echo "    sudo available for the test user: $HAVE_SUDO"

# ---------------------------------------------------------------------------------------------
echo "== 1. --check accepts the coreutils on this system (no GNU string matching)"
make_pkg "$WORK/pkg100" 1.0.0 0
sh "$WORK/pkg100/install.sh" --check --system > "$OUT" 2>&1
check "sha256sum probe passes" has "$OUT" "OK   sha256sum: sha256sum -c --quiet works"
check "mv/cp/readlink probe passes" has "$OUT" "OK   coreutils: mv -T, cp -a, and readlink -f work"
check "manifest matches" has "$OUT" "OK   manifest: MANIFEST.sha256 matches"
check "no FAIL line" lacks "$OUT" "FAIL "
if grep -q '^FAIL ' "$OUT"; then
  show "$OUT"
fi
check "probe leaves no temp directory behind" sh -c '[ -z "$(find "${TMPDIR:-/tmp}" -maxdepth 1 -name "tmp.*" -type d 2>/dev/null)" ]'

echo "== 2. --check rejects tools that lack the behaviour"
FAKE=$WORK/fakebin
mkdir -p "$FAKE"
# 沒有 -T 的 mv（BusyBox 的行為）。
cat > "$FAKE/mv" <<'EOF'
#!/bin/sh
for a in "$@"; do
  case "$a" in
    -T|-Tf|-fT) echo "mv: unrecognized option -T" >&2; exit 1 ;;
  esac
done
PATH=/usr/sbin:/usr/bin:/sbin:/bin exec mv "$@"
EOF
chmod 755 "$FAKE/mv"
PATH=$FAKE:$PATH sh "$WORK/pkg100/install.sh" --check --system > "$OUT" 2>&1
check "mv without -T is reported" has "$OUT" "FAIL coreutils: these did not behave as expected: mv -T"
PATH=$FAKE:$PATH sh "$WORK/pkg100/install.sh" --system > "$OUT" 2>&1
expect_rc "install stops when mv -T is missing" 1 $?
check "nothing was installed" sh -c "[ ! -e $SYSROOT ]"
rm -f "$FAKE/mv"
# 不認得 --quiet、照樣印 OK 的 sha256sum；以及永遠回 0 的 sha256sum。
cat > "$FAKE/sha256sum" <<'EOF'
#!/bin/sh
n=
for a in "$@"; do
  [ "$a" = "--quiet" ] && continue
  n="$n $a"
done
# shellcheck disable=SC2086
PATH=/usr/sbin:/usr/bin:/sbin:/bin exec sha256sum $n
EOF
chmod 755 "$FAKE/sha256sum"
PATH=$FAKE:$PATH sh "$WORK/pkg100/install.sh" --check --system > "$OUT" 2>&1
check "sha256sum that ignores --quiet is reported" has "$OUT" "FAIL sha256sum: found, but"
cat > "$FAKE/sha256sum" <<'EOF'
#!/bin/sh
for a in "$@"; do
  [ "$a" = "-c" ] && exit 0
done
PATH=/usr/sbin:/usr/bin:/sbin:/bin exec sha256sum "$@"
EOF
PATH=$FAKE:$PATH sh "$WORK/pkg100/install.sh" --check --system > "$OUT" 2>&1
check "sha256sum that never fails is reported" has "$OUT" "FAIL sha256sum: found, but"
rm -f "$FAKE/sha256sum"

echo "== 3. the manifest check still refuses bad packages"
make_pkg "$WORK/pkgbad" 1.0.0 0
echo "extra" > "$WORK/pkgbad/share/viplestream-server/extra.txt"
sh "$WORK/pkgbad/install.sh" --system > "$OUT" 2>&1
expect_rc "file not listed in the manifest" 1 $?
check "says which file" has "$OUT" "share/viplestream-server/extra.txt"
make_pkg "$WORK/pkgbad" 1.0.0 0
ln -s /etc/passwd "$WORK/pkgbad/share/viplestream-server/link"
sh "$WORK/pkgbad/install.sh" --system > "$OUT" 2>&1
expect_rc "symlink inside the package" 1 $?
check "says symlink" has "$OUT" "symlink"
make_pkg "$WORK/pkgbad" 1.0.0 0
echo "tampered" >> "$WORK/pkgbad/share/viplestream-server/asset.txt"
sh "$WORK/pkgbad/install.sh" --system > "$OUT" 2>&1
expect_rc "file changed after the manifest was written" 1 $?
check "says checksum mismatch" has "$OUT" "checksum mismatch"
check "nothing was installed by the refused packages" sh -c "[ ! -e $SYSROOT ]"

# ---------------------------------------------------------------------------------------------
echo "== 4. system install as root"
sh "$WORK/pkg100/install.sh" --system > "$OUT" 2>&1
rc=$?
expect_rc "install --system" 0 $rc
[ "$rc" = 0 ] || show "$OUT"
check "current points at 1.0.0" sh -c "[ \"\$(readlink $SYSROOT/current)\" = 1.0.0 ]"
check "tree is owned by root" sh -c "[ -z \"\$(find $SYSROOT ! -user 0 -print)\" ]"
check "tree is not writable by group or others" sh -c "[ -z \"\$(find $SYSROOT ! -type l -perm /022 -print)\" ]"
check "installed binary starts" sh -c "$SYSROOT/current/bin/viplestream-server --version | grep -q 'stub 1.0.0'"
check "setcap was applied to the root-owned binary" sh -c "[ \"\$(grep -c -F -- $SYSROOT/1.0.0/bin/viplestream-server $SETCAP_LOG)\" -ge 1 ]"

echo "== 5. system update through the helper (archive owned by a build uid)"
make_pkg "$WORK/pkg101" 1.0.1 0
make_archive "$WORK/pkg101" "$WORK/a101.tar.zst"
sh "$HELPER" --portable "$WORK/a101.tar.zst" "$ARCHIVE_SHA" "$SYSROOT" 0 > "$OUT" 2>&1
rc=$?
expect_rc "helper --portable 1.0.1" 0 $rc
[ "$rc" = 0 ] || show "$OUT"
check "current points at 1.0.1" sh -c "[ \"\$(readlink $SYSROOT/current)\" = 1.0.1 ]"
check "new tree is owned by root, not the archive uid" sh -c "[ -z \"\$(find $SYSROOT/1.0.1 ! -user 0 -print)\" ]"
check "new tree is not writable by group or others" sh -c "[ -z \"\$(find $SYSROOT/1.0.1 -perm /022 -print)\" ]"
check "setcap was applied to the new binary" sh -c "[ \"\$(grep -c -F -- $SYSROOT/1.0.1/bin/viplestream-server $SETCAP_LOG)\" -ge 1 ]"

echo "== 6. a failed start probe can be retried (same version)"
make_pkg "$WORK/pkg102bad" 1.0.2 1
make_archive "$WORK/pkg102bad" "$WORK/a102bad.tar.zst"
bad_sha=$ARCHIVE_SHA
sh "$HELPER" --portable "$WORK/a102bad.tar.zst" "$bad_sha" "$SYSROOT" 0 > "$OUT" 2>&1
expect_rc "probe failure is reported as install failed" 2 $?
check "version directory is not left behind" sh -c "[ ! -e $SYSROOT/1.0.2 ]"
check "failed tree is kept under 1.0.2.failed" sh -c "[ -d $SYSROOT/1.0.2.failed ]"
check "current still points at 1.0.1" sh -c "[ \"\$(readlink $SYSROOT/current)\" = 1.0.1 ]"
sh "$HELPER" --portable "$WORK/a102bad.tar.zst" "$bad_sha" "$SYSROOT" 0 > "$OUT" 2>&1
expect_rc "second attempt fails the same way, not 'already exists'" 2 $?
check "only one failed copy is kept" sh -c "[ \"\$(find $SYSROOT -maxdepth 1 -name '1.0.2*' | wc -l)\" -eq 1 ]"
make_pkg "$WORK/pkg102" 1.0.2 0
make_archive "$WORK/pkg102" "$WORK/a102.tar.zst"
good_sha=$ARCHIVE_SHA
sh "$HELPER" --portable "$WORK/a102.tar.zst" "$ARCHIVE_SHA" "$SYSROOT" 0 > "$OUT" 2>&1
rc=$?
expect_rc "a good package of the same version installs afterwards" 0 $rc
[ "$rc" = 0 ] || show "$OUT"
check "current points at 1.0.2" sh -c "[ \"\$(readlink $SYSROOT/current)\" = 1.0.2 ]"
check "old failed copy is removed" sh -c "[ ! -e $SYSROOT/1.0.2.failed ]"
# 同版重裝（有備份）時探測失敗：舊的那份要還原回來。
sh "$HELPER" --portable "$WORK/a102bad.tar.zst" "$bad_sha" "$SYSROOT" 1 > "$OUT" 2>&1
expect_rc "reinstall with a failing probe" 2 $?
check "previous 1.0.2 is restored and still starts" sh -c "$SYSROOT/1.0.2/bin/viplestream-server --version >/dev/null"
# 同版重裝成功：搬開的舊樹（.<版號>.backup.<pid>）不可以留下來。
sh "$HELPER" --portable "$WORK/a102.tar.zst" "$good_sha" "$SYSROOT" 1 > "$OUT" 2>&1
rc=$?
expect_rc "reinstall of the same version" 0 $rc
[ "$rc" = 0 ] || show "$OUT"
check "no backup or partial tree is left in the install root" sh -c "[ -z \"\$(find $SYSROOT -maxdepth 1 -name '.*' ! -name . -print)\" ]"
# 切換後服務重啟失敗：current 切回舊版，新樹移到 .failed，同一版可以再試。
if [ ! -e /usr/bin/systemctl ] && [ ! -e /run/systemd/system ]; then
  mkdir -p /run/systemd/system
  cat > /usr/bin/systemctl <<'EOF'
#!/bin/sh
case "$*" in
  *--user*) exit 1 ;;
  *is-active*) exit 0 ;;
  *show*) echo "MainPID=1" ;;
  *restart*) exit 1 ;;
esac
exit 0
EOF
  chmod 755 /usr/bin/systemctl
  make_pkg "$WORK/pkg105" 1.0.5 0
  make_archive "$WORK/pkg105" "$WORK/a105.tar.zst"
  sh "$HELPER" --portable "$WORK/a105.tar.zst" "$ARCHIVE_SHA" "$SYSROOT" 0 > "$OUT" 2>&1
  # 假的 systemctl 沒有真的服務：更新前的舊版看起來一直活不穩，新版起不來不能怪它（6），換回去的結果要一樣
  expect_rc "restart failure with an unstable old version is reported as such" 6 $?
  check "current is rolled back to 1.0.2" sh -c "[ \"\$(readlink $SYSROOT/current)\" = 1.0.2 ]"
  check "the new tree is moved to 1.0.5.failed" sh -c "[ ! -e $SYSROOT/1.0.5 ] && [ -d $SYSROOT/1.0.5.failed ]"
  sh "$HELPER" --portable "$WORK/a105.tar.zst" "$ARCHIVE_SHA" "$SYSROOT" 0 > "$OUT" 2>&1
  expect_rc "second attempt runs again, not 'already exists'" 6 $?
  vw_min_age_s=0 sh "$HELPER" --portable "$WORK/a102.tar.zst" "$good_sha" "$SYSROOT" 1 > "$OUT" 2>&1
  expect_rc "reinstall with a failing restart" 2 $?
  check "previous 1.0.2 is back in place with no backup left" sh -c "$SYSROOT/1.0.2/bin/viplestream-server --version >/dev/null && [ -z \"\$(find $SYSROOT -maxdepth 1 -name '.*' ! -name . -print)\" ]"
  rm -f /usr/bin/systemctl
  rmdir /run/systemd/system 2>/dev/null || true
else
  skip "service restart failure: this image has systemctl"
fi

echo "== 7. the helper refuses a tampered archive"
make_pkg "$WORK/pkg103" 1.0.3 0
echo "tampered" >> "$WORK/pkg103/share/viplestream-server/asset.txt"
make_archive "$WORK/pkg103" "$WORK/a103.tar.zst"
sh "$HELPER" --portable "$WORK/a103.tar.zst" "$ARCHIVE_SHA" "$SYSROOT" 0 > "$OUT" 2>&1
expect_rc "manifest mismatch inside the archive" 4 $?
check "no 1.0.3 directory is left" sh -c "[ -z \"\$(find $SYSROOT -maxdepth 1 -name '1.0.3*')\" ]"

echo "== 8. system uninstall"
sh "$WORK/pkg100/install.sh" --system --uninstall > "$OUT" 2>&1
rc=$?
expect_rc "uninstall --system" 0 $rc
[ "$rc" = 0 ] || show "$OUT"
check "install root is gone" sh -c "[ ! -e $SYSROOT ]"
check "udev rules are gone" sh -c "[ ! -e /etc/udev/rules.d/60-viplestream.rules ]"

# ---------------------------------------------------------------------------------------------
echo "== 9. user install by the user (no root)"
: > "$SETCAP_LOG"
as_tester sh "$WORK/pkg100/install.sh" --user > "$OUT" 2>&1
rc=$?
expect_rc "install --user as the user" 0 $rc
[ "$rc" = 0 ] || show "$OUT"
check "everything in the home directory belongs to the user" sh -c "[ -z \"\$(find $THOME ! -user $TESTER -print)\" ]"
check "installed binary starts" as_tester sh -c "$USERROOT/current/bin/viplestream-server --version | grep -q 'stub 1.0.0'"

echo "== 10. user-mode update: the user moves files, root does not grant capabilities"
make_archive "$WORK/pkg101" "$WORK/a101u.tar.zst"
as_tester sh "$HELPER" --portable "$WORK/a101u.tar.zst" "$ARCHIVE_SHA" "$USERROOT" 0 > "$OUT" 2>&1
rc=$?
expect_rc "helper --portable as the user" 0 $rc
[ "$rc" = 0 ] || show "$OUT"
check "current points at 1.0.1" sh -c "[ \"\$(readlink $USERROOT/current)\" = 1.0.1 ]"
: > "$SETCAP_LOG"
sh "$HELPER" --portable-setcap "$USERROOT" > "$OUT" 2>&1
expect_rc "helper --portable-setcap as root on the user's tree" 0 $?
check "setcap was not called on a user-owned binary" sh -c "[ ! -s $SETCAP_LOG ]"
check "the reason is printed" has "$OUT" "not setting file capabilities"
make_archive "$WORK/pkg102" "$WORK/a102u.tar.zst"
sh "$HELPER" --portable "$WORK/a102u.tar.zst" "$ARCHIVE_SHA" "$USERROOT" 0 > "$OUT" 2>&1
expect_rc "root refuses to move files inside a user-owned install root" 4 $?
check "says who owns it" has "$OUT" "belongs to uid $TUID"
check "home directory still has no root-owned files" sh -c "[ -z \"\$(find $THOME ! -user $TESTER -print)\" ]"
# 路徑上有一層不是 root 的：就算執行檔本身是 root 擁有也不設（上層的擁有者可以整個換掉）。
mkdir -p "$THOME/rootowned/bin"
cp "$WORK/pkg100/bin/viplestream-server" "$THOME/rootowned/bin/viplestream-server"
chown -R 0:0 "$THOME/rootowned"
cat > "$WORK/chain.sh" <<EOF
. "$SRC/layout-common.sh"
viple_root_owned_chain "$THOME/rootowned/bin/viplestream-server" && exit 10
[ "\$viple_chain_bad" = "$THOME" ] || exit 11
viple_root_owned_chain "\$(readlink -f /usr/sbin/setcap)" || exit 12
chmod 775 "$THOME/rootowned/bin"
viple_root_owned_chain "$THOME/rootowned/bin" && exit 13
ln -s /usr "$WORK/usrlink"
viple_root_owned_chain "$WORK/usrlink" && exit 14
viple_root_owned_chain relative/path && exit 15
exit 0
EOF
sh "$WORK/chain.sh" > "$OUT" 2>&1
expect_rc "ownership walk: user-owned parent, group-writable directory, symlink, relative path" 0 $?
rm -rf "$THOME/rootowned" "$WORK/usrlink"

as_tester sh "$WORK/pkg100/install.sh" --user --uninstall > "$OUT" 2>&1
rc=$?
expect_rc "uninstall --user as the user" 0 $rc
[ "$rc" = 0 ] || show "$OUT"
check "user install root is gone" sh -c "[ ! -e $USERROOT ]"

# ---------------------------------------------------------------------------------------------
echo "== 11. root installs for another account (--for-user)"
: > "$SETCAP_LOG"
env -u SUDO_USER -u SUDO_UID -u PKEXEC_UID sh "$WORK/pkg100/install.sh" --user --for-user "$TESTER" > "$OUT" 2>&1
rc=$?
expect_rc "install --user --for-user" 0 $rc
[ "$rc" = 0 ] || show "$OUT"
check "everything in the home directory belongs to the user" sh -c "[ -z \"\$(find $THOME ! -user $TESTER -print)\" ]"
check "setcap was not called for another account's binary" sh -c "[ ! -s $SETCAP_LOG ]"
env -u SUDO_USER -u SUDO_UID -u PKEXEC_UID sh "$WORK/pkg100/install.sh" --user --for-user "$TESTER" --uninstall > "$OUT" 2>&1
expect_rc "uninstall --user --for-user" 0 $?
check "user install root is gone" sh -c "[ ! -e $USERROOT ]"

# ---------------------------------------------------------------------------------------------
if [ "$HAVE_SUDO" = 1 ]; then
  echo "== 12. the user runs the whole script under sudo"
  as_tester sudo -n sh "$WORK/pkg100/install.sh" --user > "$OUT" 2>&1
  rc=$?
  expect_rc "sudo install --user" 0 $rc
  [ "$rc" = 0 ] || show "$OUT"
  left=$(not_owned_by_tester)
  if [ -z "$left" ]; then
    ok "nothing in the home directory is owned by root"
  else
    bad "root-owned paths left in the home directory"
    printf '%s\n' "$left" | sed 's/^/    | /'
  fi
  check "the unit file exists" sh -c "[ -f $THOME/.config/systemd/user/app-app.viplestream.server.service ]"
  # 之後由使用者自己換版（自我更新的使用者模式）要寫得進去。
  make_archive "$WORK/pkg101" "$WORK/a101s.tar.zst"
  as_tester sh "$HELPER" --portable "$WORK/a101s.tar.zst" "$ARCHIVE_SHA" "$USERROOT" 0 > "$OUT" 2>&1
  rc=$?
  expect_rc "the user can update the tree afterwards" 0 $rc
  [ "$rc" = 0 ] || show "$OUT"
  # 符號連結擋路：unit 檔被換成指到別處的連結時不可以跟過去寫。
  rm -f "$THOME/.config/systemd/user/app-app.viplestream.server.service"
  echo "victim" > "$WORK/victim.txt"
  chmod 600 "$WORK/victim.txt"
  as_tester ln -s "$WORK/victim.txt" "$THOME/.config/systemd/user/app-app.viplestream.server.service"
  as_tester sudo -n sh "$WORK/pkg100/install.sh" --user > "$OUT" 2>&1
  check "install refuses a symlinked unit path" sh -c "[ $? -ne 0 ]"
  check "the file behind the symlink is untouched" sh -c "[ \"\$(cat $WORK/victim.txt)\" = victim ]"
  rm -f "$THOME/.config/systemd/user/app-app.viplestream.server.service"
  as_tester sudo -n sh "$WORK/pkg100/install.sh" --user --uninstall > "$OUT" 2>&1
  rc=$?
  expect_rc "sudo uninstall --user" 0 $rc
  [ "$rc" = 0 ] || show "$OUT"
  check "user install root is gone" sh -c "[ ! -e $USERROOT ]"

  echo "== 13. a root-owned tree left by an older install"
  mkdir -p "$USERROOT/0.9.0/bin"
  cp "$WORK/pkg100/bin/viplestream-server" "$USERROOT/0.9.0/bin/viplestream-server"
  ln -s 0.9.0 "$USERROOT/current"
  chown -R -h 0:0 "$USERROOT"
  # 舊版在全新的家目錄還會把上層的 ~/.local/opt 建成 root 擁有。
  chown 0:0 "$THOME/.local/opt"
  as_tester sudo -n sh "$WORK/pkg100/install.sh" --user > "$OUT" 2>&1
  check "install stops instead of writing as root" sh -c "[ $? -ne 0 ]"
  check "it says what to do" has "$OUT" "Remove that directory as root"
  check "the old tree was not modified" sh -c "[ \"\$(readlink $USERROOT/current)\" = 0.9.0 ] && [ ! -e $USERROOT/1.0.0 ]"
  check "the root-owned parent directory is given back to the user" sh -c "[ \"\$(stat -c %u $THOME/.local/opt)\" = $TUID ]"
  as_tester sudo -n sh "$WORK/pkg100/install.sh" --user --uninstall > "$OUT" 2>&1
  rc=$?
  expect_rc "sudo uninstall removes the root-owned tree" 0 $rc
  [ "$rc" = 0 ] || show "$OUT"
  check "user install root is gone" sh -c "[ ! -e $USERROOT ]"
  # 上層還是 root 的（只用 sudo 移除過）時，不用 sudo 的安裝要停下並說明怎麼修；用 sudo 裝一次就修好。
  chown 0:0 "$THOME/.local/opt"
  as_tester sh "$WORK/pkg100/install.sh" --user > "$OUT" 2>&1
  expect_rc "install without sudo stops at a root-owned parent" 1 $?
  check "it says how to repair" has "$OUT" "run 'sudo ./install.sh --user' once"
  as_tester sudo -n sh "$WORK/pkg100/install.sh" --user > "$OUT" 2>&1
  rc=$?
  expect_rc "sudo install repairs the parent and installs" 0 $rc
  [ "$rc" = 0 ] || show "$OUT"
  check "nothing in the home directory is owned by root afterwards" sh -c "[ -z \"\$(find $THOME ! -user $TESTER -print)\" ]"
  as_tester sh "$WORK/pkg100/install.sh" --user --uninstall > "$OUT" 2>&1
  rc=$?
  expect_rc "the user can uninstall it without sudo" 0 $rc
  [ "$rc" = 0 ] || show "$OUT"
else
  skip "12–13: sudo is not usable for the test user in this image"
fi

# ---------------------------------------------------------------------------------------------
echo "== 14. package mode (--from-package, as a .deb postinst would call it)"
mkdir -p "$SYSROOT"
cp -a "$WORK/pkg100" "$SYSROOT/1.0.0"
chown -R 0:0 "$SYSROOT"
env -u SUDO_UID -u PKEXEC_UID SUDO_USER="$TESTER" sh "$SYSROOT/1.0.0/install.sh" --from-package > "$OUT" 2>&1
rc=$?
expect_rc "install --from-package" 0 $rc
[ "$rc" = 0 ] || show "$OUT"
check "current points at 1.0.0" sh -c "[ \"\$(readlink $SYSROOT/current)\" = 1.0.0 ]"
check "the unit file exists" sh -c "[ -f $THOME/.config/systemd/user/app-app.viplestream.server.service ]"
check "nothing in the home directory is owned by root" sh -c "[ -z \"\$(find $THOME ! -user $TESTER -print)\" ]"
env -u SUDO_UID -u PKEXEC_UID SUDO_USER="$TESTER" sh "$WORK/pkg100/install.sh" --system --uninstall > "$OUT" 2>&1
rc=$?
expect_rc "uninstall after package mode" 0 $rc
[ "$rc" = 0 ] || show "$OUT"
check "unit file is removed" sh -c "[ ! -e $THOME/.config/systemd/user/app-app.viplestream.server.service ]"

echo "== result: $PASS passed, $FAIL failed, $SKIP skipped"
if [ "$FAIL" -gt 0 ]; then
  exit 1
fi
exit 0
