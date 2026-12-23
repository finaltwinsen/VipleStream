# VipleStream § LINUX-PORTABLE — install.sh 與 self-update helper 共用的佈局函式。
#
# 這份檔只被 source，自己不設 set -e、也不在載入時退出。
# cmake 會把它接在 self-update helper 前面，包進 C++ raw string，所以內容不可出現
# 右括號加 VIPLESH 加雙引號那個分隔序列。
# MANIFEST 規則從 install.sh 原樣搬過來。可攜版換版不執行套件裡的任何腳本。

# verify_manifest 用的暫存檔。不是安裝根裡的東西，所以只 rm -f，不走 safe_rm。
mf_listed=
mf_tree=
mf_extra=
mf_links=

manifest_cleanup() {
  if [ -n "$mf_listed" ]; then
    rm -f -- "$mf_listed" || true
  fi
  if [ -n "$mf_tree" ]; then
    rm -f -- "$mf_tree" || true
  fi
  if [ -n "$mf_extra" ]; then
    rm -f -- "$mf_extra" || true
  fi
  if [ -n "$mf_links" ]; then
    rm -f -- "$mf_links" || true
  fi
  mf_listed=
  mf_tree=
  mf_extra=
  mf_links=
}

# 核對 MANIFEST.sha256：路徑必須是相對路徑、不能含 ..、不能是符號連結。
# 清單以外的一般檔案（MANIFEST.sha256 自己除外）也拒絕，避免只驗清單、
# 樹裡多塞一個檔還是通過。檔名含換行時 read 與 find -print 都會拆列，
# 這種路徑不支援；比對對不上就會失敗，不會當成通過。
verify_manifest() {
  dir=$1
  manifest=$dir/MANIFEST.sha256
  manifest_cleanup
  if [ -L "$manifest" ] || [ ! -f "$manifest" ]; then
    printf 'manifest: MANIFEST.sha256 is missing or is a symlink in %s\n' "$dir" >&2
    return 1
  fi
  if ! command -v sha256sum >/dev/null 2>&1; then
    printf 'manifest: sha256sum not found\n' >&2
    return 1
  fi
  if ! command -v find >/dev/null 2>&1 || ! command -v sort >/dev/null 2>&1 || ! command -v comm >/dev/null 2>&1; then
    printf 'manifest: find, sort, and comm are required\n' >&2
    return 1
  fi
  mf_listed=$(mktemp) || {
    printf 'manifest: mktemp failed\n' >&2
    return 1
  }
  mf_tree=$(mktemp) || {
    manifest_cleanup
    return 1
  }
  mf_extra=$(mktemp) || {
    manifest_cleanup
    return 1
  }
  mf_links=$(mktemp) || {
    manifest_cleanup
    return 1
  }
  saw_bin=0
  saw_install=0
  while IFS= read -r line || [ -n "$line" ]; do
    case "$line" in
      ""|"#"*) continue ;;
    esac
    sum=${line%% *}
    rest=${line#"$sum"}
    while [ "${rest# }" != "$rest" ]; do
      rest=${rest# }
    done
    case "$rest" in
      \**) rest=${rest#\*} ;;
    esac
    case "$rest" in
      ""|/*|../*|*/../*|*/..|..|*../*|*\\*)
        printf 'manifest: refusing path %s\n' "$rest" >&2
        manifest_cleanup
        return 1
        ;;
    esac
    if [ "$rest" = "bin/viplestream-server" ]; then
      saw_bin=1
    fi
    if [ "$rest" = "install.sh" ]; then
      saw_install=1
    fi
    if [ -L "$dir/$rest" ]; then
      printf 'manifest: path is a symlink (refusing): %s\n' "$rest" >&2
      manifest_cleanup
      return 1
    fi
    if [ ! -f "$dir/$rest" ]; then
      printf 'manifest: missing file: %s\n' "$rest" >&2
      manifest_cleanup
      return 1
    fi
    printf '%s\n' "$rest" >> "$mf_listed" || {
      manifest_cleanup
      return 1
    }
  done < "$manifest"
  if [ "$saw_bin" != 1 ]; then
    printf 'manifest: bin/viplestream-server is not listed\n' >&2
    manifest_cleanup
    return 1
  fi
  if [ "$saw_install" != 1 ]; then
    printf 'manifest: install.sh is not listed\n' >&2
    manifest_cleanup
    return 1
  fi
  if ! ( CDPATH= cd -P -- "$dir" && find . -type l -print > "$mf_links" ); then
    printf 'manifest: cannot scan %s for symlinks\n' "$dir" >&2
    manifest_cleanup
    return 1
  fi
  if [ -s "$mf_links" ]; then
    printf 'manifest: package contains symlinks (refusing):\n' >&2
    sed 's/^/  /' "$mf_links" >&2 || true
    manifest_cleanup
    return 1
  fi
  if ! ( CDPATH= cd -P -- "$dir" && find . -type f -print > "$mf_tree" ); then
    printf 'manifest: cannot scan %s\n' "$dir" >&2
    manifest_cleanup
    return 1
  fi
  if ! sort -u "$mf_listed" -o "$mf_listed"; then
    printf 'manifest: cannot sort the file list\n' >&2
    manifest_cleanup
    return 1
  fi
  # find 印出 ./相對路徑。MANIFEST.sha256 通常沒有把自己的雜湊寫進去。
  # 不用 awk：openSUSE Tumbleweed 的最小映像沒有它，--check 會直接失敗。
  : > "$mf_links"
  while IFS= read -r p || [ -n "$p" ]; do
    case "$p" in
      ./*) p=${p#./} ;;
    esac
    case "$p" in
      ""|MANIFEST.sha256) continue ;;
    esac
    if ! printf '%s\n' "$p" >> "$mf_links"; then
      printf 'manifest: cannot build the file list for %s\n' "$dir" >&2
      manifest_cleanup
      return 1
    fi
  done < "$mf_tree"
  if ! sort -u "$mf_links" -o "$mf_extra"; then
    printf 'manifest: cannot sort the tree file list\n' >&2
    manifest_cleanup
    return 1
  fi
  if ! comm -23 "$mf_extra" "$mf_listed" > "$mf_links"; then
    printf 'manifest: cannot compare the tree with MANIFEST.sha256\n' >&2
    manifest_cleanup
    return 1
  fi
  if [ -s "$mf_links" ]; then
    printf 'manifest: files are not listed in MANIFEST.sha256:\n' >&2
    sed 's/^/  /' "$mf_links" >&2 || true
    manifest_cleanup
    return 1
  fi
  if ! ( CDPATH= cd -P -- "$dir" && sha256sum -c --quiet MANIFEST.sha256 ); then
    printf 'manifest: checksum mismatch in %s\n' "$dir" >&2
    manifest_cleanup
    return 1
  fi
  manifest_cleanup
  return 0
}


# 可攜版換版。install.sh 會 source 這份檔，但只有 self-update helper 會呼叫下面的函式。
# 不執行套件裡的任何腳本。符號連結一律拒絕，規則與 self_update.h 的 portable_archive_member_ok 相同。
# 函式不用 local（POSIX sh／dash）。失敗回傳非 0，不靠 set -e。

viple_member_name_ok() {
  name=$1
  [ -n "$name" ] || return 1
  case "$name" in
    /*|*\\*) return 1 ;;
  esac
  rest=$name
  while [ -n "$rest" ]; do
    comp=${rest%%/*}
    # §REVIEW-1213 U072#3：以 - 開頭的路徑分量會被 mv／find 之類的工具當成選項
    case "$comp" in
      ""|.|..|-*) return 1 ;;
    esac
    if [ "$rest" = "$comp" ]; then
      break
    fi
    rest=${rest#*/}
  done
  return 0
}

viple_version_ok() {
  ver=$1
  [ -n "$ver" ] || return 1
  case "$ver" in
    .*|-*|*".."*|*"/"*|*[!A-Za-z0-9._+]*) return 1 ;;
  esac
  [ "$ver" = "." ] && return 1
  [ "$ver" = ".." ] && return 1
  return 0
}

# 0 代表 a < b。只比數字段；空段當 0。前導 0 拿掉，避免 dash 把 08 當八進位。
viple_ver_less() {
  va=$1
  vb=$2
  while [ -n "$va" ] || [ -n "$vb" ]; do
    aa=${va%%.*}
    bb=${vb%%.*}
    if [ "$va" = "$aa" ]; then
      va=
    else
      va=${va#*.}
    fi
    if [ "$vb" = "$bb" ]; then
      vb=
    else
      vb=${vb#*.}
    fi
    [ -n "$aa" ] || aa=0
    [ -n "$bb" ] || bb=0
    aa=$(printf '%s' "$aa" | sed 's/^0*//;s/^$/0/')
    bb=$(printf '%s' "$bb" | sed 's/^0*//;s/^$/0/')
    case "$aa" in
      *[!0-9]*) return 1 ;;
    esac
    case "$bb" in
      *[!0-9]*) return 1 ;;
    esac
    if [ "$aa" -lt "$bb" ]; then
      return 0
    fi
    if [ "$aa" -gt "$bb" ]; then
      return 1
    fi
  done
  return 1
}

viple_root_allowed() {
  root=$1
  [ -n "$root" ] || return 1
  case "$root" in
    /*) ;;
    *) return 1 ;;
  esac
  case "$root" in
    *//*|*".."*) return 1 ;;
  esac
  if [ -L "$root" ] || [ ! -d "$root" ]; then
    return 1
  fi
  real=$(readlink -f -- "$root" 2>/dev/null || true)
  [ "$real" = "$root" ] || return 1
  case "$root" in
    /opt/viplestream-server|/var/opt/viplestream-server) return 0 ;;
  esac
  case "$root" in
    */.local/opt/viplestream-server) ;;
    *) return 1 ;;
  esac
  home=${root%/.local/opt/viplestream-server}
  [ -n "$home" ] && [ "$home" != "/" ] && [ "$home" != "$root" ] || return 1
  if ! command -v getent >/dev/null 2>&1; then
    echo "getent is required to validate a user install root" >&2
    return 1
  fi
  getent passwd | cut -d: -f6 | grep -Fx -- "$home" >/dev/null 2>&1
}

viple_rm_direct_child() {
  root=$1
  name=$2
  [ -n "$root" ] && [ -n "$name" ] || return 1
  case "$name" in
    .*|*"/"*|*[!A-Za-z0-9._+]*) return 1 ;;
  esac
  target=$root/$name
  if [ ! -e "$target" ] && [ ! -L "$target" ]; then
    return 0
  fi
  if [ -L "$target" ] || [ ! -d "$target" ]; then
    echo "refusing to remove $target" >&2
    return 1
  fi
  real_root=$(readlink -f -- "$root" 2>/dev/null || true)
  real_t=$(readlink -f -- "$target" 2>/dev/null || true)
  [ -n "$real_root" ] && [ -n "$real_t" ] || return 1
  case "$real_t" in
    "$real_root"/*) ;;
    *)
      echo "refusing to remove $real_t" >&2
      return 1
      ;;
  esac
  base=$(basename -- "$real_t")
  [ "$base" = "$name" ] || return 1
  rm -rf -- "$real_t"
}

viple_switch_link() {
  root=$1
  ver=$2
  viple_version_ok "$ver" || return 1
  tmp=$root/.current.new.$$
  if [ -e "$tmp" ] && [ ! -L "$tmp" ]; then
    echo "refusing to replace $tmp" >&2
    return 1
  fi
  rm -f -- "$tmp" || return 1
  ln -s -- "$ver" "$tmp" || return 1
  mv -Tf -- "$tmp" "$root/current"
}

# 路徑本身、以及往上一路到 / 的每一層，都要是 root 擁有、群組與其他人不可寫、而且不是符號連結。
# 任何一層不符合，那一層的擁有者就能在檢查之後把底下的檔案換掉，所以整條路徑都要看。
# 失敗時 viple_chain_bad 是第一個不符合的路徑。
viple_chain_bad=
viple_root_owned_chain() {
  roc_path=$1
  viple_chain_bad=$roc_path
  case "$roc_path" in
    /*) ;;
    *) return 1 ;;
  esac
  while :; do
    viple_chain_bad=$roc_path
    if [ -L "$roc_path" ]; then
      return 1
    fi
    roc_st=$(stat -c '%u %a' -- "$roc_path" 2>/dev/null) || return 1
    roc_uid=${roc_st%% *}
    roc_mode=${roc_st#* }
    [ "$roc_uid" = 0 ] || return 1
    # %a 是八進位（例如 755、2755）。最後一位是其他人，倒數第二位是群組；含 2 就是可寫。
    roc_other=${roc_mode#"${roc_mode%?}"}
    roc_rest=${roc_mode%?}
    roc_group=${roc_rest#"${roc_rest%?}"}
    case "$roc_other" in
      2|3|6|7) return 1 ;;
    esac
    case "$roc_group" in
      2|3|6|7) return 1 ;;
    esac
    if [ "$roc_path" = / ]; then
      viple_chain_bad=
      return 0
    fi
    roc_path=$(dirname -- "$roc_path")
    case "$roc_path" in
      /*) ;;
      *) return 1 ;;
    esac
  done
}

viple_try_setcap() {
  root=$1
  link=$2
  if [ -z "$link" ]; then
    link=$root/current/bin/viplestream-server
  fi
  if [ ! -e "$link" ]; then
    echo "WARN: binary not found at $link; setcap skipped" >&2
    return 0
  fi
  real_bin=$(readlink -f -- "$link" 2>/dev/null || true)
  real_root=$(readlink -f -- "$root" 2>/dev/null || true)
  if [ -z "$real_bin" ] || [ ! -f "$real_bin" ] || [ -L "$real_bin" ]; then
    echo "WARN: cannot resolve the real binary for setcap" >&2
    return 0
  fi
  case "$real_bin" in
    "$real_root"/*) ;;
    *)
      echo "WARN: binary resolves outside the install root ($real_bin); not calling setcap" >&2
      return 0
      ;;
  esac
  if [ "$(id -u)" -ne 0 ]; then
    echo "WARN: no administrator rights, so setcap was not applied. KMS capture will be unavailable; other capture methods still work." >&2
    return 0
  fi
  # 靜態審查 #28／#47：使用者換得掉的執行檔不可以由 root 給 CAP_SYS_ADMIN（換上去的程式會拿到它）。
  # 使用者模式（~/.local/opt）的樹整棵是使用者的，所以這裡一律不做；系統安裝的樹是 root 的，照常。
  if ! viple_root_owned_chain "$real_bin"; then
    echo "WARN: not setting file capabilities: $viple_chain_bad is not owned by root, or others can write to it, so the binary could be replaced." >&2
    echo "WARN: KMS capture will be unavailable; other capture methods still work. Use a system install (install.sh --system) if you need KMS capture." >&2
    return 0
  fi
  setcap_path=$(command -v setcap 2>/dev/null || true)
  if [ -z "$setcap_path" ]; then
    echo "WARN: setcap was not found. KMS capture will be unavailable; other capture methods still work." >&2
    return 0
  fi
  echo "Setting CAP_SYS_ADMIN, CAP_SYS_NICE capabilities on $real_bin."
  # libcap 的 setcap 沒有 GNU 的 `--`。寫了 `--` 會去改一個名叫 `--` 的檔案。
  if "$setcap_path" cap_sys_admin,cap_sys_nice+p "$real_bin"; then
    if "$setcap_path" -v cap_sys_admin,cap_sys_nice+p "$real_bin"; then
      echo "CAP_SYS_ADMIN, CAP_SYS_NICE capabilities set."
    else
      echo "WARN: setcap reported success but the capabilities did not verify." >&2
    fi
  else
    echo "WARN: setcap failed. KMS capture will be unavailable; other capture methods still work." >&2
  fi
  return 0
}

viple_portable_setcap() {
  root=$1
  viple_root_allowed "$root" || {
    echo "refusing install root: $root" >&2
    return 4
  }
  if [ "$(id -u)" -ne 0 ]; then
    echo "setcap requires root" >&2
    return 4
  fi
  viple_try_setcap "$root"
  return 0
}

viple_portable_cleanup() {
  if [ -n "${vp_work:-}" ] && [ -d "$vp_work" ]; then
    rm -rf -- "$vp_work" || true
  fi
  if [ "${vp_drop_partial:-0}" = 1 ] && [ -n "${vp_root:-}" ] && [ -n "${vp_partial_name:-}" ]; then
    viple_rm_direct_child "$vp_root" "$vp_partial_name" || true
  fi
}

viple_scan_tree() {
  dir=$1
  real_dir=$(readlink -f -- "$dir" 2>/dev/null || true)
  [ -n "$real_dir" ] || return 1
  if ! (CDPATH= cd -P -- "$dir" && find . -type l -print > "$vp_work/links"); then
    echo "cannot scan $dir for symlinks" >&2
    return 1
  fi
  if [ -s "$vp_work/links" ]; then
    echo "refusing symlinks in extracted tree:" >&2
    sed 's/^/  /' "$vp_work/links" >&2 || true
    return 1
  fi
  if ! find "$dir" -print > "$vp_work/allpaths"; then
    return 1
  fi
  while IFS= read -r p || [ -n "$p" ]; do
    [ -n "$p" ] || continue
    real_p=$(readlink -f -- "$p" 2>/dev/null || true)
    case "$real_p" in
      "$real_dir"|"$real_dir"/*) ;;
      *)
        echo "path escapes the extract directory: $p -> $real_p" >&2
        return 1
        ;;
    esac
  done < "$vp_work/allpaths"
  return 0
}

viple_hoist_wrapper() {
  dir=$1
  if [ -f "$dir/MANIFEST.sha256" ] && [ ! -L "$dir/MANIFEST.sha256" ]; then
    return 0
  fi
  wrap=$dir/viplestream-server
  if [ -L "$wrap" ] || [ ! -d "$wrap" ] || [ ! -f "$wrap/MANIFEST.sha256" ] || [ -L "$wrap/MANIFEST.sha256" ]; then
    echo "archive layout is not a portable tree" >&2
    return 1
  fi
  find "$dir" -mindepth 1 -maxdepth 1 ! -name viplestream-server -print > "$vp_work/extra-top"
  if [ -s "$vp_work/extra-top" ]; then
    echo "archive has extra top-level entries" >&2
    return 1
  fi
  hoist=$dir/.hoist.$$
  mkdir -- "$hoist" || return 1
  # §REVIEW-1213 U072#3：沒有 -- 時，名為 -t. 的成員會被 mv 當成選項，把 hoist 整包搬到工作目錄
  find "$wrap" -mindepth 1 -maxdepth 1 -exec mv -- {} "$hoist/" \; || return 1
  rmdir -- "$wrap" || return 1
  find "$hoist" -mindepth 1 -maxdepth 1 -exec mv -- {} "$dir/" \; || return 1
  rmdir -- "$hoist" || return 1
  return 0
}

viple_probe_binary() {
  root=$1
  ver=$2
  bin=$root/$ver/bin/viplestream-server
  if [ -L "$bin" ] || [ ! -x "$bin" ]; then
    echo "server binary missing: $bin" >&2
    return 1
  fi
  real_bin=$(readlink -f -- "$bin" 2>/dev/null || true)
  real_root=$(readlink -f -- "$root" 2>/dev/null || true)
  case "$real_bin" in
    "$real_root"/*) ;;
    *)
      echo "server binary resolves outside the install root" >&2
      return 1
      ;;
  esac
  viple_probe_file "$real_bin"
}

# 以沒有權限的身分跑一次 --version。$1＝實體檔的絕對路徑。
viple_probe_file() {
  real_bin=$1
  # §REVIEW-1213 U072#1：系統安裝（/opt、/var/opt）時這支 helper 經 pkexec 以 root 執行，以前直接以 root 跑套件裡的
  # 二進位（雜湊由呼叫端提供，本機 --self-update 的雜湊是現算的，證明不了發行者）。現在 root 時改用 setpriv 降成
  # nobody＋no_new_privs（setcap 給的檔案權能也不會生效）再跑；沒有 setpriv 就不執行，只做 ELF 檔頭的靜態檢查。
  # 設定目錄指到一次性的暫存目錄，避免寫到真正的 ~/.config/sunshine；逾時先 TERM、5 秒後 KILL。
  probe_home=$(mktemp -d) || return 1
  if [ "$(id -u)" = 0 ]; then
    if ! command -v setpriv >/dev/null 2>&1; then
      rm -rf -- "$probe_home"
      magic=$(od -An -tx1 -N4 -- "$real_bin" 2>/dev/null | tr -d ' \n')
      if [ "$magic" = "7f454c46" ]; then
        echo "setpriv not found; skipped running the new binary as root (ELF header ok)"
        return 0
      fi
      echo "server binary is not an ELF executable" >&2
      return 1
    fi
    chown 65534:65534 -- "$probe_home" || {
      rm -rf -- "$probe_home"
      return 1
    }
    if command -v timeout >/dev/null 2>&1; then
      HOME=$probe_home CONFIGURATION_DIRECTORY= XDG_CONFIG_HOME=$probe_home timeout -k 5 20 \
        setpriv --reuid=65534 --regid=65534 --clear-groups --no-new-privs -- "$real_bin" --version
    else
      HOME=$probe_home CONFIGURATION_DIRECTORY= XDG_CONFIG_HOME=$probe_home \
        setpriv --reuid=65534 --regid=65534 --clear-groups --no-new-privs -- "$real_bin" --version
    fi
    probe_rc=$?
  else
    if command -v timeout >/dev/null 2>&1; then
      CONFIGURATION_DIRECTORY= XDG_CONFIG_HOME=$probe_home timeout -k 5 20 "$real_bin" --version
    else
      CONFIGURATION_DIRECTORY= XDG_CONFIG_HOME=$probe_home "$real_bin" --version
    fi
    probe_rc=$?
  fi
  rm -rf -- "$probe_home"
  return $probe_rc
}

viple_unit=app-app.viplestream.server.service

# vh_user=1 時對使用者的 systemd 下指令，否則對系統的
viple_ctl() {
  if [ "${vh_user:-0}" = 1 ]; then
    systemctl --user "$@"
  else
    systemctl "$@"
  fi
}

# 單調時鐘（秒）。不用 date：量到一半被校時的話，期限會算錯。
viple_uptime() {
  vu_line=
  if [ -r /proc/uptime ]; then
    read -r vu_line _ < /proc/uptime || true
  fi
  vu_line=${vu_line%%.*}
  case "$vu_line" in
    ""|*[!0-9]*) date +%s ;;
    *) printf '%s\n' "$vu_line" ;;
  esac
}

viple_main_pid() {
  vm_pid=$(viple_ctl show -p MainPID -- "$viple_unit" 2>/dev/null || true)
  vm_pid=${vm_pid#MainPID=}
  case "$vm_pid" in
    ""|*[!0-9]*) vm_pid=0 ;;
  esac
  printf '%s\n' "$vm_pid"
}

# 行程活了幾秒。讀不到（沒有行程、沒有 /proc）回 0。
viple_pid_age() {
  va_line=
  if [ "$1" != 0 ] && [ -r "/proc/$1/stat" ]; then
    # 第 2 欄是程式名稱，可能含空白與括號，從最後一個「) 」之後數：第 22 欄（啟動時間）變成第 20 個
    va_line=$(sed 's/^.*) //' "/proc/$1/stat" 2>/dev/null | cut -d ' ' -f 20 || true)
  fi
  va_hz=$(getconf CLK_TCK 2>/dev/null || echo 100)
  case "$va_line$va_hz" in
    ""|*[!0-9]*) va_line= ;;
  esac
  if [ -z "$va_line" ]; then
    echo 0
    return 0
  fi
  va_age=$(($(viple_uptime) - va_line / va_hz))
  if [ "$va_age" -lt 0 ]; then
    va_age=0
  fi
  echo "$va_age"
}

# 設定檔裡某一項的值（最後一次出現的算數）。只給埠與綁定位址用。
viple_conf_value() {
  [ -n "${vh_conf:-}" ] && [ -r "$vh_conf" ] || return 0
  sed -n "s/^[[:space:]]*$1[[:space:]]*=[[:space:]]*\"\{0,1\}\([0-9A-Za-z.:]*\).*/\1/p" "$vh_conf" 2>/dev/null | tail -n 1
}

# 從本機 /serverinfo 讀執行中的版號；讀不到就沒有輸出。使用者可能改過埠或綁特定位址，所以看設定檔。
viple_served_version() {
  vs_port=$(viple_conf_value port)
  case "$vs_port" in
    ""|*[!0-9]*) vs_port=47989 ;;
  esac
  vs_addr=$(viple_conf_value bind_address)
  case "$vs_addr" in
    ""|0.0.0.0|::) vs_addr=127.0.0.1 ;;
    *:*) vs_addr="[$vs_addr]" ;;
  esac
  vs_url=http://$vs_addr:$vs_port/serverinfo
  if command -v curl >/dev/null 2>&1; then
    vs_body=$(curl -g -s --noproxy '*' --max-time 10 "$vs_url" 2>/dev/null || true)
  elif command -v wget >/dev/null 2>&1; then
    # -T 是每個階段（連線、讀取）各算一次，合計仍在 10 秒內
    vs_body=$(wget -q --no-proxy -T 5 -t 1 -O - "$vs_url" 2>/dev/null || true)
  else
    return 0
  fi
  printf '%s\n' "$vs_body" | sed -n 's/.*<VipleStreamVersion>\([0-9][0-9.]*\)<\/VipleStreamVersion>.*/\1/p' | head -n 1
}

# viple_wait_serving 用：從 vw_mark 到現在（vw_raw）超過 $1 秒就當成主機睡過，整段不計（/proc/uptime 含睡眠時間）。
# 回 0＝剛剛睡過。次數有上限，機器真的慢成這樣時還是會結束。
viple_skip_sleep() {
  vw_raw=$(viple_uptime)
  vw_gap=$((vw_raw - vw_mark))
  vw_mark=$vw_raw
  if [ "$vw_gap" -gt "$1" ] && [ "$vw_sleeps" -lt 20 ]; then
    vw_slept=$((vw_slept + vw_gap))
    vw_sleeps=$((vw_sleeps + 1))
    echo "this PC was asleep for about $vw_gap s; not counted"
    return 0
  fi
  return 1
}

# §REVIEW-1223 R9-M1：重啟後真的在服務才算成功。
#   $1＝要看到的版號（空＝任何版號）；$2＝1：更新前讀得到 /serverinfo，更新後也要讀得到；0：只看行程活不活得穩。
# 期限 90 秒，行程還在就延長到 180 秒；換了三次以上的行程（反覆重啟）直接算失敗。
# 已經看到成功的樣子、只差穩定時間沒走完時不看期限；中途死掉或不再回應就重新照期限判斷。
# 期限不算主機睡著的時間。查一次正常最多約 35 秒（systemctl 等 D-Bus 最多 25 秒、curl／wget 最多 10 秒），超過 45 秒當成
# 睡過、那一次的結果不看；兩輪之間只睡 1 秒，超過 10 秒當成睡過。
viple_wait_serving() {
  vw_want=$1
  vw_need=$2
  vw_begin=$(viple_uptime)
  vw_mark=$vw_begin
  vw_slept=0
  vw_sleeps=0
  vw_pid=0
  vw_since=0
  vw_starts=0
  vw_ok=
  while :; do
    viple_skip_sleep 10 || true
    vw_now=$((vw_raw - vw_begin - vw_slept))
    vw_cur=$(viple_main_pid)
    vw_got=
    if [ "$vw_cur" = 0 ]; then
      vw_pid=0
      vw_ok=
    else
      if [ "$vw_cur" != "$vw_pid" ]; then
        vw_pid=$vw_cur
        vw_since=$vw_now
        vw_ok=
        vw_starts=$((vw_starts + 1))
        if [ "$vw_starts" -gt 3 ]; then
          echo "the server keeps restarting ($vw_starts starts in $vw_now s)" >&2
          return 1
        fi
      fi
      vw_got=$(viple_served_version)
    fi
    if viple_skip_sleep 45; then
      continue
    fi
    vw_now=$((vw_raw - vw_begin - vw_slept))
    vw_settling=0
    if [ "$vw_pid" != 0 ]; then
      if [ -n "$vw_got" ] && { [ -z "$vw_want" ] || [ "$vw_got" = "$vw_want" ]; }; then
        [ -n "$vw_ok" ] || vw_ok=$vw_now
        if [ $((vw_now - vw_ok)) -ge "${vw_stable_s:-10}" ]; then
          echo "server answers /serverinfo with version $vw_got"
          return 0
        fi
        vw_settling=1
      else
        vw_ok=
      fi
      if [ "$vw_need" != 1 ]; then
        if [ $((vw_now - vw_since)) -ge "${vw_alive_s:-30}" ]; then
          echo "server process is stable (/serverinfo was not readable before the update either)"
          return 0
        fi
        vw_settling=1
      fi
    fi
    if [ "$vw_settling" = 0 ] && [ "$vw_now" -ge "${vw_base_s:-90}" ]; then
      if [ "$vw_pid" = 0 ] || [ "$vw_now" -ge "${vw_max_s:-180}" ]; then
        echo "the server did not start serving within $vw_now s" >&2
        return 1
      fi
    fi
    sleep 1
  done
}

# 這支腳本是不是跑在 server 自己的 systemd 單元裡。是的話不可以由它重啟單元：重啟會把同一個 cgroup 的行程
# 全部結束，腳本自己也在裡面，後面的確認與還原都不會執行（§REVIEW-1223 R9-L5）。
viple_in_own_unit() {
  grep -q "/$viple_unit\$" "${viple_cgroup_file:-/proc/self/cgroup}" 2>/dev/null
}

# 重啟正在跑的服務並確認新版在服務。vp_restarted=1＝這裡重啟過；沒有服務在跑、或要由 server 自己重啟時是 0。
viple_maybe_restart() {
  vp_restarted=0
  if [ ! -d "${viple_systemd_dir:-/run/systemd/system}" ] || ! command -v systemctl >/dev/null 2>&1; then
    echo "systemd is not running; skipped service restart"
    return 0
  fi
  # 系統安裝（root 經 pkexec／sudo 執行）通常走這裡：由使用者身分的 server 自己重啟，腳本沒有它的 systemd 可用。
  # §REVIEW-1223 R9-M1：這條路不加「沒在服務就換回舊版」：那需要一個留在單元外、有 root 身分的行程等到重啟之後，
  # 也就是把提權授權的效力延長到更新對話之外。切換前的試跑（viple_probe_binary）仍然會擋下開不起來的版本。
  if viple_in_own_unit; then
    echo "running inside $viple_unit; the server restarts itself"
    return 0
  fi
  vh_user=0
  if ! viple_ctl is-active --quiet -- "$viple_unit"; then
    vh_user=1
    viple_ctl is-active --quiet -- "$viple_unit" 2>/dev/null || return 0
  fi
  if [ -z "${vh_conf:-}" ] && [ "$vh_user" = 1 ]; then
    vh_conf=${XDG_CONFIG_HOME:-${HOME:-/nonexistent}/.config}/sunshine/sunshine.conf
  fi
  vh_need=0
  if [ -n "$(viple_served_version)" ]; then
    vh_need=1
  fi
  # 更新前舊版本來就活不穩（例如埠被別的程式占用，一直被重開）時，新版起不來不能怪新版：照樣換回去，但不記成壞的
  vh_stable=1
  if [ "$vh_need" = 0 ] && [ "$(viple_pid_age "$(viple_main_pid)")" -lt "${vw_min_age_s:-60}" ]; then
    vh_stable=0
  fi
  vp_restarted=1
  viple_note_result "$vp_new"
  viple_ctl restart -- "$viple_unit" || return 1
  viple_wait_serving "${vp_new:-}" "$vh_need" || return 1
  echo "restarted $viple_unit"
  return 0
}

# 換回舊版之後把服務也拉回舊版。reset-failed：新版反覆啟動失敗可能已經用完重啟次數。
viple_restart_previous() {
  if [ "${vp_restarted:-0}" != 1 ]; then
    return 0
  fi
  viple_note_failed
  viple_ctl reset-failed -- "$viple_unit" 2>/dev/null || true
  if viple_ctl restart -- "$viple_unit" && viple_wait_serving "" "${vh_need:-0}"; then
    echo "the previous version is running again" >&2
  else
    echo "could not bring the previous version back up; check: systemctl --user status $viple_unit" >&2
  fi
  return 0
}

# 結果檔（server 啟動時讀一次、跳通知）要在「會讀到它的那次啟動」之前寫，所以寫在每次重啟的前面。
# 只有 viple_portable_managed 會設 vp_note_dir；其他入口由 server 自己寫。
vp_note_dir=
viple_note_result() {
  if [ -n "$vp_note_dir" ]; then
    viple_write_note "$vp_note_dir" self_update.result "$1" || echo "could not write self_update.result" >&2
  fi
  return 0
}
viple_note_failed() {
  viple_note_result "FAILED version $vp_new did not start serving on this PC; the previous version was restored"
  if [ -n "$vp_note_dir" ] && [ "${vh_stable:-1}" = 1 ]; then
    viple_write_note "$vp_note_dir" self_update.bad "$vp_new $(date +%s)" || echo "could not write self_update.bad" >&2
  fi
  return 0
}

# §REVIEW-1223 R9-L5：server 在自己的單元外（systemd-run --scope）執行這一個入口。重啟之後 server 已經換了一個行程，
# 結果檔與套件要由這裡處理。$5＝server 的設定目錄。還沒重啟就失敗時 server 還活著，由它回報，這裡不寫。
viple_portable_managed() {
  vg_arc=$1
  vg_dir=$5
  case "$vg_dir" in
    /*) ;;
    *)
      echo "config directory must be absolute" >&2
      return 4
      ;;
  esac
  # 設定目錄本身是符號連結也可以：這個入口只用使用者自己的身分在自己的目錄裡寫檔
  if [ ! -d "$vg_dir" ]; then
    echo "config directory not found: $vg_dir" >&2
    return 4
  fi
  vh_conf=$vg_dir/sunshine.conf
  vp_note_dir=$vg_dir
  vp_restarted=0
  vg_rc=0
  viple_portable_apply "$1" "$2" "$3" "$4" || vg_rc=$?
  if [ "$vp_restarted" = 1 ] && [ "$vg_rc" = 0 ]; then
    rm -f -- "$vg_dir/self_update.bad" || true
  fi
  if [ "$vg_rc" = 0 ]; then
    case "$vg_arc" in
      "$vg_dir"/update/*) rm -f -- "$vg_arc" || true ;;
    esac
  fi
  return "$vg_rc"
}

# 先寫暫存檔再改名換入，讀的人不會看到寫到一半的內容
viple_write_note() {
  vn_tmp=$(mktemp "$1/.note.XXXXXXXXXX") || return 1
  if printf '%s\n' "$3" > "$vn_tmp" && mv -f -- "$vn_tmp" "$1/$2"; then
    return 0
  fi
  rm -f -- "$vn_tmp" || true
  return 1
}

# 靜態審查 #31：裝到一半失敗（啟動探測、服務重啟）的樹不可以留在版號目錄的名字上，否則同一版之後
# 每次都回「version directory already exists」。只留最近一次失敗的那一份（<版號>.failed），搬不走就刪掉；
# 同版重裝時再把搬開的舊樹放回來。用 viple_portable_apply 的 vp_root／vp_new／vp_backup。
viple_park_failed() {
  vp_failed_name=$vp_new.failed
  vp_failed=$vp_root/$vp_failed_name
  viple_rm_direct_child "$vp_root" "$vp_failed_name" || true
  if mv -T -- "$vp_root/$vp_new" "$vp_failed"; then
    echo "failed tree left at $vp_failed" >&2
  elif viple_rm_direct_child "$vp_root" "$vp_new"; then
    echo "failed tree removed" >&2
  else
    echo "could not move the failed tree away from $vp_root/$vp_new; remove it before trying again" >&2
  fi
  if [ -n "$vp_backup" ]; then
    if mv -T -- "$vp_backup" "$vp_root/$vp_new"; then
      echo "restored previous $vp_new from backup" >&2
    else
      echo "could not restore previous $vp_new from $vp_backup" >&2
    fi
  fi
  return 0
}

viple_portable_apply() {
  vp_arc=$1
  vp_sha=$2
  vp_root=$3
  vp_re=$4
  vp_work=
  vp_drop_partial=0
  vp_partial_name=
  vp_backup=
  case "$vp_arc" in
    /*) ;;
    *)
      echo "package path must be absolute: $vp_arc" >&2
      return 4
      ;;
  esac
  if [ -L "$vp_arc" ] || [ ! -f "$vp_arc" ]; then
    echo "package not found or not a regular file: $vp_arc" >&2
    return 4
  fi
  case "$vp_sha" in
    ""|*[!0-9a-f]*)
      echo "invalid sha256 (need 64 lowercase hex digits)" >&2
      return 4
      ;;
  esac
  [ "${#vp_sha}" -eq 64 ] || {
    echo "invalid sha256 (need 64 lowercase hex digits)" >&2
    return 4
  }
  case "$vp_re" in
    0|1) ;;
    *)
      echo "invalid reinstall flag: $vp_re" >&2
      return 4
      ;;
  esac
  viple_root_allowed "$vp_root" || {
    echo "refusing install root: $vp_root" >&2
    return 4
  }
  case "$vp_root" in
    /opt/viplestream-server|/var/opt/viplestream-server)
      if [ "$(id -u)" -ne 0 ]; then
        echo "system install root requires root" >&2
        return 4
      fi
      ;;
  esac
  # root 不在別人擁有的安裝根裡搬檔：那個人可以在每一步之間把路徑換成符號連結，
  # 讓 root 的解壓、chown、setcap 落到別的地方。使用者模式的安裝由他自己（不經 sudo）換版。
  if [ "$(id -u)" -eq 0 ]; then
    vp_root_uid=$(stat -c '%u' -- "$vp_root" 2>/dev/null || true)
    if [ "$vp_root_uid" != 0 ]; then
      echo "install root $vp_root belongs to uid ${vp_root_uid:-unknown}, not root. Run the update as that user, without sudo." >&2
      return 4
    fi
  fi
  if ! command -v zstd >/dev/null 2>&1; then
    echo "zstd is required" >&2
    return 4
  fi
  if ! command -v tar >/dev/null 2>&1 || ! command -v sha256sum >/dev/null 2>&1; then
    echo "tar and sha256sum are required" >&2
    return 4
  fi

  if [ "$(id -u)" -eq 0 ]; then
    vp_cache_base=/var/cache/viplestream-server
    vp_cache=$vp_cache_base/update
    if [ -L "$vp_cache_base" ] || [ -L "$vp_cache" ]; then
      echo "refusing symlinked cache directory" >&2
      return 4
    fi
    install -d -m 0755 -o root -g root "$vp_cache_base" || return 4
    install -d -m 0700 -o root -g root "$vp_cache" || return 4
    [ "$(stat -c '%u %a' "$vp_cache" 2>/dev/null)" = "0 700" ] || {
      echo "unsafe cache directory: $vp_cache" >&2
      return 4
    }
  else
    [ -n "${HOME:-}" ] || {
      echo "HOME is not set" >&2
      return 4
    }
    vp_cache_base=$HOME/.cache/viplestream-server
    vp_cache=$vp_cache_base/update
    if [ -L "$vp_cache_base" ] || [ -L "$vp_cache" ]; then
      echo "refusing symlinked cache directory" >&2
      return 4
    fi
    mkdir -p -- "$vp_cache" || return 4
    chmod 700 -- "$vp_cache_base" "$vp_cache" || return 4
  fi
  vp_cache_real=$(readlink -f -- "$vp_cache" 2>/dev/null || true)
  case "$vp_cache_real" in
    "$vp_root"|"$vp_root"/*)
      echo "refusing cache inside the install root" >&2
      return 4
      ;;
  esac
  vp_work=$(mktemp -d "$vp_cache/pkg.XXXXXXXXXX") || return 4
  trap viple_portable_cleanup EXIT
  trap 'exit 3' HUP INT TERM
  vp_copy=$vp_work/archive.tar.zst
  cp -P -- "$vp_arc" "$vp_copy" || {
    echo "cannot copy package" >&2
    return 4
  }
  if [ -L "$vp_copy" ] || [ ! -f "$vp_copy" ]; then
    echo "copied package is not a regular file" >&2
    return 4
  fi
  vp_got=$(sha256sum -- "$vp_copy" 2>/dev/null) || {
    echo "sha256sum failed" >&2
    return 4
  }
  vp_got=${vp_got%% *}
  [ "$vp_got" = "$vp_sha" ] || {
    echo "sha256 mismatch" >&2
    return 4
  }
  zstd -d -c -- "$vp_copy" > "$vp_work/archive.tar" || {
    echo "zstd decompress failed" >&2
    return 4
  }
  tar -tf "$vp_work/archive.tar" > "$vp_work/names" || {
    echo "cannot list archive members" >&2
    return 4
  }
  vp_ver_members=0
  vp_ver_member=
  while IFS= read -r vp_name || [ -n "$vp_name" ]; do
    [ -n "$vp_name" ] || continue
    viple_member_name_ok "$vp_name" || {
      echo "refusing archive member: $vp_name" >&2
      return 4
    }
    case "$vp_name" in
      VERSION|viplestream-server/VERSION)
        vp_ver_members=$((vp_ver_members + 1))
        vp_ver_member=$vp_name
        ;;
    esac
  done < "$vp_work/names"
  [ "$vp_ver_members" -eq 1 ] || {
    echo "archive must contain exactly one VERSION file" >&2
    return 4
  }
  tar -tv --quoting-style=literal -f "$vp_work/archive.tar" > "$vp_work/types" || {
    echo "cannot list archive member types" >&2
    return 4
  }
  while IFS= read -r vp_line || [ -n "$vp_line" ]; do
    [ -n "$vp_line" ] || continue
    case "$vp_line" in
      -*|d*) ;;
      *)
        echo "refusing special archive member: $vp_line" >&2
        return 4
        ;;
    esac
  done < "$vp_work/types"
  tar -xOf "$vp_work/archive.tar" "$vp_ver_member" > "$vp_work/ver.txt" || {
    echo "cannot read VERSION from archive" >&2
    return 4
  }
  vp_line=$(head -n 1 "$vp_work/ver.txt" || true)
  vp_new=${vp_line%% *}
  viple_version_ok "$vp_new" || {
    echo "invalid package version: $vp_new" >&2
    return 4
  }

  vp_old=
  if [ -L "$vp_root/current" ]; then
    vp_old=$(readlink -- "$vp_root/current" 2>/dev/null || true)
    case "$vp_old" in
      */*|"")
        echo "current symlink is not a version name: $vp_old" >&2
        return 4
        ;;
    esac
    viple_version_ok "$vp_old" || {
      echo "current target is not a version: $vp_old" >&2
      return 4
    }
    if viple_ver_less "$vp_new" "$vp_old"; then
      echo "refusing downgrade: package $vp_new is older than installed $vp_old" >&2
      return 4
    fi
    if [ "$vp_new" = "$vp_old" ] && [ "$vp_re" != 1 ]; then
      echo "refusing same version without reinstall flag" >&2
      return 4
    fi
  elif [ -e "$vp_root/current" ]; then
    echo "current exists and is not a symlink" >&2
    return 4
  fi

  vp_partial_name=$vp_new.partial
  vp_partial=$vp_root/$vp_partial_name
  vp_drop_partial=1
  viple_rm_direct_child "$vp_root" "$vp_partial_name" || return 4
  mkdir -m 0755 -- "$vp_partial" || return 4
  tar -x -C "$vp_partial" -f "$vp_work/archive.tar" || {
    echo "extract failed" >&2
    return 4
  }
  viple_scan_tree "$vp_partial" || return 4
  viple_hoist_wrapper "$vp_partial" || return 4
  viple_scan_tree "$vp_partial" || return 4
  if [ "$(id -u)" -eq 0 ]; then
    # root 解壓會照壓縮檔裡的擁有者與權限還原（建置機的 uid、可能的 setuid）。和 install.sh 的系統安裝一樣，
    # 整棵改成 root 擁有、別人不可寫；安裝根是 root 的（上面檢查過），樹裡也沒有符號連結（剛掃過）。
    chown -R -h -- 0:0 "$vp_partial" || {
      echo "chown of the new tree failed" >&2
      return 4
    }
    chmod -R -- u=rwX,go=rX "$vp_partial" || {
      echo "chmod of the new tree failed" >&2
      return 4
    }
  fi
  verify_manifest "$vp_partial" || return 4
  vp_file_line=$(head -n 1 "$vp_partial/VERSION" || true)
  vp_file_ver=${vp_file_line%% *}
  [ "$vp_file_ver" = "$vp_new" ] || {
    echo "VERSION file does not match archive version" >&2
    return 4
  }

  if [ -e "$vp_root/$vp_new" ] || [ -L "$vp_root/$vp_new" ]; then
    if [ "$vp_new" != "$vp_old" ] || [ "$vp_re" != 1 ]; then
      echo "version directory already exists: $vp_root/$vp_new" >&2
      return 4
    fi
    if [ -L "$vp_root/$vp_new" ] || [ ! -d "$vp_root/$vp_new" ]; then
      echo "version path is not a directory: $vp_root/$vp_new" >&2
      return 4
    fi
    vp_backup=$vp_root/.$vp_new.backup.$$
    if [ -e "$vp_backup" ] || [ -L "$vp_backup" ]; then
      echo "backup path already exists: $vp_backup" >&2
      return 4
    fi
    mv -T -- "$vp_root/$vp_new" "$vp_backup" || return 4
  fi
  mv -T -- "$vp_partial" "$vp_root/$vp_new" || {
    if [ -n "$vp_backup" ]; then
      mv -T -- "$vp_backup" "$vp_root/$vp_new" || true
    fi
    echo "cannot move partial tree into the version directory" >&2
    return 4
  }
  vp_drop_partial=0
  # 先對新目錄裡的實體檔 setcap、再探測。current 仍指著舊版，探測失敗就不用切回去。
  viple_try_setcap "$vp_root" "$vp_root/$vp_new/bin/viplestream-server" || true
  if ! viple_probe_binary "$vp_root" "$vp_new"; then
    echo "start probe failed; leaving the previous current symlink in place" >&2
    viple_park_failed
    return 2
  fi
  # §REVIEW-1215 SV-R086：切換失敗時原本直接 return 4，新樹留在版號目錄上，之後同一版的更新都回
  # 「version directory already exists」。和探測失敗一樣先把新樹移開（同版重裝時把備份放回）；此時 current 仍指舊版。
  if ! viple_switch_link "$vp_root" "$vp_new"; then
    echo "cannot switch current to $vp_new" >&2
    viple_park_failed
    return 4
  fi
  if ! viple_maybe_restart; then
    echo "service restart failed; rolling current back" >&2
    if [ -n "$vp_old" ] && [ "$vp_old" != "$vp_new" ]; then
      viple_switch_link "$vp_root" "$vp_old" || true
    fi
    # 和探測失敗一樣要把新樹移開，否則同一版再試會回「version directory already exists」。
    # current 仍指著新版而且沒有備份可還原時（切不回去、或第一次安裝）不動，免得 current 懸空。
    vp_cur_now=$(readlink -- "$vp_root/current" 2>/dev/null || true)
    if [ -n "$vp_backup" ] || [ "$vp_cur_now" != "$vp_new" ]; then
      viple_park_failed
    fi
    viple_restart_previous
    # 2 會被記成「這一版在這台起不來」。舊版本來就活不穩時不能這樣算，用另一個代碼
    if [ "$vp_restarted" = 1 ] && [ "${vh_stable:-1}" = 0 ]; then
      return 6
    fi
    return 2
  fi
  # 這一版裝成功了，以前失敗留下的那一份、以及同版重裝時搬開的舊樹都不用再留。
  viple_rm_direct_child "$vp_root" "$vp_new.failed" || true
  if [ -n "$vp_backup" ] && [ -d "$vp_backup" ] && [ ! -L "$vp_backup" ]; then
    rm -rf -- "$vp_backup" || echo "WARN: could not remove $vp_backup" >&2
  fi
  echo "installed viplestream-server $vp_new (previous: ${vp_old:-none})"
  return 0
}

viple_layout_loaded=1
