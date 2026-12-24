#!/usr/bin/env bash
# VipleStream § LINUX-PORTABLE §6 — 把已經建好的可攜 server 目錄包成薄殼 .deb。
#
# 輸入是 build-portable.sh 產出的可攜目錄（viplestream-server/…）或它的壓縮檔
# （.tar.zst、.tar.gz、.tar.xz、.tar）。輸出是
# VipleStream-Server-<版號>-linux-x64-portable.deb；套件名稱是
# viplestream-server-portable，跟正式的 viplestream-server 衝突（Conflicts），
# 不會被自我更新挑成正規的 .deb，也不會被 --self-update <本機檔案> 解析成正式版號。
#
# 套件只把同一份可攜目錄裝到 /opt/viplestream-server/<版號>/，不安裝或覆寫任何
# 使用者的設定、配對資料。安裝、升級、移除都呼叫目錄內的 install.sh，不在維護
# 腳本裡重做 setcap、udev、systemd unit 或刪檔規則。移除時不帶 --purge，設定與
# 配對資料會留著。
#
# 有 dpkg-deb 就用 --root-owner-group 建包；沒有時（例如 Windows Git Bash 的
# 測試）用 tar+gzip 與 ar 格式直接組，不需要 root 或網路。
# 使用者看得到的訊息用英文；註解用繁體中文。

set -euo pipefail
export LC_ALL=C

SCRIPT_DIR=$(CDPATH= cd -P -- "$(dirname -- "$0")" && pwd)
SUNSHINE_DIR=$(CDPATH= cd -P -- "$SCRIPT_DIR/../.." && pwd)
LAYOUT_COMMON="$SUNSHINE_DIR/packaging/linux/portable/layout-common.sh"

PACKAGE_NAME=viplestream-server-portable
CONFLICTS_NAME=viplestream-server
OUTPUT_SUFFIX=-linux-x64-portable.deb
INSTALL_ROOT=/opt/viplestream-server

# 與 check-portable-deps.sh 的允許清單對應的系統函式庫；靜態連結的 boost、curl、
# openssl、miniupnpc、opus、libevdev、numa、libcap 不列進來。t64 過渡期的套件名稱
# 用「新名 | 舊名」涵蓋較舊與較新的 Debian／Ubuntu。
DEPENDS_LIST="libc6 (>= 2.35), libasound2t64 | libasound2, libdbus-1-3, libdrm2, libegl1, libgbm1, libgl1, libglib2.0-0t64 | libglib2.0-0, libopengl0, libpipewire-0.3-0, libpulse0, libudev1, libva-drm2, libva-x11-2, libva2, libvulkan1, libwayland-client0, libx11-6, libx11-xcb1, libxcb-shm0, libxcb1, libxfixes3, libxrandr2, libxtst6"

die() {
  printf 'error: %s\n' "$*" >&2
  exit 1
}

info() {
  printf 'build-portable-deb: %s\n' "$*" >&2
}

usage() {
  cat <<'EOF'
usage: build-portable-deb.sh [-o OUTDIR] <portable-dir | portable.tar.zst>
       build-portable-deb.sh <portable-dir | portable.tar.zst> [OUTDIR]

Build a thin .deb shell from an already built portable VipleStream Server tree.
The output is OUTDIR/VipleStream-Server-<version>-linux-x64-portable.deb
(default OUTDIR is the current directory). It needs no root privileges.

Options:
  -o, --output DIR   output directory (default: .)
  -h, --help         show this help
EOF
}

WORK=
TMP_FINAL=
cleanup() {
  if declare -F manifest_cleanup >/dev/null 2>&1; then
    manifest_cleanup || true
  fi
  if [[ -n "$TMP_FINAL" && -e "$TMP_FINAL" ]]; then
    rm -f -- "$TMP_FINAL" || true
  fi
  if [[ -n "$WORK" && -d "$WORK" ]]; then
    rm -rf -- "$WORK" || true
  fi
}
trap cleanup EXIT

if [[ -L "$LAYOUT_COMMON" || ! -f "$LAYOUT_COMMON" ]]; then
  die "layout helper not found: $LAYOUT_COMMON"
fi
# shellcheck disable=SC1090
. "$LAYOUT_COMMON"

INPUT=
OUTDIR=.
OUTDIR_SET=0
while [[ $# -gt 0 ]]; do
  case "$1" in
    -h|--help)
      usage
      exit 0
      ;;
    -o|--output)
      [[ $# -ge 2 ]] || die "$1 needs a directory"
      OUTDIR=$2
      OUTDIR_SET=1
      shift 2
      ;;
    --output=*)
      OUTDIR=${1#--output=}
      OUTDIR_SET=1
      shift
      ;;
    --)
      shift
      break
      ;;
    -*)
      usage >&2
      die "unknown option: $1"
      ;;
    *)
      if [[ -z "$INPUT" ]]; then
        INPUT=$1
      elif [[ "$OUTDIR_SET" = 0 ]]; then
        OUTDIR=$1
        OUTDIR_SET=1
      else
        usage >&2
        die "only one input and one output directory are accepted"
      fi
      shift
      ;;
  esac
done
for arg in "$@"; do
  if [[ -z "$INPUT" ]]; then
    INPUT=$arg
  elif [[ "$OUTDIR_SET" = 0 ]]; then
    OUTDIR=$arg
    OUTDIR_SET=1
  else
    usage >&2
    die "only one input and one output directory are accepted"
  fi
done
[[ -n "$INPUT" ]] || { usage >&2; die "input path is required"; }
[[ -n "$OUTDIR" ]] || die "output directory is empty"

# 可攜目錄或壓縮檔的樹根：直接是樹，或是唯一一個 viplestream-server/ 包裝目錄。
locate_tree_root() {
  local base=$1 root
  if [[ -f "$base/MANIFEST.sha256" && ! -L "$base/MANIFEST.sha256" ]]; then
    printf '%s\n' "$base"
    return 0
  fi
  if [[ -d "$base/viplestream-server" && ! -L "$base/viplestream-server" \
    && -f "$base/viplestream-server/MANIFEST.sha256" && ! -L "$base/viplestream-server/MANIFEST.sha256" ]]; then
    root=$(find "$base" -mindepth 1 -maxdepth 1 ! -name viplestream-server -print)
    if [[ -n "$root" ]]; then
      printf 'error: input has extra top-level entries: %s\n' "$root" >&2
      return 1
    fi
    printf '%s\n' "$base/viplestream-server"
    return 0
  fi
  printf 'error: not a portable tree (MANIFEST.sha256 missing): %s\n' "$base" >&2
  return 1
}

# 目錄輸入也要拒絕一般檔與目錄以外的東西（symlink 由 verify_manifest 拒絕；這裡擋 FIFO、socket、device 等）
validate_tree_types() {
  local tree=$1 report=$WORK/tree-types.txt first
  : > "$report" || die "cannot create temporary file for tree type check"
  find "$tree" -mindepth 1 \( ! -type f ! -type d ! -type l \) -print > "$report" 2>/dev/null \
    || die "cannot inspect portable tree: $tree"
  if [[ -s "$report" ]]; then
    IFS= read -r first < "$report" || first=
    die "refusing special file in portable tree (not a regular file or directory): ${first:-$tree}"
  fi
}

# 單一成員名稱不得是絕對路徑、含反斜線、空元件、.、..，或以 - 開頭的元件
#（與 layout-common.sh 的 viple_member_name_ok 相同規則）。
archive_member_name_ok() {
  local name=$1 rest comp
  [[ -n "$name" ]] || return 1
  case "$name" in
    /*|*\\*) return 1 ;;
  esac
  rest=$name
  while [[ -n "$rest" ]]; do
    comp=${rest%%/*}
    case "$comp" in
      ""|.|..|-*) return 1 ;;
    esac
    if [[ "$rest" == "$comp" ]]; then
      break
    fi
    rest=${rest#*/}
  done
  return 0
}

validate_archive() {
  local tarfile=$1 names=$2 types=$3 raw name line
  tar -tf "$tarfile" > "$names" || die "cannot list archive members"
  local count=0
  while IFS= read -r raw || [[ -n "$raw" ]]; do
    [[ -n "$raw" ]] || continue
    name=$raw
    while [[ "$name" == ./* ]]; do
      name=${name#./}
    done
    while [[ "$name" == */ && "$name" != / ]]; do
      name=${name%/}
    done
    # tar -cf ... . 會列出根目錄自己（./）。其他空名稱或 "." 都不接受。
    if [[ -z "$name" ]]; then
      continue
    fi
    archive_member_name_ok "$name" || die "refusing archive member: $raw"
    count=$((count + 1))
  done < "$names"
  [[ "$count" -gt 0 ]] || die "archive is empty"

  tar -tvf "$tarfile" > "$types" || die "cannot list archive member types"
  while IFS= read -r line || [[ -n "$line" ]]; do
    [[ -n "$line" ]] || continue
    case "$line" in
      -*|d*) ;;
      *) die "refusing special archive member: $line" ;;
    esac
  done < "$types"
}

extract_archive() {
  local archive=$1 dest=$2 tarfile
  tarfile="$WORK/archive.tar"
  case "$archive" in
    *.tar.zst|*.tzst)
      command -v zstd >/dev/null 2>&1 || die "zstd is required to read $archive"
      zstd -dc -- "$archive" > "$tarfile" || die "cannot decompress $archive"
      ;;
    *.tar.gz|*.tgz)
      command -v gzip >/dev/null 2>&1 || die "gzip is required to read $archive"
      gzip -dc -- "$archive" > "$tarfile" || die "cannot decompress $archive"
      ;;
    *.tar.xz|*.txz)
      command -v xz >/dev/null 2>&1 || die "xz is required to read $archive"
      xz -dc -- "$archive" > "$tarfile" || die "cannot decompress $archive"
      ;;
    *.tar)
      cat -- "$archive" > "$tarfile" || die "cannot read $archive"
      ;;
    *)
      die "unsupported archive format (use .tar.zst, .tar.gz, .tar.xz, or .tar): $archive"
      ;;
  esac
  validate_archive "$tarfile" "$WORK/members.txt" "$WORK/member-types.txt"
  mkdir -p -- "$dest"
  tar -xf "$tarfile" -C "$dest" --no-same-owner --no-same-permissions \
    || die "cannot extract $archive"
}

read_tree_version() {
  local verfile=$1 line found=
  while IFS= read -r line || [[ -n "$line" ]]; do
    case "$line" in
      ""|"#"*) continue ;;
    esac
    # 和 build-portable.sh／install.sh 一樣取第一行第一個欄位（版號後面可接 build id）。
    set -f
    # shellcheck disable=SC2086
    set -- $line
    set +f
    found=${1:-}
    break
  done < "$verfile"
  printf '%s\n' "$found"
}

# 供 fallback 使用的 ar 成員寫入。名稱欄位 16、mtime 12、uid 6、gid 6、mode 8、
# size 10、結尾 `\n（0x60 0x0a），資料長度為奇數時補一個換行。
ar_append() {
  local out=$1 name=$2 file=$3 mode=$4 size
  size=$(wc -c < "$file" | tr -d '[:space:]')
  # 直接寫入不能用命令替換取 header：命令替換會吃掉結尾的換行，欄位會少一個 byte。
  printf '%-16s%-12s%-6s%-6s%-8s%-10s`\n' "${name}/" 0 0 0 "$mode" "$size" >> "$out"
  cat -- "$file" >> "$out"
  if [[ $((size % 2)) -eq 1 ]]; then
    printf '\n' >> "$out"
  fi
}

build_with_dpkg_deb() {
  local pkg=$1 out=$2
  dpkg-deb --root-owner-group -Zgzip --build "$pkg" "$out" >/dev/null
}

build_with_ar_tar() {
  local pkg=$1 out=$2
  local debian_binary="$WORK/debian-binary"
  local control_tar="$WORK/control.tar.gz"
  local data_tar="$WORK/data.tar.gz"
  printf '2.0\n' > "$debian_binary"
  tar -C "$pkg/DEBIAN" --owner=0 --group=0 --numeric-owner -cf - . \
    | gzip -n -c > "$control_tar" || die "cannot build control.tar.gz"
  tar -C "$pkg" --owner=0 --group=0 --numeric-owner -cf - ./opt \
    | gzip -n -c > "$data_tar" || die "cannot build data.tar.gz"
  : > "$out"
  printf '!<arch>\n' >> "$out"
  ar_append "$out" debian-binary "$debian_binary" 100644
  ar_append "$out" control.tar.gz "$control_tar" 100644
  ar_append "$out" data.tar.gz "$data_tar" 100644
}

write_control() {
  local control=$1 version=$2 installed_kb=$3
  cat > "$control" <<EOF
Package: $PACKAGE_NAME
Version: $version
Section: games
Priority: optional
Architecture: amd64
Installed-Size: $installed_kb
Depends: $DEPENDS_LIST
Conflicts: $CONFLICTS_NAME
Maintainer: VipleStream <noreply@users.noreply.github.com>
Description: VipleStream Server portable thin package
 Runs VipleStream Server from a portable directory under
 $INSTALL_ROOT/<version>. Install, upgrade, and removal call the
 bundled install.sh so setcap, udev rules, and the user unit match
 the portable installation. User configuration and pairing data are
 never modified.
EOF
  chmod 0644 -- "$control"
}

write_postinst() {
  local script=$1 version=$2
  cat > "$script" <<EOF
#!/bin/sh
# 安裝與升級：沿用可攜目錄裡的 install.sh，由它處理權限、裝置規則、使用者服務與 current。
set -e
PATH=/usr/sbin:/usr/bin:/sbin:/bin
export PATH

case "\${1:-}" in
  configure|abort-upgrade|abort-remove|abort-deconfigure)
    if [ -L "$INSTALL_ROOT/$version/install.sh" ] || [ ! -f "$INSTALL_ROOT/$version/install.sh" ]; then
      echo "viplestream-server-portable: $INSTALL_ROOT/$version/install.sh is missing or a symlink" >&2
      exit 1
    fi
    exec /bin/sh "$INSTALL_ROOT/$version/install.sh" --system --from-package
    ;;
  *)
    exit 0
    ;;
esac
EOF
  chmod 0755 -- "$script"
}

write_prerm() {
  local script=$1 version=$2
  cat > "$script" <<EOF
#!/bin/sh
# 移除：交給同一份 install.sh 的 --uninstall；不帶清除設定的選項，設定與配對資料保留。
# 升級時不呼叫，讓新版的 postinst 接手切換 current。
set -e
PATH=/usr/sbin:/usr/bin:/sbin:/bin
export PATH

case "\${1:-}" in
  remove)
    if [ -L "$INSTALL_ROOT/$version/install.sh" ]; then
      echo "viplestream-server-portable: $INSTALL_ROOT/$version/install.sh is a symlink" >&2
      exit 1
    fi
    if [ -f "$INSTALL_ROOT/$version/install.sh" ]; then
      /bin/sh "$INSTALL_ROOT/$version/install.sh" --system --uninstall
    fi
    ;;
  upgrade|deconfigure|failed-upgrade)
    ;;
  *)
    ;;
esac
exit 0
EOF
  chmod 0755 -- "$script"
}

# --- 輸入 ---
[[ -e "$INPUT" || -L "$INPUT" ]] || die "input not found: $INPUT"
if [[ -L "$INPUT" ]]; then
  die "input is a symlink: $INPUT"
fi

WORK=$(mktemp -d "${TMPDIR:-/tmp}/viplestream-deb.XXXXXX") || die "mktemp failed"
if [[ -d "$INPUT" ]]; then
  TREE_DIR=$(locate_tree_root "$INPUT") || exit 1
elif [[ -f "$INPUT" ]]; then
  info "extracting $INPUT"
  extract_archive "$INPUT" "$WORK/extract"
  TREE_DIR=$(locate_tree_root "$WORK/extract") || exit 1
else
  die "input is neither a directory nor a regular file: $INPUT"
fi
validate_tree_types "$TREE_DIR"

if ! verify_manifest "$TREE_DIR"; then
  die "portable tree failed MANIFEST.sha256 verification: $TREE_DIR"
fi
for required in VERSION install.sh layout-common.sh bin/viplestream-server; do
  if [[ -L "$TREE_DIR/$required" || ! -f "$TREE_DIR/$required" ]]; then
    die "portable tree is missing $required: $TREE_DIR"
  fi
done

VERSION=$(read_tree_version "$TREE_DIR/VERSION")
if ! viple_version_ok "$VERSION"; then
  die "invalid VERSION in portable tree: ${VERSION:-<empty>}"
fi
case "$VERSION" in
  [0-9]*.[0-9]*.[0-9]*) ;;
  *) die "VERSION must look like X.Y.Z for a Debian package: $VERSION" ;;
esac

OUT_BASENAME="VipleStream-Server-${VERSION}${OUTPUT_SUFFIX}"
# 正式資產名是 VipleStream-Server-<版號>-linux-x64.deb；這個後綴不能變成它。
if [[ "$OUT_BASENAME" == "VipleStream-Server-${VERSION}-linux-x64.deb" \
  || "$OUT_BASENAME" == "VipleStream-Server-${VERSION}-linux-x64.tar.zst" ]]; then
  die "refusing output name that matches a release asset: $OUT_BASENAME"
fi

# --- 暫存套件樹 ---
PKG=$WORK/pkg
DEBIAN=$PKG/DEBIAN
PAYLOAD=$PKG$INSTALL_ROOT/$VERSION
mkdir -p -- "$DEBIAN" "$PAYLOAD"

# 可攜目錄裡的檔案原樣放進版號目錄；擁有者由 dpkg-deb／tar 統一根據 root。
cp -a -- "$TREE_DIR"/. "$PAYLOAD"/ || die "cannot copy portable tree"
# 套件裡的檔案不給 group／other 寫；執行檔與 install.sh 保持可執行。
chmod -R u=rwX,go=rX -- "$PAYLOAD"
chmod 0755 -- "$PAYLOAD/install.sh" "$PAYLOAD/bin/viplestream-server"
chmod 0644 -- "$PAYLOAD/layout-common.sh"

INSTALLED_KB=$(du -sk -- "$PKG/opt" | awk '{print $1}')
[[ "$INSTALLED_KB" =~ ^[0-9]+$ ]] || die "cannot calculate Installed-Size"

write_control "$DEBIAN/control" "$VERSION" "$INSTALLED_KB"
write_postinst "$DEBIAN/postinst" "$VERSION"
write_prerm "$DEBIAN/prerm" "$VERSION"
# 套件管理員執行的維護腳本必須是系統工具找得到的固定路徑；腳本內容只呼叫
# 套件內的 install.sh，不在這裡複製第二份安裝或移除邏輯。
chmod 0755 -- "$DEBIAN" "$PKG/opt" "$PKG/opt/viplestream-server" "$PKG/opt/viplestream-server/$VERSION"

mkdir -p -- "$OUTDIR" || die "cannot create output directory: $OUTDIR"
OUTDIR=$(CDPATH= cd -P -- "$OUTDIR" && pwd) || die "cannot resolve output directory"
OUT="$OUTDIR/$OUT_BASENAME"
TMP_DEB="$WORK/$OUT_BASENAME"
rm -f -- "$TMP_DEB"

if command -v dpkg-deb >/dev/null 2>&1; then
  info "building with dpkg-deb"
  build_with_dpkg_deb "$PKG" "$TMP_DEB" || die "dpkg-deb --build failed"
else
  info "dpkg-deb not found; building ar archive with tar and gzip"
  command -v tar >/dev/null 2>&1 || die "tar is required"
  command -v gzip >/dev/null 2>&1 || die "gzip is required"
  build_with_ar_tar "$PKG" "$TMP_DEB"
fi

[[ -s "$TMP_DEB" ]] || die "package output is empty"
# 先放到輸出目錄裡的暫存檔再改名，跨檔案系統時不會留下寫到一半的 .deb。
# 用 mktemp 在輸出目錄建立，不跟固定檔名搶先或撞名。
TMP_FINAL=$(mktemp "$OUTDIR/.$OUT_BASENAME.new.XXXXXX") || die "cannot create temporary file in output directory: $OUTDIR"
cp -- "$TMP_DEB" "$TMP_FINAL" || die "cannot copy package into $OUTDIR"
chmod 0644 -- "$TMP_FINAL" || die "cannot set permissions on $TMP_FINAL"
mv -f -- "$TMP_FINAL" "$OUT" || die "cannot move package into place"
TMP_FINAL=
printf '%s\n' "$OUT"
