#!/usr/bin/env bash
# VipleStream § LINUX-PORTABLE §6 — build-portable-deb.sh 的非 root 單元測試。
#
# 用假的可攜目錄在暫存資料夾檢查產出的 .deb：控制檔、維護腳本語法與內容、
# payload 目錄結構與檔案清單。不需要 root、dpkg 或網路。
# 沒有 dpkg-deb 時用 ar 標頭解析＋tar 自己拆（Windows Git Bash 可跑）；需要
# dpkg-deb／zstd 才能測的分支照實印 SKIP。保持純 LF 換行。

set -u
export LC_ALL=C

SCRIPT_DIR=$(CDPATH= cd -P -- "$(dirname -- "$0")" && pwd) || exit 2
REPO=$(CDPATH= cd -P -- "$SCRIPT_DIR/../../.." && pwd) || exit 2
BUILD="$REPO/Sunshine/scripts/linux/build-portable-deb.sh"
INSTALL_SH="$REPO/Sunshine/packaging/linux/portable/install.sh"
LAYOUT_SH="$REPO/Sunshine/packaging/linux/portable/layout-common.sh"
if [ ! -f "$BUILD" ] || [ ! -f "$INSTALL_SH" ] || [ ! -f "$LAYOUT_SH" ]; then
  printf 'error: build-portable-deb.sh or portable scripts not found under %s\n' "$REPO" >&2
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
check() {
  local desc=$1
  shift
  if "$@"; then ok "$desc"; else bad "$desc"; fi
}
expect_rc() {
  local desc=$1 want=$2 got=$3
  if [ "$want" = "$got" ]; then
    ok "$desc (rc $got)"
  else
    bad "$desc (rc $got, expected $want)"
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

for tool in bash tar gzip sha256sum mktemp find sort sed awk tr dd wc head; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    printf 'error: required tool not found: %s\n' "$tool" >&2
    exit 2
  fi
done

WORK=$(mktemp -d) || exit 2
cleanup() {
  rm -rf -- "$WORK" || true
}
trap cleanup EXIT

echo "== environment"
if command -v dpkg-deb >/dev/null 2>&1; then
  echo "    dpkg-deb: present ($(command -v dpkg-deb))"
else
  echo "    dpkg-deb: absent; use ar+tar extractor (ar writer fallback is exercised)"
fi
if command -v zstd >/dev/null 2>&1; then
  echo "    zstd: present"
else
  echo "    zstd: absent; .tar.zst archive branch will be skipped"
fi
echo "    user: $(id -un) (uid $(id -u))"

write_manifest() {
  local dir=$1 list f
  list=$WORK/manifest-list.$$
  (
    CDPATH= cd -P -- "$dir" &&
      find . -type f ! -name MANIFEST.sha256 | sed 's|^\./||' | LC_ALL=C sort > "$list"
  ) || return 1
  : > "$dir/MANIFEST.sha256" || return 1
  while IFS= read -r f; do
    [ -n "$f" ] || continue
    (CDPATH= cd -P -- "$dir" && sha256sum -- "$f") >> "$dir/MANIFEST.sha256" || return 1
  done < "$list"
  rm -f -- "$list" || true
}

make_portable() {
  local dir=$1 ver=$2
  rm -rf -- "$dir"
  mkdir -p -- "$dir/bin" "$dir/share/viplestream-server/udev/rules.d" "$dir/lib" || return 1
  cat > "$dir/bin/viplestream-server" <<EOF
#!/bin/sh
if [ "\${1:-}" = "--version" ]; then
  echo "viplestream-server stub $ver"
  exit 0
fi
exit 0
EOF
  chmod 0755 -- "$dir/bin/viplestream-server"
  printf 'asset-stub\n' > "$dir/share/viplestream-server/asset.txt"
  printf '# fake udev rules\n' > "$dir/share/viplestream-server/udev/rules.d/60-viplestream.rules"
  cp "$INSTALL_SH" "$dir/install.sh"
  cp "$LAYOUT_SH" "$dir/layout-common.sh"
  chmod 0755 -- "$dir/install.sh"
  chmod 0644 -- "$dir/layout-common.sh"
  printf '%s testbuild\n' "$ver" > "$dir/VERSION"
  write_manifest "$dir"
}

make_symlink() {
  local target=$1 link=$2
  case "$(uname -s 2>/dev/null || true)" in
    MINGW*|MSYS*|CYGWIN*)
      if MSYS=winsymlinks:nativestrict ln -s "$target" "$link" 2>/dev/null && [ -L "$link" ]; then
        return 0
      fi
      rm -f -- "$link" 2>/dev/null || true
      MSYS=winsymlinks:lnk ln -s "$target" "$link" && [ -L "$link" ]
      ;;
    *)
      ln -s "$target" "$link" && [ -L "$link" ]
      ;;
  esac
}

# 拆 .deb 的 ar 容器（debian-binary、control.tar.*、data.tar.*）。不需要 ar 或 dpkg-deb。
extract_deb() {
  local deb=$1 outdir=$2 total pos=8 count=0 name size
  mkdir -p -- "$outdir" || return 1
  if [ "$(head -c 7 -- "$deb" 2>/dev/null)" != '!<arch>' ]; then
    return 1
  fi
  total=$(wc -c < "$deb" | tr -d '[:space:]')
  : > "$outdir/.member-order" || return 1
  while [ $((pos + 60)) -le "$total" ]; do
    name=$(dd if="$deb" bs=1 skip="$pos" count=16 2>/dev/null | tr -d ' \r\n')
    name=${name%/}
    [ -n "$name" ] || break
    case "$name" in
      */*|.*) return 1 ;;
    esac
    size=$(dd if="$deb" bs=1 skip="$((pos + 48))" count=10 2>/dev/null | tr -d ' \r\n')
    case "$size" in
      ""|*[!0-9]*) return 1 ;;
    esac
    dd if="$deb" bs=1 skip="$((pos + 60))" count="$size" of="$outdir/$name" 2>/dev/null || return 1
    printf '%s\n' "$name" >> "$outdir/.member-order"
    count=$((count + 1))
    pos=$((pos + 60 + size))
    if [ $((size % 2)) -eq 1 ]; then
      pos=$((pos + 1))
    fi
  done
  [ "$count" -ge 3 ] || return 1
}

extract_tar_member() {
  local archive=$1 dest=$2
  mkdir -p -- "$dest" || return 1
  case "$archive" in
    *.tar.gz|*.tgz) gzip -dc -- "$archive" | tar -xf - -C "$dest" ;;
    *.tar.xz|*.txz) xz -dc -- "$archive" | tar -xf - -C "$dest" ;;
    *.tar.zst|*.tzst) zstd -dc -- "$archive" | tar -xf - -C "$dest" ;;
    *.tar) tar -xf "$archive" -C "$dest" ;;
    *) return 1 ;;
  esac
}

field() {
  local file=$1 key=$2
  grep -m1 "^$key: " "$file" | sed "s/^$key: //"
}

check_syntax() {
  bash -n "$1" >/dev/null 2>&1
}

extract_package_parts() {
  local deb=$1 dest=$2 member ctl= data=
  rm -rf -- "$dest"
  extract_deb "$deb" "$dest/ar" || return 1
  [ -f "$dest/ar/debian-binary" ] || return 1
  [ "$(tr -d '\r\n' < "$dest/ar/debian-binary")" = "2.0" ] || return 1
  for member in "$dest/ar"/control.tar "$dest/ar"/control.tar.*; do
    [ -f "$member" ] && ctl=$member
  done
  for member in "$dest/ar"/data.tar "$dest/ar"/data.tar.*; do
    [ -f "$member" ] && data=$member
  done
  [ -n "$ctl" ] && [ -n "$data" ] || return 1
  extract_tar_member "$ctl" "$dest/control" || return 1
  extract_tar_member "$data" "$dest/data" || return 1
  [ -f "$dest/control/control" ] || return 1
}

check_common_package() {
  local deb=$1 label=$2 dest=$3
  local out_base control data ver
  out_base=$(basename -- "$deb")
  extract_package_parts "$deb" "$dest" || {
    bad "$label: .deb can be parsed as ar + tar"
    return 1
  }
  ok "$label: .deb is an ar archive with debian-binary 2.0, control.tar.*, data.tar.*"
  check "$label: member order starts with debian-binary" \
    test "$(head -n 1 "$dest/ar/.member-order")" = "debian-binary"

  control=$dest/control/control
  data=$dest/data
  ver=$(cat "$dest/data/opt/viplestream-server/1.2.3/VERSION" 2>/dev/null | awk 'NR==1 {print $1}')

  case "$out_base" in
    VipleStream-Server-1.2.3-linux-x64-portable.deb) ok "$label: filename uses the -portable suffix" ;;
    *) bad "$label: unexpected filename $out_base" ;;
  esac
  if [ "$out_base" = "VipleStream-Server-1.2.3-linux-x64.deb" ]; then
    bad "$label: filename collides with the official release asset"
  else
    ok "$label: filename does not equal the official VipleStream-Server-X.Y.Z-linux-x64.deb"
  fi
  case "$out_base" in
    *-linux-x64.deb|*-linux-x64.tar.zst|*-windows-x64.zip)
      bad "$label: filename matches a self-update asset pattern" ;;
    *)
      ok "$label: filename is not selected or parsed by the self-update asset rules" ;;
  esac

  check "$label: Package is viplestream-server-portable" \
    test "$(field "$control" Package)" = "viplestream-server-portable"
  check "$label: Package differs from the official viplestream-server" \
    test "$(field "$control" Package)" != "viplestream-server"
  check "$label: Version is 1.2.3" test "$(field "$control" Version)" = "1.2.3"
  check "$label: Architecture is amd64" test "$(field "$control" Architecture)" = "amd64"
  check "$label: Conflicts includes viplestream-server" \
    bash -c 'case "$(grep -m1 "^Conflicts: " "$1")" in *viplestream-server*) exit 0;; *) exit 1;; esac' _ "$control"
  check "$label: Conflicts is not an empty field" has "$control" "Conflicts: viplestream-server"
  check "$label: Depends requires libc6 >= 2.35" has "$control" "libc6 (>= 2.35)"
  check "$label: Depends has the t64 alternatives" \
    bash -c 'grep -E "^Depends: " "$1" | grep -q "libasound2t64 | libasound2" && grep -E "^Depends: " "$1" | grep -q "libglib2.0-0t64 | libglib2.0-0"' _ "$control"
  check "$label: Depends includes the libva X11 and xcb-shm libraries" \
    bash -c 'grep -E "^Depends: " "$1" | grep -q "libva-x11-2" && grep -E "^Depends: " "$1" | grep -q "libxcb-shm0"' _ "$control"
  check "$label: Depends has no build-only/static libraries" \
    bash -c 'if grep -E "^Depends: " "$1" | grep -E -q "libboost|libicu|libcurl|miniupnpc|libayatana|libnotify|libevdev|libnuma|libopus|libcap2"; then exit 1; fi' _ "$control"
  check "$label: Installed-Size is numeric" \
    bash -c 'case "$(grep -m1 "^Installed-Size: " "$1" | sed "s/^Installed-Size: //")" in ""|*[!0-9]*) exit 1;; *) exit 0;; esac' _ "$control"

  for ms in postinst prerm; do
    if [ -f "$dest/control/$ms" ]; then
      ok "$label: control contains $ms"
      check "$label: $ms passes bash -n" check_syntax "$dest/control/$ms"
      if command -v sh >/dev/null 2>&1; then
        check "$label: $ms passes sh -n" sh -n "$dest/control/$ms"
      fi
    else
      bad "$label: control is missing $ms"
    fi
  done

  if [ -f "$dest/control/postinst" ]; then
    check "$label: postinst calls install.sh --system --from-package" \
      has "$dest/control/postinst" 'install.sh" --system --from-package'
    check "$label: postinst references the versioned install.sh" \
      has "$dest/control/postinst" "/opt/viplestream-server/1.2.3/install.sh"
    check "$label: postinst has no duplicated system setup commands" \
      bash -c 'grep -v "^[[:space:]]*#" "$1" | grep -E -q "setcap|udevadm|systemctl|loginctl|chown|chmod|rm -rf|ln -s|--purge" && exit 1 || exit 0' _ "$dest/control/postinst"
    check "$label: postinst itself does not mention setcap or udev" \
      bash -c 'grep -E -q "setcap|udevadm|systemctl|--purge|\.config/sunshine" "$1" && exit 1 || exit 0' _ "$dest/control/postinst"
  fi
  if [ -f "$dest/control/prerm" ]; then
    check "$label: prerm calls install.sh --system --uninstall" \
      has "$dest/control/prerm" "/install.sh\" --system --uninstall"
    check "$label: prerm does not pass --purge" lacks "$dest/control/prerm" "--purge"
    check "$label: prerm has no duplicated cleanup commands" \
      bash -c 'grep -v "^[[:space:]]*#" "$1" | grep -E -q "setcap|udevadm|systemctl|loginctl|chown|chmod|rm -rf|--purge|sunshine\.conf" && exit 1 || exit 0' _ "$dest/control/prerm"
    check "$label: prerm itself does not mention setcap, udev, or config" \
      bash -c 'grep -E -q "setcap|udevadm|systemctl|--purge|\.config/sunshine|sunshine\.conf" "$1" && exit 1 || exit 0' _ "$dest/control/prerm"
    # 升級時不能把 current 或安裝樹拆掉，交給新版的 postinst。
    check "$label: prerm skips uninstall on upgrade" \
      bash -c 'grep -q "upgrade|deconfigure" "$1"' _ "$dest/control/prerm"
  fi

  local payload=$data/opt/viplestream-server/1.2.3
  check "$label: payload is under /opt/viplestream-server/1.2.3" test -d "$payload"
  for f in bin/viplestream-server install.sh layout-common.sh VERSION MANIFEST.sha256 share/viplestream-server/asset.txt; do
    check "$label: payload has $f" test -f "$payload/$f"
  done
  check "$label: payload binary is executable" test -x "$payload/bin/viplestream-server"
  check "$label: payload install.sh is executable" test -x "$payload/install.sh"
  check "$label: payload layout-common.sh is not executable" \
    bash -c '[ "$(stat -c %a "$1" 2>/dev/null)" = "644" ]' _ "$payload/layout-common.sh"
  check "$label: payload contains no symlinks" \
    bash -c '[ -z "$(find "$1" -type l -print)" ]' _ "$data"
  check "$label: payload has no paths outside /opt" \
    bash -c 'test -z "$(find "$1" -mindepth 1 -maxdepth 1 ! -name opt -print)"' _ "$data"
  check "$label: payload has no config or pairing paths" \
    bash -c 'test -z "$(find "$1" \( -name "sunshine.conf" -o -name "credential*" -o -path "*/config/sunshine*" \) -print)"' _ "$data"
  check "$label: payload MANIFEST verifies" \
    bash -c 'cd "$1" && sha256sum -c --quiet MANIFEST.sha256' _ "$payload"
  check "$label: VERSION keeps the build id line" \
    test "$(head -n 1 "$payload/VERSION")" = "1.2.3 testbuild"
  [ -n "$ver" ] || bad "$label: cannot read VERSION from payload"
}

# ---------------------------------------------------------------------------------------------
echo "== 1. script syntax and help"
check "build-portable-deb.sh passes bash -n" bash -n "$BUILD"
bash "$BUILD" --help > "$WORK/help.out" 2> "$WORK/help.err"
expect_rc "--help exits 0" 0 $?
check "help mentions --output" has "$WORK/help.out" "--output"
check "help mentions the portable deb name suffix" has "$WORK/help.out" "linux-x64-portable.deb"

echo "== 2. build from a portable directory"
make_portable "$WORK/portable-1.2.3" 1.2.3 || { echo "cannot create fake portable tree" >&2; exit 2; }
bash "$BUILD" "$WORK/portable-1.2.3" -o "$WORK/out-dir" > "$WORK/build-dir.out" 2> "$WORK/build-dir.err"
rc=$?
expect_rc "build from directory exits 0" 0 "$rc"
if [ "$rc" -ne 0 ]; then show "$WORK/build-dir.err"; fi
DEB_DIR=$(head -n 1 "$WORK/build-dir.out")
check "build prints the output path" test "$DEB_DIR" = "$WORK/out-dir/VipleStream-Server-1.2.3-linux-x64-portable.deb"
check "output .deb exists and is non-empty" test -s "$DEB_DIR"
if [ -s "$DEB_DIR" ]; then
  check_common_package "$DEB_DIR" "dir input" "$WORK/unpack-dir"
fi
if grep -q "building with dpkg-deb" "$WORK/build-dir.err"; then
  echo "    builder: dpkg-deb"
else
  check "fallback builder announced ar+tar" has "$WORK/build-dir.err" "building ar archive"
  echo "    builder: ar+tar fallback"
fi
if command -v dpkg-deb >/dev/null 2>&1; then
  dpkg-deb --info "$DEB_DIR" > "$WORK/dpkg-info.txt" 2>&1
  expect_rc "dpkg-deb --info accepts the package" 0 $?
  dpkg-deb --contents "$DEB_DIR" > "$WORK/dpkg-contents.txt" 2>&1
  expect_rc "dpkg-deb --contents accepts the package" 0 $?
  check "dpkg-deb --contents lists the versioned binary" has "$WORK/dpkg-contents.txt" "./opt/viplestream-server/1.2.3/bin/viplestream-server"
else
  skip "dpkg-deb --info/--contents (dpkg-deb not installed on this machine)"
fi

# 輸出目錄的暫存檔要用 mktemp 建立（不是可預測的固定名稱）
if command -v mktemp >/dev/null 2>&1; then
  REAL_MKTEMP=$(command -v mktemp)
  SHIM=$WORK/mktemp-shim
  mkdir -p "$SHIM"
  cat > "$SHIM/mktemp" <<EOF
#!/usr/bin/env bash
printf '%s\n' "\$*" >> "$WORK/mktemp.log"
exec "$REAL_MKTEMP" "\$@"
EOF
  chmod +x "$SHIM/mktemp"
  : > "$WORK/mktemp.log"
  PATH="$SHIM:$PATH" bash "$BUILD" "$WORK/portable-1.2.3" -o "$WORK/out-mktemp" > "$WORK/build-mktemp.out" 2> "$WORK/build-mktemp.err"
  expect_rc "build with mktemp shim exits 0" 0 $?
  check "output-dir temporary file is created with mktemp" \
    grep -F -q -- "$WORK/out-mktemp/.VipleStream-Server-1.2.3-linux-x64-portable.deb.new." "$WORK/mktemp.log"
  check "no temporary file left in output directory" \
    test -z "$(find "$WORK/out-mktemp" -name '.*new.*' -print 2>/dev/null)"
else
  skip "output-dir temporary file uses mktemp (mktemp not installed)"
fi

echo "== 3. build from a compressed archive with a viplestream-server/ wrapper"
STAGE=$WORK/stage
rm -rf -- "$STAGE"
mkdir -p -- "$STAGE"
cp -a -- "$WORK/portable-1.2.3" "$STAGE/viplestream-server"
tar -C "$STAGE" -czf "$WORK/portable-1.2.3.tar.gz" viplestream-server
bash "$BUILD" -o "$WORK/out-archive" "$WORK/portable-1.2.3.tar.gz" > "$WORK/build-arch.out" 2> "$WORK/build-arch.err"
rc=$?
expect_rc "build from .tar.gz exits 0" 0 "$rc"
if [ "$rc" -ne 0 ]; then show "$WORK/build-arch.err"; fi
DEB_ARCH=$(head -n 1 "$WORK/build-arch.out")
check "archive input produces the same output basename" \
  test "$(basename -- "$DEB_ARCH")" = "VipleStream-Server-1.2.3-linux-x64-portable.deb"
if [ -s "$DEB_ARCH" ]; then
  extract_package_parts "$DEB_ARCH" "$WORK/unpack-arch" || bad "archive input .deb can be parsed"
  if [ -d "$WORK/unpack-arch/data" ]; then
    check "archive input payload matches directory input payload" \
      diff -r "$WORK/unpack-dir/data" "$WORK/unpack-arch/data"
  fi
fi

echo "== 4. build from an uncompressed .tar (second positional OUTDIR) and .tar.zst when available"
tar -C "$STAGE" -cf "$WORK/portable-1.2.3.tar" viplestream-server
bash "$BUILD" "$WORK/portable-1.2.3.tar" "$WORK/out-tar" > "$WORK/build-tar.out" 2> "$WORK/build-tar.err"
expect_rc "build from .tar exits 0" 0 $?
check "second positional argument is the output directory" \
  test "$(head -n 1 "$WORK/build-tar.out")" = "$WORK/out-tar/VipleStream-Server-1.2.3-linux-x64-portable.deb"
if command -v zstd >/dev/null 2>&1; then
  tar -C "$STAGE" -cf - viplestream-server | zstd -q -o "$WORK/portable-1.2.3.tar.zst" -f
  bash "$BUILD" "$WORK/portable-1.2.3.tar.zst" -o "$WORK/out-zst" > "$WORK/build-zst.out" 2> "$WORK/build-zst.err"
  expect_rc "build from .tar.zst exits 0" 0 $?
else
  skip "build from .tar.zst (zstd not installed on this machine)"
fi

echo "== 5. rejected inputs do not leave an output"
bash "$BUILD" "$WORK/does-not-exist" -o "$WORK/out-missing" > "$WORK/neg.out" 2> "$WORK/neg.err"
expect_rc "missing input fails" 1 $?
check "no output on missing input" test -z "$(find "$WORK/out-missing" -name '*.deb' -print 2>/dev/null)"

make_portable "$WORK/bad-tamper" 1.2.3
printf 'tampered\n' >> "$WORK/bad-tamper/share/viplestream-server/asset.txt"
bash "$BUILD" "$WORK/bad-tamper" -o "$WORK/out-tamper" > "$WORK/neg.out" 2> "$WORK/neg.err"
expect_rc "tampered manifest fails" 1 $?
check "no output on tampered manifest" test -z "$(find "$WORK/out-tamper" -name '*.deb' -print 2>/dev/null)"
check "tampered manifest message explains the manifest failure" has "$WORK/neg.err" "MANIFEST"

make_portable "$WORK/bad-extra" 1.2.3
printf 'extra\n' > "$WORK/bad-extra/share/viplestream-server/unlisted.txt"
bash "$BUILD" "$WORK/bad-extra" -o "$WORK/out-extra" > "$WORK/neg.out" 2> "$WORK/neg.err"
expect_rc "extra unlisted file fails" 1 $?
check "extra file is named in the error" has "$WORK/neg.err" "unlisted.txt"

make_portable "$WORK/bad-version" 1.2.3
printf '../escape\n' > "$WORK/bad-version/VERSION"
write_manifest "$WORK/bad-version"
bash "$BUILD" "$WORK/bad-version" -o "$WORK/out-version" > "$WORK/neg.out" 2> "$WORK/neg.err"
expect_rc "path-like VERSION fails" 1 $?
check "no escape output was written" test -z "$(find "$WORK/out-version" -name '*.deb' -print 2>/dev/null)"
check "invalid version is reported" has "$WORK/neg.err" "invalid VERSION"

make_portable "$WORK/bad-leading" 1.2.3
printf -- '-1.2.3\n' > "$WORK/bad-leading/VERSION"
write_manifest "$WORK/bad-leading"
bash "$BUILD" "$WORK/bad-leading" -o "$WORK/out-leading" > "$WORK/neg.out" 2> "$WORK/neg.err"
expect_rc "VERSION with a leading hyphen fails" 1 $?

make_portable "$WORK/bad-missing" 1.2.3
rm -f -- "$WORK/bad-missing/layout-common.sh"
write_manifest "$WORK/bad-missing"
bash "$BUILD" "$WORK/bad-missing" -o "$WORK/out-nolayout" > "$WORK/neg.out" 2> "$WORK/neg.err"
expect_rc "tree without layout-common.sh fails" 1 $?
check "missing layout-common.sh is reported" has "$WORK/neg.err" "layout-common.sh"

# 包裝層旁邊多一個別的東西
STAGE_BAD=$WORK/stage-bad
rm -rf -- "$STAGE_BAD"
mkdir -p -- "$STAGE_BAD"
cp -a -- "$WORK/portable-1.2.3" "$STAGE_BAD/viplestream-server"
printf 'extra\n' > "$STAGE_BAD/extra.txt"
tar -C "$STAGE_BAD" -czf "$WORK/bad-extra-top.tar.gz" viplestream-server extra.txt
bash "$BUILD" "$WORK/bad-extra-top.tar.gz" -o "$WORK/out-extra-top" > "$WORK/neg.out" 2> "$WORK/neg.err"
expect_rc "archive with extra top-level entry fails" 1 $?

# 目錄輸入也要拒絕一般檔與目錄以外的東西（FIFO）
if command -v mkfifo >/dev/null 2>&1; then
  make_portable "$WORK/bad-special" 1.2.3
  if mkfifo "$WORK/bad-special/share/viplestream-server/pipe" 2>/dev/null; then
    bash "$BUILD" "$WORK/bad-special" -o "$WORK/out-special" > "$WORK/neg.out" 2> "$WORK/neg.err"
    expect_rc "directory input with FIFO fails" 1 $?
    check "non-regular directory entry is reported" has "$WORK/neg.err" "not a regular file or directory"
    check "no output on FIFO directory input" \
      test -z "$(find "$WORK/out-special" -name '*.deb' -print 2>/dev/null)"
  else
    skip "directory input with FIFO (mkfifo failed on this filesystem)"
  fi
else
  skip "directory input with FIFO (mkfifo not installed)"
fi

# 符號連結（Windows Git Bash 可能無法建立）
if make_symlink /etc/passwd "$WORK/portable-1.2.3/share/viplestream-server/link" 2>/dev/null; then
  rm -f -- "$WORK/portable-1.2.3/share/viplestream-server/link"
  STAGE_LINK=$WORK/stage-link
  rm -rf -- "$STAGE_LINK"
  mkdir -p -- "$STAGE_LINK"
  cp -a -- "$WORK/portable-1.2.3" "$STAGE_LINK/viplestream-server"
  make_symlink /etc/passwd "$STAGE_LINK/viplestream-server/link" || true
  if [ -L "$STAGE_LINK/viplestream-server/link" ]; then
    tar -C "$STAGE_LINK" -czf "$WORK/bad-link.tar.gz" viplestream-server
    bash "$BUILD" "$WORK/bad-link.tar.gz" -o "$WORK/out-link" > "$WORK/neg.out" 2> "$WORK/neg.err"
    expect_rc "archive with symlink member fails" 1 $?
    check "symlink member is reported" has "$WORK/neg.err" "special archive member"
  else
    skip "archive symlink member (could not create a symlink on this filesystem)"
  fi
else
  skip "archive symlink member (could not create a symlink on this filesystem)"
fi

# 路徑穿越成員
TRAV=$WORK/trav
rm -rf -- "$TRAV"
mkdir -p -- "$TRAV/safe"
printf 'x\n' > "$TRAV/safe/escape.txt"
if tar -C "$TRAV" -cf "$WORK/bad-traverse.tar" --transform='s|^safe|../escape|' safe 2>/dev/null; then
  if tar -tf "$WORK/bad-traverse.tar" | grep -q '\.\./'; then
    bash "$BUILD" "$WORK/bad-traverse.tar" -o "$WORK/out-traverse" > "$WORK/neg.out" 2> "$WORK/neg.err"
    expect_rc "archive with .. member fails" 1 $?
    check "path traversal member is reported" has "$WORK/neg.err" "refusing archive member"
  else
    skip "archive with .. member (this tar normalizes the path)"
  fi
else
  skip "archive with .. member (could not create the test archive)"
fi

echo "== result: $PASS passed, $FAIL failed, $SKIP skipped"
if [ "$FAIL" -gt 0 ]; then
  exit 1
fi
exit 0
