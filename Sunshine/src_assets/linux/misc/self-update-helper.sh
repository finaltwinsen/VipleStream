#!/bin/sh
# VipleStream §SELF-UPDATE (4) — package install helper for the host's self-update.
#
# Installed root-owned at a fixed path (<prefix>/libexec/viplestream-server/self-update) and run
# through pkexec (or passwordless sudo) by the server. The fixed path is what lets the polkit
# action app.viplestream.server.self-update (see packaging/linux/*.policy.in) match this program,
# so the authentication dialog shows a readable message, and root no longer executes a script
# stored in a user's directory.
#
# 這份檔案同時是 src/self_update.cpp 的內嵌備援腳本 kLinuxScript 的唯一來源：建置時由
# cmake/compile_definitions/common.cmake 讀進產生的標頭（self_update_helper_script.h），
# 所以只改這裡就好，不要在 self_update.cpp 另外維護一份。
# 這支腳本會被 sh 直接讀（.deb 安裝的 helper），也會被包進 C++ raw string（分隔字 VIPLESH），
# 因此內容裡不可出現「右括號＋VIPLESH＋雙引號」這個序列。
#
# ⚠ 安全前提（2026-11-20 審查 F1）：這支 helper **不驗套件來源**。sha256 由呼叫端給，
#   Package／Version 檢查擋不住自製的 viplestream-server 套件，而套件的 maintainer script 以 root 執行——
#   也就是「通過授權＝以 root 執行任意程式碼」。安全性完全建立在每次都要管理者密碼上：
#   不可把 polkit 政策的 auth_admin 放寬成 yes 或 auth_admin_keep，不可替這支 helper 加 sudoers NOPASSWD
#   或 polkit rules 放行。要做無人值守更新，先做 root 側的套件簽章驗證。
#
# 這裡做的是縱深防禦（審查 F2／F5／F6）：
#   - 參數格式：套件路徑必須是絕對路徑、一般檔案（不是 symlink）；sha256 必須剛好 64 個小寫十六進位字元
#     （不再接受 "-" 略過驗證）；reinstall 只接受 0 或 1。
#   - 先把套件複製到 root 擁有、其他人不可寫的目錄，之後驗證與安裝只用那份副本，
#     呼叫端在驗證之後換檔也影響不到安裝（TOCTOU）。
#   - 拒絕降版：套件版本低於已安裝版本就不裝；同版只在 reinstall=1 時加 --reinstall。
#   - 安裝前先確認裝得了：有 apt-get 時先跑 apt-get -s install（模擬），失敗就不執行真正的安裝、
#     不停服務、不動舊檔，也不改跑 dpkg -i（dpkg -i 會先拆封新版才發現相依不符，留下半套）。
#     沒有 apt-get 的系統才直接用 dpkg，且先用 dpkg --dry-run（舊 dpkg 退回 --no-act）與比對
#     Depends 確認相依都滿足；模擬被鎖住／暫時失敗回 2，套件本身裝不了回 7。
#   - dpkg 狀態是半套（iU、iF、iH、iW、it、reinst-required 等）時重新拆封同一版或裝上新版，下一次更新要能修復。
#
# Usage:
#   self-update <package.deb> <sha256 hex> <reinstall: 0 | 1>
#   self-update --portable <archive.tar.zst> <sha256 hex> <install-root> <reinstall: 0 | 1>
#   self-update --portable-managed <archive.tar.zst> <sha256 hex> <install-root> <reinstall: 0 | 1> <server config dir>
#   self-update --portable-setcap <install-root>
# Exit: 0 installed; 2 install failed (temporary / may be incomplete); 3 interrupted;
#       4 rejected (bad arguments / verification failed);
#       5 the .deb is installed but the new program does not start;
#       6 portable: rolled back like 2, but the previous version was not staying up before the update either;
#       7 this .deb cannot be installed on this PC (dependencies are not satisfied / package rejected); nothing was changed.
#
# --portable 只搬檔、核對 MANIFEST、setcap、切 current。不執行套件裡的 install.sh 或任何維護腳本。
# 使用者模式（~/.local/opt）搬檔不需要 root；--portable-setcap 才要 root。
PATH=/usr/sbin:/usr/bin:/sbin:/bin
export PATH
export DEBIAN_FRONTEND=noninteractive
umask 077

# cmake 把 layout-common.sh 接在這份檔前面時，函式已經在了。單獨安裝時再 source 旁邊那份。
if [ -z "${viple_layout_loaded:-}" ]; then
  _viple_layout_base=$(CDPATH= cd -P -- "$(dirname -- "$0")" && pwd) || {
    echo "cannot locate helper directory" >&2
    exit 4
  }
  _viple_layout_sh=$_viple_layout_base/layout-common.sh
  if [ -L "$_viple_layout_sh" ] || [ ! -f "$_viple_layout_sh" ]; then
    echo "refusing to load layout helper: $_viple_layout_sh" >&2
    exit 4
  fi
  # shellcheck disable=SC1090
  . "$_viple_layout_sh"
fi

if [ "${1:-}" = "--portable" ]; then
  [ "$#" -eq 5 ] || { echo "usage: self-update --portable <archive> <sha256> <install-root> <0|1>"; exit 4; }
  viple_portable_apply "$2" "$3" "$4" "$5"
  exit $?
fi
if [ "${1:-}" = "--portable-managed" ]; then
  [ "$#" -eq 6 ] || { echo "usage: self-update --portable-managed <archive> <sha256> <install-root> <0|1> <config dir>"; exit 4; }
  shift
  viple_portable_managed "$@"
  exit $?
fi
if [ "${1:-}" = "--portable-setcap" ]; then
  [ "$#" -eq 2 ] || { echo "usage: self-update --portable-setcap <install-root>"; exit 4; }
  viple_portable_setcap "$2"
  exit $?
fi

[ "$#" -eq 3 ] || { echo "usage: self-update <package.deb> <sha256> <0|1>"; exit 4; }
SRC="$1"; SHA="$2"; REINSTALL="$3"

# --- 參數格式 ---
case "$SRC" in
  /*) ;;
  *) echo "package path must be absolute: $SRC"; exit 4 ;;
esac
if [ -L "$SRC" ] || [ ! -f "$SRC" ]; then
  echo "package not found or not a regular file: $SRC"
  exit 4
fi
case "$SHA" in
  '' | *[!0-9a-f]*) echo "invalid sha256 (need 64 lowercase hex digits)"; exit 4 ;;
esac
[ "${#SHA}" -eq 64 ] || { echo "invalid sha256 (need 64 lowercase hex digits)"; exit 4; }
case "$REINSTALL" in
  0 | 1) ;;
  *) echo "invalid reinstall flag: $REINSTALL"; exit 4 ;;
esac

# --- 複製到 root 專用目錄（之後只用副本）---
CACHE_BASE=/var/cache/viplestream-server
CACHE="$CACHE_BASE/update"
if [ -L "$CACHE_BASE" ] || [ -L "$CACHE" ]; then
  echo "refusing symlinked cache directory"
  exit 4
fi
install -d -m 0755 -o root -g root "$CACHE_BASE" || { echo "cannot create $CACHE_BASE"; exit 4; }
install -d -m 0700 -o root -g root "$CACHE" || { echo "cannot create $CACHE"; exit 4; }
[ "$(stat -c '%u %a' "$CACHE" 2>/dev/null)" = "0 700" ] || { echo "unsafe cache directory: $CACHE"; exit 4; }
WORK=$(mktemp -d "$CACHE/pkg.XXXXXXXXXX") || { echo "mktemp failed"; exit 4; }
trap 'rm -rf "$WORK"' EXIT
trap 'exit 3' HUP INT TERM
# apt-get 只把結尾是 .deb、含 / 的參數當成本機檔案，所以副本固定叫 package.deb
DEB="$WORK/package.deb"
# 審查 11-21：cp 預設會跟隨符號連結。上面的 [ -L "$SRC" ] 與這裡的複製之間，來源可能被換成符號連結，
# 跟隨複製會把連結目標的內容讀進來。-P 原樣複製連結，下一行的 [ -L "$DEB" ] 就會擋下。
cp -P -- "$SRC" "$DEB" || { echo "cannot copy package"; exit 4; }
if [ -L "$DEB" ] || [ ! -f "$DEB" ]; then
  echo "copied package is not a regular file"
  exit 4
fi

# --- 驗證副本 ---
GOT=$(sha256sum "$DEB" 2>/dev/null) || { echo "sha256sum failed"; exit 4; }
GOT="${GOT%% *}"
[ "$GOT" = "$SHA" ] || { echo "sha256 mismatch"; exit 4; }
PKG=$(dpkg-deb -f "$DEB" Package 2>/dev/null)
[ "$PKG" = "viplestream-server" ] || { echo "unexpected package name: $PKG"; exit 4; }
NEWV=$(dpkg-deb -f "$DEB" Version 2>/dev/null)
case "$NEWV" in
  [0-9]*) ;;
  *) echo "invalid package version: $NEWV"; exit 4 ;;
esac
case "$NEWV" in
  *[!0-9A-Za-z.+~:-]*) echo "invalid package version: $NEWV"; exit 4 ;;
esac

# --- 拒絕降版 ---
# 審查 11-21：dpkg --compare-versions 在版本字串語法不合法時回傳 2。舊的 lt 只把回傳 0 當成降版，
# 回傳 2 會被 if 當成不成立而放行。改成「不是大於或等於就拒絕」（回傳 1 或 2 都拒絕）。
# 比較前先 validate-version，不論有沒有已安裝版本；語法不合法就拒絕。
dpkg --validate-version "$NEWV" || { echo "invalid package version: $NEWV"; exit 4; }

# --- dpkg 狀態解析與安裝前檢查 ---
# 設定 vq_state=ok|partial|absent 與 vq_version。第二欄（目前狀態）只有 i 才算裝好；
# 第一欄是待移除／待清除（r、p）也算半套，第三欄 R（reinst-required）同樣要重裝。
# iU（已拆封未設定）、iF（設定到一半）、iH、iW、it 等都在這裡歸成 partial。
viple_parse_pkg_status() {
  vq_abbrev=$(printf '%s' "$1" | tr -d ' \t\r\n')
  vq_version=$2
  vq_desired=${vq_abbrev%"${vq_abbrev#?}"}
  vq_rest=${vq_abbrev#?}
  vq_status=${vq_rest%"${vq_rest#?}"}
  vq_error=${vq_rest#?}
  vq_error=${vq_error%"${vq_error#?}"}
  vq_state=absent
  if [ -z "$vq_abbrev" ]; then
    vq_version=
  elif [ "$vq_status" = n ] || [ "$vq_status" = c ]; then
    vq_state=absent  # 沒裝過、或只剩設定檔（rc）：不比版
    vq_version=
  elif [ "$vq_status" = i ] && [ "$vq_error" != R ] && [ "$vq_desired" != r ] && [ "$vq_desired" != p ]; then
    vq_state=ok
  else
    vq_state=partial
  fi
}

# shellcheck disable=SC2016  # ${...} 是 dpkg-query 的欄位格式，不是 shell 展開
viple_query_pkg() {
  vq_raw=$(dpkg-query -W -f='${db:Status-Abbrev}|${Version}' "$1" 2>/dev/null) || vq_raw=""
  vq_abbrev=${vq_raw%%|*}
  if [ "$vq_abbrev" = "$vq_raw" ]; then
    viple_parse_pkg_status "" ""
  else
    viple_parse_pkg_status "$vq_abbrev" "${vq_raw#*|}"
  fi
}

viple_trim_text() {
  vt_out=$(printf '%s' "$1" | sed 's/^[[:space:]]*//;s/[[:space:]]*$//')
}

# apt／dpkg 的失敗是暫時性的（鎖、磁碟、唯讀檔系統、I/O、網路）還是套件本身裝不了。
# 設定 vf_kind=lock|space|io|network|broken|other，讓最後一行能寫出看得懂的原因。
viple_failure_kind() {
  vf_kind=other
  [ -n "$1" ] || return 0
  if printf '%s\n' "$1" | grep -Eqi 'another process using it|held by process|could not get lock|could not open lock file|unable to (acquire|lock)|failed to lock'; then
    vf_kind=lock
  elif printf '%s\n' "$1" | grep -Eqi 'no space left|not enough free space|enough free space'; then
    vf_kind=space
  elif printf '%s\n' "$1" | grep -Eqi 'read-only file system|input/output error'; then
    vf_kind=io
  elif printf '%s\n' "$1" | grep -Eqi 'temporary failure|connection failed'; then
    vf_kind=network
  elif printf '%s\n' "$1" | grep -Eqi 'fix-broken install|dpkg was interrupted'; then
    # 系統裡別的套件是壞的：修好就裝得了，不算這一版裝不了
    vf_kind=broken
  fi
  return 0
}

viple_failure_transient() {
  viple_failure_kind "$1"
  [ "$vf_kind" != other ]
}

# 單一 Depends 項目：名稱可帶 :any/:native、[arch]、<profile>；有版本條件時用 dpkg --compare-versions。
viple_dep_alt_ok() {
  vda_alt=$1
  viple_trim_text "$vda_alt"
  vda_alt=$vt_out
  [ -n "$vda_alt" ] || return 1
  vda_constraint=
  case "$vda_alt" in
    *'('*)
      vda_constraint=${vda_alt#*'('}
      vda_constraint=${vda_constraint%%')'*}
      vda_alt=${vda_alt%%'('*}
      ;;
  esac
  vda_alt=${vda_alt%%'['*}
  vda_alt=${vda_alt%%'<'*}
  vda_alt=${vda_alt%%:*}
  viple_trim_text "$vda_alt"
  vda_name=$vt_out
  case "$vda_name" in
    '' | *[!A-Za-z0-9.+-]*) return 1 ;;
  esac
  viple_query_pkg "$vda_name"
  [ "$vq_state" = ok ] || return 1
  viple_trim_text "$vda_constraint"
  vda_constraint=$vt_out
  [ -n "$vda_constraint" ] || return 0
  case "$vda_constraint" in
    '<<'*) vda_op='<<' ;;
    '<='*) vda_op='<=' ;;
    '>='*) vda_op='>=' ;;
    '>>'*) vda_op='>>' ;;
    '='*) vda_op='=' ;;
    '<'*) vda_op='<' ;;
    '>'*) vda_op='>' ;;
    *) return 1 ;;
  esac
  case "$vda_op" in
    '<<') vda_cmp=lt ;;
    '<=' | '<') vda_cmp=le ;;
    '=') vda_cmp=eq ;;
    '>=' | '>') vda_cmp=ge ;;
    '>>') vda_cmp=gt ;;
    *) return 1 ;;
  esac
  vda_want=${vda_constraint#"$vda_op"}
  viple_trim_text "$vda_want"
  vda_want=$vt_out
  [ -n "$vda_want" ] || return 1
  dpkg --compare-versions "$vq_version" "$vda_cmp" "$vda_want" 2>/dev/null || return 1
  return 0
}

# 沒有 apt 的系統也要先確認 .deb 的 Depends 全部滿足（每個逗號子句至少一個 | 選項成立）。
viple_deb_depends_ok() {
  vdd_field=$(dpkg-deb -f "$1" Depends 2>/dev/null) || vdd_field=""
  vdd_field=$(printf '%s' "$vdd_field" | tr '\n\r\t' '   ')
  viple_trim_text "$vdd_field"
  vdd_field=$vt_out
  [ -n "$vdd_field" ] || return 0
  vdd_rest=$vdd_field
  while [ -n "$vdd_rest" ]; do
    vdd_clause=${vdd_rest%%,*}
    if [ "$vdd_clause" = "$vdd_rest" ]; then
      vdd_rest=
    else
      vdd_rest=${vdd_rest#*,}
    fi
    viple_trim_text "$vdd_clause"
    vdd_clause=$vt_out
    [ -n "$vdd_clause" ] || continue
    vdd_ok=0
    vdd_alts=$vdd_clause
    while [ -n "$vdd_alts" ]; do
      vdd_alt=${vdd_alts%%|*}
      if [ "$vdd_alt" = "$vdd_alts" ]; then
        vdd_alts=
      else
        vdd_alts=${vdd_alts#*|}
      fi
      if viple_dep_alt_ok "$vdd_alt"; then
        vdd_ok=1
        break
      fi
    done
    if [ "$vdd_ok" != 1 ]; then
      vdd_msg="missing dependency: $vdd_clause"
      return 1
    fi
  done
  return 0
}

# 沒有 apt 時先跑 dpkg --dry-run（舊版只認 --no-act）。回 0 可繼續、2 暫時性、3 不支援模擬只靠 Depends、7 裝不了。
viple_dpkg_dry_run() {
  vdr_out=$(LC_ALL=C dpkg --dry-run -i "$1" 2>&1)
  vdr_rc=$?
  if [ "$vdr_rc" = 0 ]; then
    [ -n "$vdr_out" ] && printf '%s\n' "$vdr_out" >&2
    return 0
  fi
  if printf '%s\n' "$vdr_out" | grep -Eqi 'unknown option|unrecognized option|invalid option'; then
    vdr_out=$(LC_ALL=C dpkg --no-act -i "$1" 2>&1)
    vdr_rc=$?
    if [ "$vdr_rc" = 0 ]; then
      [ -n "$vdr_out" ] && printf '%s\n' "$vdr_out" >&2
      return 0
    fi
    if printf '%s\n' "$vdr_out" | grep -Eqi 'unknown option|unrecognized option|invalid option'; then
      [ -n "$vdr_out" ] && printf '%s\n' "$vdr_out" >&2
      echo "WARN: this dpkg cannot simulate an install; relied on the Depends check" >&2
      return 3
    fi
  fi
  [ -n "$vdr_out" ] && printf '%s\n' "$vdr_out" >&2
  viple_failure_kind "$vdr_out"
  case "$vf_kind" in
    lock)
      echo "install postponed: dpkg is locked or the system is temporarily not ready; nothing was changed" >&2
      return 2
      ;;
    space)
      echo "install postponed: dpkg --dry-run failed: not enough disk space; nothing was changed" >&2
      return 2
      ;;
    io)
      echo "install postponed: dpkg --dry-run failed: filesystem I/O error; nothing was changed" >&2
      return 2
      ;;
  esac
  if [ -z "$vdr_out" ]; then
    echo "install postponed: dpkg --dry-run failed without a message (exit $vdr_rc); nothing was changed" >&2
    return 2
  fi
  echo "cannot install viplestream-server $NEWV on this PC: dpkg --dry-run rejected it; nothing was changed" >&2
  return 7
}

# 有 apt 時先模擬（-s）。輸出先留在記憶體，避免磁碟滿時連判斷都做不到。
# 回 0 才能真的安裝；鎖住／暫時失敗回 2（不記成這一版壞掉）；相依不滿足等回 7。
viple_apt_simulate() {
  vas_out=$(LC_ALL=C apt-get -s install "$@" "$DEB" 2>&1)
  vas_rc=$?
  [ -n "$vas_out" ] && printf '%s\n' "$vas_out" >&2
  [ "$vas_rc" = 0 ] && return 0
  viple_failure_kind "$vas_out"
  case "$vf_kind" in
    lock)
      echo "install postponed: apt-get simulation failed because apt is locked by another process; nothing was changed" >&2
      return 2
      ;;
    space)
      echo "install postponed: apt-get simulation failed: not enough disk space; nothing was changed" >&2
      return 2
      ;;
    io)
      echo "install postponed: apt-get simulation failed: filesystem I/O error; nothing was changed" >&2
      return 2
      ;;
    network)
      echo "install postponed: apt-get simulation failed: network error; nothing was changed" >&2
      return 2
      ;;
    broken)
      echo "install postponed: other packages on this system are broken (run: sudo apt --fix-broken install); nothing was changed" >&2
      return 2
      ;;
  esac
  echo "cannot install viplestream-server $NEWV on this PC: apt-get -s install rejected it (dependencies are not satisfied); previous version untouched" >&2
  return 7
}

# 真正的安裝：輸出照原樣進 log，再依最後輸出（鎖／磁碟／I/O／網路）寫出最後一行原因。
viple_apt_actual_install() {
  vap_out=$(LC_ALL=C apt-get install "$@" "$DEB" 2>&1)
  vap_rc=$?
  [ -n "$vap_out" ] && printf '%s\n' "$vap_out" >&2
  [ "$vap_rc" = 0 ] && return 0
  viple_failure_kind "$vap_out"
  case "$vf_kind" in
    lock)
      echo "install failed: apt-get is locked by another process; previous version may be incomplete (see messages above)" >&2
      ;;
    space)
      echo "install failed: not enough disk space; previous version may be incomplete (see messages above)" >&2
      ;;
    io)
      echo "install failed: filesystem I/O error; previous version may be incomplete (see messages above)" >&2
      ;;
    network)
      echo "install failed: network error while fetching dependencies; previous version may be incomplete (see messages above)" >&2
      ;;
    *)
      echo "install failed: apt-get install returned an error; previous version may be incomplete (see messages above)" >&2
      ;;
  esac
  return 2
}

# --- 拒絕降版 ---
# 審查 11-21：dpkg --compare-versions 在版本字串語法不合法時回傳 2。舊的 lt 只把回傳 0 當成降版，
# 回傳 2 會被 if 當成不成立而放行。改成「不是大於或等於就拒絕」（回傳 1 或 2 都拒絕）。
# 比較前先 validate-version，不論有沒有已安裝版本；語法不合法就拒絕。
viple_query_pkg viplestream-server
OLDV=$vq_version
PARTIAL=0
case "$vq_state" in
  absent) OLDV="" ;;  # 沒裝過、或只剩設定檔（rc）：不比
  partial) PARTIAL=1 ;;  # 半套：允許重裝修復，不讓舊狀態永遠卡住
  ok) ;;
esac
SAME=0
if [ -n "$OLDV" ]; then
  if ! dpkg --compare-versions "$NEWV" ge "$OLDV"; then
    echo "refusing downgrade: package $NEWV is older than installed $OLDV"
    exit 4
  fi
  dpkg --compare-versions "$NEWV" eq "$OLDV" && SAME=1
fi
if [ "$PARTIAL" = 1 ]; then
  echo "viplestream-server is in a partial dpkg state (${OLDV:-unknown}); will reinstall/configure it"
fi
echo "installing viplestream-server $NEWV (installed: ${OLDV:-none})"

# --- 安裝（只用副本）---
# 有 apt：先 apt-get -s install 模擬，不行就不執行真正的安裝（舊檔、舊行程都不動），也不再用
# dpkg -i 硬裝。同一版裝到一半時不能用 --reinstall（apt 會報「Internal Error, No file name」，實測 Ubuntu 26.04
# 與 Debian 12），改成先重新拆封同一版，再由 apt 補相依並完成設定。
if command -v apt-get >/dev/null 2>&1; then
  set -- -y --no-remove -o DPkg::Lock::Timeout=120
  if [ "$PARTIAL" = 1 ]; then
    # 舊檔本來就已經不完整，這裡不是「蓋掉好的版本」；裝不了的版本（Depends 不符）仍先擋下
    if [ "$SAME" = 1 ]; then
      up_out=$(LC_ALL=C dpkg --unpack "$DEB" 2>&1)
      up_rc=$?
      [ -n "$up_out" ] && printf '%s\n' "$up_out" >&2
      if [ "$up_rc" != 0 ]; then
        echo "install failed: cannot unpack viplestream-server $NEWV again (see messages above)" >&2
        exit 2
      fi
    fi
  elif [ "$SAME" = 1 ] && [ "$REINSTALL" = 1 ]; then
    set -- "$@" --reinstall
  fi
  viple_apt_simulate "$@"
  SIM_RC=$?
  [ "$SIM_RC" = 0 ] || exit "$SIM_RC"
  viple_apt_actual_install "$@"
  INSTALL_RC=$?
  [ "$INSTALL_RC" = 0 ] || exit "$INSTALL_RC"
else
  if ! command -v dpkg >/dev/null 2>&1; then
    echo "cannot install viplestream-server $NEWV: neither apt-get nor dpkg is available" >&2
    exit 2
  fi
  if ! viple_deb_depends_ok "$DEB"; then
    echo "cannot install viplestream-server $NEWV on this PC: $vdd_msg; previous version untouched" >&2
    exit 7
  fi
  viple_dpkg_dry_run "$DEB"
  DRY_RC=$?
  case "$DRY_RC" in
    0 | 3) ;;
    *) exit "$DRY_RC" ;;
  esac
  vdi_out=$(LC_ALL=C dpkg -i "$DEB" 2>&1)
  vdi_rc=$?
  [ -n "$vdi_out" ] && printf '%s\n' "$vdi_out" >&2
  if [ "$vdi_rc" != 0 ]; then
    viple_failure_kind "$vdi_out"
    case "$vf_kind" in
      lock)
        echo "install failed: dpkg is locked by another process; previous version may be incomplete (see messages above)" >&2
        ;;
      space)
        echo "install failed: not enough disk space; previous version may be incomplete (see messages above)" >&2
        ;;
      io)
        echo "install failed: filesystem I/O error; previous version may be incomplete (see messages above)" >&2
        ;;
      *)
        echo "install failed: dpkg -i returned an error; previous version may be incomplete (see messages above)" >&2
        ;;
    esac
    exit 2
  fi
fi

# §REVIEW-1223 R9-M1：裝好後先試跑一次。起不來就回 5，呼叫端不重啟——正在執行的舊版（程式還在記憶體裡）繼續服務，
# 比換成一個開不起來的版本好。相依套件要裝完才齊，所以不能在安裝前試。
# 沒有做到「自動換回舊的 .deb」：主機上沒有舊版的套件檔（裝完就刪，發佈頁也不保證還在），dpkg 又不能從已裝的檔案
# 還原；要做就得每次多留一份約 100 MB 的舊套件給 root 降版，而這支 helper 是刻意拒絕降版的（審查 F6）。
BIN=$(readlink -f -- /usr/bin/viplestream-server 2>/dev/null || true)
# 函式在這支腳本一開始就讀進來了，安裝時換掉旁邊的檔案不影響；真的沒有（檔案不成套）就不試，不可以當成新版壞了。
if [ -n "$BIN" ] && [ -f "$BIN" ] && command -v viple_probe_file >/dev/null 2>&1; then
  viple_probe_file "$BIN"
  PROBE_RC=$?
  case "$PROBE_RC" in
    0 | 124 | 137) ;;  # 逾時（慢機器）不算起不來
    *)
      echo "installed viplestream-server $NEWV, but it does not start (exit $PROBE_RC)"
      exit 5
      ;;
  esac
fi
exit 0
