#!/bin/bash
# VipleStream for Steam Frame：安裝／更新／移除（在頭盔上以一般使用者執行，不需要 root）。
#
# 為什麼不能只裝 .flatpak：Flatpak 一定會替 app 開獨立的 PID namespace（沒有 finish-arg 能關），Frame 的 SteamVR
# 用 PID 辨識 OpenXR client，兩邊對不上會讓 SteamVR 出錯甚至重啟（finish-args.md §6）。程式偵測到這種沙盒就停用
# VR 模式與影片模式（vrlauncher.cpp 的 inPidNamespacedSandbox），只剩桌面模式。這支腳本另外裝一個啟動器：
#   - 以 FLATPAK_BWRAP 換上只拿掉 --unshare-pid 的 bwrap 包裝（Flatpak 的其他隔離都還在）；
#   - 執行期加上 OpenXR 連 SteamVR 需要的 /opt/steamvr（唯讀）、/tmp、/dev/shm（這三條不進 manifest，理由同上）；
#   - 把啟動器加進 Steam 收藏庫，並蓋掉選單裡 Flatpak 匯出的捷徑，兩個入口開的都是同一個啟動器；
#   - §AUTO-UPDATE：裝一個 systemd user timer（viplestream-update.timer），開機 10 分鐘後、之後每 6 小時檢查 GitHub
#     最新版；有 VipleStream-SteamFrame-<版>-linux-arm64.run 就只下載那個（驗 sha256 後執行），沒有才退回 .flatpak＋
#     …-linux-arm64-install.sh 兩個檔。沒開著才裝。2.0.417 以前的舊短檔名 2.1.28 起不再找（docs/building.md §3.1）。
#     依 app 設定頁的「App updates」（updatemode：0 不檢查、1 只通知、2 自動安裝，預設 2）決定要不要裝；
#     開發可執行 auto-update.sh --api-url <url>（本機 http 或 https 的 release JSON，只這次，不讀環境變數）；
#   - §VR-NETSEL：裝 viplestream-netmode.service。VipleStream 串流 VR 時可以要求「只用轉接器」：服務把 wlan0 暫時交出
#     NetworkManager 的管理（頭盔只有一個無線電，家用 Wi-Fi 連著會輪流用、熱點那條整段收不到）；app 5 秒沒更新請求、
#     轉接器沒有連線、或 app 要求恢復時立刻交還（自動接回家用 Wi-Fi）。重開機本來就會還原；
#   - 收藏庫（與 SteamVR）的封面圖與圖示：從安裝好的 app 複製（/app/share/viplestream/steam/）。Flatpak 匯出的圖示只有
#     SVG 主題名稱，Steam 捷徑認不得，沒有這一步捷徑就沒有圖。
#
# 用法：
#   bash install-steamframe.sh [VipleStream-Client-X.Y.Z-linux-arm64.flatpak]   安裝或更新
#   bash install-steamframe.sh --no-steam [bundle]                               不加 Steam 捷徑
#   bash install-steamframe.sh --uninstall                                       移除（Steam 捷徑要自己刪）
# 沒給 bundle 時，在這支腳本所在的資料夾與目前資料夾找版號最新的 VipleStream-Client-*-linux-arm64.flatpak。
set -euo pipefail

APP_ID=io.github.finaltwinsen.VipleStream
BRANCH=stable
DEST="$HOME/.local/share/viplestream-frame"
LAUNCHER="$DEST/VipleStream"
SHIM="$DEST/bwrap-nopid"
DESKTOP="$HOME/.local/share/applications/$APP_ID.desktop"

die() { echo "error: $*" >&2; exit 1; }
say() { echo "[viplestream] $*"; }

ADD_STEAM=1
UNINSTALL=0
BUNDLE=""
for a in "$@"; do
    case "$a" in
        --no-steam) ADD_STEAM=0 ;;
        --uninstall) UNINSTALL=1 ;;
        -h|--help) sed -n '2,17p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        -*) die "unknown option: $a (see --help)" ;;
        *) BUNDLE="$a" ;;
    esac
done

[ "$(id -u)" != 0 ] || die "run this as your normal user, not root"
command -v flatpak >/dev/null || die "flatpak not found"
[ -x /usr/bin/bwrap ] || die "/usr/bin/bwrap not found"

if [ "$UNINSTALL" = 1 ]; then
    systemctl --user disable --now viplestream-hotspot.service viplestream-update.timer viplestream-netmode.service 2>/dev/null || true
    rm -f "$HOME/.config/systemd/user/viplestream-hotspot.service" "$HOME/.config/systemd/user/viplestream-netmode.service" "$HOME/.config/systemd/user/viplestream-update.service" "$HOME/.config/systemd/user/viplestream-update.timer"
    systemctl --user daemon-reload 2>/dev/null || true
    rm -rf "$DEST/update"
    rm -f "$LAUNCHER" "$SHIM" "$DEST/update-hotspot.sh" "$DEST/netmode.sh" "$DEST/auto-update.sh" "$DEST/auto-update.log" "$DEST/installed-version" "$DEST/update-failed" "$DEST/icon.png" "$DEST/no-steam" "$DEST/steam-shortcuts" "$DESKTOP"
    rmdir "$DEST" 2>/dev/null || true
    flatpak --user uninstall -y "$APP_ID//$BRANCH" 2>/dev/null || true
    say "removed. Delete the VipleStream shortcut from your Steam library by hand."
    exit 0
fi

[ "$(uname -m)" = aarch64 ] || die "this is for the Steam Frame (aarch64); this machine is $(uname -m)"

# 找 bundle：腳本所在資料夾優先，再找目前資料夾；同時有多個版本時取版號最大的
if [ -z "$BUNDLE" ]; then
    here="$(dirname "$(readlink -f "$0")")"
    # §REVIEW-1111（第二輪）：只拿檔名比版號（原本連資料夾路徑一起排序，兩個資料夾都有檔案時變成比路徑的字母順序）；
    # 同版號時腳本所在資料夾的排在後面、被 tail 選到
    BUNDLE="$( for f in "$PWD"/VipleStream-Client-*-linux-arm64.flatpak "$here"/VipleStream-Client-*-linux-arm64.flatpak; do
                   if [ -f "$f" ]; then printf '%s\n' "$f"; fi
               done \
               | awk -F/ '{ print $NF "\t" $0 }' | sort -s -t "$(printf '\t')" -k1,1V | tail -n 1 | cut -f2-)"
    [ -n "$BUNDLE" ] || die "no VipleStream-Client-*-linux-arm64.flatpak next to this script or in $PWD; pass its path"
fi
[ -f "$BUNDLE" ] || die "not found: $BUNDLE"

say "installing $(basename "$BUNDLE") (the first install also downloads the KDE runtime from Flathub)"
flatpak --user install -y --noninteractive --reinstall --bundle "$BUNDLE"

mkdir -p "$DEST" "$(dirname "$DESKTOP")"
# §REVIEW-1119：--no-steam 要留到自動更新。否則 auto-update.sh 重跑安裝腳本時會補上使用者不要的 Steam 捷徑。
if [ "$ADD_STEAM" = 0 ]; then
    : > "$DEST/no-steam"
else
    rm -f "$DEST/no-steam"
fi

# bwrap 包裝：只拿掉 --unshare-pid。flatpak 把大部分 bwrap 參數放在 --args <fd>（NUL 分隔），少數直接放在命令列，兩種都處理
cat > "$SHIM" <<'EOF'
#!/bin/bash
# VipleStream（install-steamframe.sh 安裝）：轉呼叫 /usr/bin/bwrap，只拿掉 --unshare-pid，其他參數原樣保留
out=()
while [ $# -gt 0 ]; do
    case "$1" in
        --args)
            mapfile -d '' -t inner < "/proc/self/fd/$2"
            filt=()
            for a in "${inner[@]}"; do [ "$a" = --unshare-pid ] || filt+=("$a"); done
            exec {nfd}< <(printf '%s\0' "${filt[@]}")
            out+=(--args "$nfd")
            shift 2
            ;;
        --unshare-pid) shift ;;
        *) out+=("$1"); shift ;;
    esac
done
exec /usr/bin/bwrap "${out[@]}"
EOF

cat > "$LAUNCHER" <<EOF
#!/bin/bash
# VipleStream（install-steamframe.sh 安裝）：不開 PID namespace，並開放 OpenXR 連 SteamVR 需要的路徑
export FLATPAK_BWRAP="$SHIM"
exec /usr/bin/flatpak run --branch=$BRANCH --arch=aarch64 \\
    --filesystem=/opt/steamvr:ro --filesystem=/tmp --device=shm \\
    $APP_ID "\$@"
EOF
chmod 755 "$SHIM" "$LAUNCHER"

# 安裝頭盔熱點更新小工具與 systemd user service（§VR-HOTSPOT-AUTO）。內嵌在安裝腳本裡：release 只附這一個 .sh
cat > "$DEST/update-hotspot.sh" <<'HOTSPOT_EOF'
#!/bin/bash
# update-hotspot.sh — 把 Steam Frame 頭盔目前的熱點資訊同步到我們 App 的 Flatpak 資料目錄（§VR-HOTSPOT-AUTO）
# 由 install-steamframe.sh 安裝成 systemd user service（viplestream-hotspot.service）。
#
# 來源：softapmanager.service 的 journal。熱點由頭盔上的 Steam 開機時送 create 指令建立，2026-10-30 在頭盔上確認格式是
#   <標籤>: <編號> [create<TAB><SSID><TAB><passphrase><TAB>hbs6<TAB><介面><TAB>--hidden]
# （hbs6＝6 GHz，6 GHz 只能 WPA3-SAE；--hidden＝不廣播 SSID）。目前使用者在 wheel 群組，讀得到系統 journal。
#
# 安全：金鑰絕不輸出到 stdout／stderr／journal（不 set -x、不 echo）；檔案 0600、目錄 0700、先寫暫存檔再 rename；
#       解析不到就刪掉舊檔，不留過期的機密。JSON 用 python3 產生（正確跳脫），金鑰經環境變數傳給 python（只有本使用者看得到）。
set -euo pipefail
set +x

TARGET_DIR="$HOME/.var/app/io.github.finaltwinsen.VipleStream/data/viplestream"
TARGET_FILE="$TARGET_DIR/hotspot.json"
APP_HOME="$HOME/.var/app/io.github.finaltwinsen.VipleStream"

# §REVIEW-1213 M11：$TARGET_DIR 底下沙盒內的 app 寫得到，這支服務卻在沙盒外執行。原本用可預測的暫存檔名
# （hotspot.json.tmp.$$）＋shell 重導向／chmod／mv，fallback 的 python 也沒有 O_NOFOLLOW：app 先放好符號連結，
# 這裡就會把含 Wi-Fi 金鑰的 JSON 寫到連結指的地方。改成：從 app 目錄（沙盒內是掛載點，換不掉）逐層用
# O_DIRECTORY|O_NOFOLLOW 開目錄 fd，暫存檔以 O_CREAT|O_EXCL|O_NOFOLLOW＋dir_fd 建立（名字含亂數），寫完用 dir_fd
# 做 os.replace（rename 換掉的是目錄項本身，不跟連結）。JSON 本體從 stdin 讀，金鑰不經過 shell 變數或命令列；
# stdin 是空的就不寫。暫存檔名保留 hotspot.json.tmp. 前綴，parse_and_update 開頭的清理靠它。
write_hotspot_json() {
    # 全新安裝時 Flatpak 可能還沒建 app 目錄（服務在安裝當下就啟動）。這一層在 ~/.var/app 底下，沙盒內的 app 換不掉。
    mkdir -p -m 0700 "$APP_HOME" || return 1
    HS_APP_HOME="$APP_HOME" python3 -c "$(cat <<'PYEOF'
import os, secrets, sys
body = sys.stdin.buffer.read()
if not body:
    raise SystemExit(0)
fd = os.open(os.environ["HS_APP_HOME"], os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
try:
    for part in ("data", "viplestream"):
        try:
            os.mkdir(part, 0o700, dir_fd=fd)
        except FileExistsError:
            pass
        nfd = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=fd)
        os.close(fd)
        fd = nfd
    tmp = "hotspot.json.tmp.%d.%s" % (os.getpid(), secrets.token_hex(8))
    tfd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600, dir_fd=fd)
    try:
        with os.fdopen(tfd, "wb") as f:
            f.write(body)
        os.replace(tmp, "hotspot.json", src_dir_fd=fd, dst_dir_fd=fd)
    except BaseException:
        try:
            os.unlink(tmp, dir_fd=fd)
        except OSError:
            pass
        raise
finally:
    os.close(fd)
PYEOF
)"
}

parse_and_update() {
    local line rest ssid key band_tok _unused hidden=false
    rm -f "$TARGET_DIR"/hotspot.json.tmp.* 2>/dev/null || true  # 被中斷的寫入留下的暫存檔（含金鑰）
    line="$(journalctl -u softapmanager.service -b --no-pager -o cat 2>/dev/null | grep -F "[create$(printf '\t')" | tail -n 1 || true)"
    if [ -z "$line" ]; then
        # §FRAME-HOTSPOT-AUTO（2026-11-15）：這次開機熱點沒有開過（使用者把「啟用串流轉接器」關掉）。以前這裡把檔案刪掉，
        # client 就沒有資料可以在 host 就在旁邊時自動把熱點開起來。改成從 Steam 的設定讀配對時定下的那一組
        # （config.vdf 的 WifiAPPairedSSID／WifiAPPairedPassword，Steam 開機時送 create 用的就是它）；讀不到就留著舊檔。
        # 整段在 python 裡做：金鑰不經過 shell 變數、不輸出。
        # §REVIEW-1213 M11：這段 python 只產生 JSON（stdout）與 log（stderr），寫檔交給 write_hotspot_json
        { HS_TARGET="$TARGET_FILE" python3 - <<'PYEOF' | write_hotspot_json || echo "[VIPLE-VR-HOTSPOT] failed to write hotspot.json" >&2; } || true
import json, os, re, sys
target = os.environ["HS_TARGET"]
try:
    text = open(os.path.expanduser("~/.local/share/Steam/config/config.vdf"), encoding="utf-8", errors="replace").read()
except OSError:
    raise SystemExit(0)
def val(name):
    m = re.search(r'"%s"\s*"([^"\\\t\r\n]*)"' % name, text)
    return m.group(1) if m else ""
ssid, key = val("WifiAPPairedSSID"), val("WifiAPPairedPassword")
if not (1 <= len(ssid.encode()) <= 32 and 8 <= len(key) <= 64):
    raise SystemExit(0)
old_text = ""
try:
    # §REVIEW-1213 M11：讀舊檔也不跟符號連結
    with os.fdopen(os.open(target, os.O_RDONLY | os.O_NOFOLLOW), encoding="utf-8") as f:
        old_text = f.read(8192)
except (OSError, ValueError):
    pass
# §VR-HOTSPOT-CH-STABLE-1214：熱點關著讀不到頻道。舊檔是同一組憑證、有合法頻道就沿用（之後 App 用這組憑證開熱點時，
# 送給 host 的頻道多半就對；開起來後 create 那條路讀到實際頻道、不同才改寫）。寫 0 的話開熱點後一定會 0→N 改一次
channel = 0
try:
    old = json.loads(old_text) if old_text else None
except ValueError:
    old = None
if isinstance(old, dict) and old.get("ssid") == ssid and old.get("key") == key and old.get("band") == "6GHz":
    oc = old.get("channel")
    if isinstance(oc, int) and not isinstance(oc, bool) and 1 <= oc <= 233:
        channel = oc
body = json.dumps({"version": 1, "ssid": ssid, "key": key, "band": "6GHz", "channel": channel, "auth_type": 2,
                   "hidden": True, "source": "steam-config"}, indent=2)
if old_text.strip() == body:
    raise SystemExit(0)
sys.stdout.write(body + "\n")
sys.stdout.flush()
print("[VIPLE-VR-HOTSPOT] hotspot is off - kept the paired credentials from the Steam settings (ssid=%s*** keylen=%d)" % (ssid[:3], len(key)), file=sys.stderr)
PYEOF
        return 0
    fi
    # 欄位以 Tab 分隔（2026-10-30 在頭盔上確認），SSID 可能含空白，所以只用 Tab 切
    rest="${line#*\[create$'\t'}"
    IFS=$'\t' read -r ssid key band_tok _unused <<< "$rest"
    # §REVIEW-1119：--hidden 必須是獨立的 Tab 欄位。比對子字串會把 SSID 或金鑰裡的字樣當成旗標。
    case "$rest" in
        *$'\t--hidden'|*$'\t--hidden'$'\t'*) hidden=true ;;
    esac

    # 驗證：SSID 1–32 位元組；WPA passphrase 8–63 字元或 64 個十六進位字元
    # §REVIEW-1119：${#ssid} 在 UTF-8 語系算的是字數。超過 32 位元組的 SSID，App 會拒收這份憑證。
    ssid_bytes=$(printf '%s' "$ssid" | wc -c)
    ssid_bytes=${ssid_bytes//[[:space:]]/}
    if [ -z "${ssid:-}" ] || [ -z "${ssid_bytes:-}" ] || [ "$ssid_bytes" -gt 32 ] || [ -z "${key:-}" ] || [ ${#key} -lt 8 ] || [ ${#key} -gt 64 ]; then
        rm -f "$TARGET_FILE"
        echo "[VIPLE-VR-HOTSPOT] could not parse the softapmanager create line; hotspot.json removed"
        return 0
    fi
    local band="5GHz" channel=0 auth_type=1
    if [ "$band_tok" = "hbs6" ]; then
        band="6GHz"
        auth_type=2  # 6 GHz 只能 WPA3-SAE
    fi
    # §VR-HOTSPOT-6G-HIDDEN-1214：把熱點實際的頻道一起交給 host（TLV 本來就有 channel 欄位，以前一律 0）。
    # Linux host 拿它釘 NetworkManager 的 band＋channel；舊 server 不看這個欄位。只讀 `iw dev wlanap info` 的 channel 那一行
    # （不讀 SSID、位址）。
    # §VR-HOTSPOT-CH-STABLE-1214：頻道一變，client 下一輪（5 秒內）就會在場次中重送熱點資訊，host 每收到一則內容不同的
    # 就重開一輪加入流程（Windows 重設看門狗、Linux 重新挑網卡）。所以不能「先寫 0、之後補成 37」：
    #   1. 介面 wlanap 已經在、只是還讀不到頻道（剛 create）→ 每秒再讀，最多 6 次；介面不在（熱點沒開）就不等。
    #   2. 還是讀不到 → 舊檔的 SSID／金鑰／頻段相同時沿用舊檔的頻道（不退回 0）；憑證變了才寫 0（憑證優先送到）。
    #      沿用的頻道可能過期（熱點關掉後換了頻道）：host 會釘錯頻（Linux 的釘頻失敗不會自己拿掉），但熱點一開起來
    #      這裡就讀到實際頻道、改寫，client 5 秒內重送，host 開新的一輪照新頻道連；寫 0 的話同一個時點一樣會 0→N 重送一次。
    #   3. 內容跟舊檔逐字相同就不重寫（以前 softapmanager 每一行紀錄都重寫一次）。
    if command -v iw >/dev/null 2>&1; then
        local ch try
        for try in 1 2 3 4 5 6; do
            iw dev wlanap info >/dev/null 2>&1 || break  # 介面不在：熱點沒開，等也沒用
            ch="$(iw dev wlanap info 2>/dev/null | awk '$1 == "channel" { print $2; exit }')" || ch=""  # pipefail＋set -e：iw 中途失敗不可結束整支
            case "$ch" in
                ''|*[!0-9]*) ;;
                *) if [ "$ch" -ge 1 ] && [ "$ch" -le 233 ]; then channel="$ch"; break; fi ;;
            esac
            if [ "$try" -lt 6 ]; then sleep 1; fi  # 不用 `[ ] && sleep`：最後一圈會讓迴圈回非 0，set -e 下整支結束
        done
    fi

    # §REVIEW-1213 M11：不再自己組暫存檔路徑再重導向／chmod／mv（會跟符號連結），改交給 write_hotspot_json。
    # §VR-HOTSPOT-CH-STABLE-1214：比對舊檔、沿用頻道、相同不寫都在 python 裡做（金鑰不經過額外的 shell 變數）；
    # 沒有輸出＝不寫，write_hotspot_json 遇到空的 stdin 直接結束
    HS_TARGET="$TARGET_FILE" HS_SSID="$ssid" HS_KEY="$key" HS_BAND="$band" HS_CH="$channel" HS_AUTH="$auth_type" HS_HIDDEN="$hidden" python3 - <<'PYEOF' | write_hotspot_json || {
import json, os, sys
new = {"version": 1, "ssid": os.environ["HS_SSID"], "key": os.environ["HS_KEY"], "band": os.environ["HS_BAND"],
       "channel": int(os.environ["HS_CH"]), "auth_type": int(os.environ["HS_AUTH"]),
       "hidden": os.environ["HS_HIDDEN"] == "true"}
old_text = None
try:
    # 讀舊檔也不跟符號連結（同 §REVIEW-1213 M11）
    with os.fdopen(os.open(os.environ["HS_TARGET"], os.O_RDONLY | os.O_NOFOLLOW), encoding="utf-8") as f:
        old_text = f.read(8192)
except (OSError, ValueError):
    pass
kept = False
if new["channel"] == 0 and old_text:
    try:
        old = json.loads(old_text)
    except ValueError:
        old = None
    # 同一組憑證、同頻段（含 steam-config 那份）才沿用；頻道是熱點的屬性，跟 hidden／auth_type 無關
    if isinstance(old, dict) and all(old.get(k) == new[k] for k in ("ssid", "key", "band")):
        oc = old.get("channel")
        if isinstance(oc, int) and not isinstance(oc, bool) and 1 <= oc <= 233:
            new["channel"] = oc
            kept = True
text = json.dumps(new, indent=2) + "\n"
if old_text == text:
    raise SystemExit(0)
sys.stdout.write(text)
sys.stdout.flush()
print("[VIPLE-VR-HOTSPOT] updated ssid=%s*** keylen=%d band=%s channel=%d%s hidden=%s" %
      (new["ssid"][:3], len(new["key"]), new["band"], new["channel"], " (kept, not readable now)" if kept else "",
       "true" if new["hidden"] else "false"), file=sys.stderr)
PYEOF
        echo "[VIPLE-VR-HOTSPOT] failed to write hotspot.json" >&2
        return 1
    }
}

if [ "${1:-}" = "--daemon" ] || [ "${1:-}" = "--follow" ]; then
    parse_and_update || true
    # §FRAME-HOTSPOT-AUTO（2026-11-16）：App 在區網場次自動開的熱點記在它名下（hotspot-opened，它每幾秒更新一次檔案時間）。
    # App 不正常結束、之後也沒有再開時沒有人會關——這裡在沙箱外補關：標記檔超過 120 秒沒被更新、熱點還開著就送 teardown。
    (
        while sleep 20; do
            MARK="$TARGET_DIR/hotspot-opened"
            [ -f "$MARK" ] || continue
            # §REVIEW-1119：檢查存在和 stat 中間檔案可能被刪掉。stat 失敗若當成 mtime 0，age 會變成現在的秒數，誤送 teardown。
            mtime="$(stat -c %Y "$MARK" 2>/dev/null)" || continue
            age=$(( $(date +%s) - mtime ))
            [ "$age" -ge 120 ] || continue
            HS_MARK="$MARK" python3 - <<'PYEOF' || true
import os, socket
def ask(cmd):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(5)
    try:
        s.connect("/run/softapmanager.socket")
        s.sendall(cmd.encode())
        return s.recv(256).decode("utf-8", "replace").split("\t")[0]
    except OSError:
        return ""
    finally:
        s.close()
state = ask("status")
if state == "2" and ask("teardown") != "1":
    raise SystemExit(0)
if state in ("0", "2"):
    try:
        os.unlink(os.environ["HS_MARK"])
    except OSError:
        pass
    if state == "2":
        print("[VIPLE-VR-HOTSPOT] the app that switched the hotspot on is gone - hotspot switched off")
PYEOF
        done
    ) &
    # softapmanager 有新紀錄（熱點重建、換頻道）就重新解析
    journalctl -u softapmanager.service -b -n 0 -f -o cat 2>/dev/null | while read -r _; do
        parse_and_update || true
    done
else
    parse_and_update
fi
HOTSPOT_EOF
chmod 755 "$DEST/update-hotspot.sh"
mkdir -p "$HOME/.config/systemd/user"
cat > "$HOME/.config/systemd/user/viplestream-hotspot.service" <<'HOTSPOT_EOF'
[Unit]
Description=VipleStream Headset Hotspot Sync Helper
After=default.target

[Service]
Type=simple
ExecStart=%h/.local/share/viplestream-frame/update-hotspot.sh --daemon
Restart=always
RestartSec=5

[Install]
WantedBy=default.target
HOTSPOT_EOF
systemctl --user daemon-reload 2>/dev/null || true
systemctl --user enable --now viplestream-hotspot.service 2>/dev/null || true
say "installed and enabled viplestream-hotspot.service"

# §AUTO-UPDATE：記下裝的版號（從 bundle 檔名），給自動更新比對
ver="$(basename "$BUNDLE" | sed -n 's/^VipleStream-Client-\([0-9][0-9.]*\)-linux-arm64.*\.flatpak$/\1/p')"
# set -e: a bare `[ ... ] && ...` aborts the whole installer when the test is false (bundle name without a version)
if [ -n "$ver" ]; then echo "$ver" > "$DEST/installed-version"; fi

# 自動更新小工具。先寫暫存檔再 rename：自動更新本身就是在跑這支安裝腳本，換成新 inode 才不會改到正在執行的那份
cat > "$DEST/auto-update.sh.tmp" <<'AUTO_EOF'
#!/bin/bash
# auto-update.sh — VipleStream for Steam Frame 自動更新（§AUTO-UPDATE；install-steamframe.sh 安裝，viplestream-update.timer 執行）
# 1. HEAD github.com/.../releases/latest（不吃 API 配額）讀最新版號，跟 installed-version 比。
#    §FRAME-RUN：--api-url <url> 改拿這份 release JSON（這次執行），就不打 GitHub 的 HEAD。
# 2. 有新版：有 …-linux-arm64.run 就下載它，沒有才取 .flatpak 與安裝腳本。都驗 GitHub sha256；缺 digest 或不符就放棄
# 3. VipleStream 沒開著才安裝（開著就等下一輪）；設定頁選「只通知」或「不檢查」時不安裝。--no-steam 沿用 $DEST/no-steam
set -uo pipefail
REPO=finaltwinsen/VipleStream
APP_ID=io.github.finaltwinsen.VipleStream
DEST="$HOME/.local/share/viplestream-frame"
WORK="$DEST/update"
LOG="$DEST/auto-update.log"
CONF="$HOME/.var/app/$APP_ID/config/VipleStream/VipleStream.conf"

log() { echo "$(date '+%F %T') [VIPLE-UPDATE] $*" >> "$LOG"; }
trim_log() { [ -f "$LOG" ] && tail -n 300 "$LOG" > "$LOG.tmp" && mv -f "$LOG.tmp" "$LOG"; }
trap trim_log EXIT

# §FRAME-RUN：--api-url 只換 release JSON 的來源。systemd 的 timer 不帶參數，正式路徑不變。
# 不用網址前綴比對：http://127.0.0.1.evil.com 會被當成 127.0.0.1。
API_URL=
url_ok() {
  local u rest hostport host port
  u=$(printf '%s' "$1" | tr '[:upper:]' '[:lower:]')
  case "$u" in
    *\\*|*'@'*|*' '*|*'	'*|*'
'*|*'
'*) return 1 ;;
    *..*) return 1 ;;
    *[?]*) return 1 ;;
    *[#]*) return 1 ;;
  esac
  case "$u" in
    https://?*)
      rest=${u#https://}
      ;;
    http://*)
      rest=${u#http://}
      case "$rest" in
        127.0.0.1|127.0.0.1/*|localhost|localhost/*) ;;
        127.0.0.1:*|localhost:*) ;;
        *) return 1 ;;
      esac
      ;;
    *) return 1 ;;
  esac
  hostport=${rest%%/*}
  case "$hostport" in
    *:*)
      host=${hostport%%:*}
      port=${hostport#*:}
      case "$port" in
        ''|*[!0-9]*) return 1 ;;
      esac
      ;;
    *) host=$hostport ;;
  esac
  case "$host" in
    '' ) return 1 ;;
  esac
  case "$u" in
    http://*)
      case "$host" in
        127.0.0.1|localhost) ;;
        *) return 1 ;;
      esac
      ;;
  esac
  return 0
}
while [ $# -gt 0 ]; do
  case "$1" in
    --api-url)
      if [ $# -lt 2 ] || [ -z "$2" ]; then log "--api-url needs a url"; exit 0; fi
      API_URL=$2
      shift 2
      ;;
    --api-url=*)
      API_URL=${1#--api-url=}
      if [ -z "$API_URL" ]; then log "--api-url needs a url"; exit 0; fi
      shift
      ;;
    *)
      log "unknown argument: $1"
      exit 0
      ;;
  esac
done
if [ -n "$API_URL" ] && ! url_ok "$API_URL"; then
  log "refusing api url"
  exit 0
fi

mode="$(sed -n 's/^updatemode=\([0-9]\)$/\1/p' "$CONF" 2>/dev/null | tail -n 1)"
mode="${mode:-2}"
if [ "$mode" = 0 ]; then exit 0; fi

cur="$(cat "$DEST/installed-version" 2>/dev/null || true)"
api=
if [ -n "$API_URL" ]; then
  # 有 --api-url 就不打 GitHub 的 HEAD。這支 URL 就是整份 release JSON，不跟著重新導向。
  json_tmp=$(mktemp 2>/dev/null) || { log "dev release JSON failed"; exit 0; }
  code=$(curl -sS --max-time 30 -o "$json_tmp" -w '%{http_code}' -H 'Accept: application/vnd.github+json' "$API_URL") \
    || { log "dev release JSON failed"; rm -f "$json_tmp"; exit 0; }
  if [ "$code" != 200 ]; then log "dev release JSON status $code"; rm -f "$json_tmp"; exit 0; fi
  api=$(cat "$json_tmp")
  rm -f "$json_tmp"
  parsed=$(printf '%s' "$api" | python3 -c '
import json, sys
try:
    rel = json.load(sys.stdin)
except Exception:
    print("ERR parse")
    raise SystemExit(0)
if rel.get("draft") or rel.get("prerelease"):
    print("ERR draft")
    raise SystemExit(0)
tag = (rel.get("tag_name") or "").strip()
if tag[:1] in ("v", "V"):
    tag = tag[1:]
if not tag:
    print("ERR tag")
    raise SystemExit(0)
print("OK " + tag)
') || { log "dev release JSON has no usable tag"; exit 0; }
  status=${parsed%% *}
  loc=${parsed#* }
  if [ "$status" != "OK" ]; then log "dev release JSON: $loc"; exit 0; fi
  case "$loc" in
    [0-9]*.*[0-9]*) ;;
    *) log "dev tag is not a version: $loc"; exit 0 ;;
  esac
else
  loc="$(curl -fsSI --max-time 30 -A "VipleStream-SteamFrame-Updater/${cur:-0}" "https://github.com/$REPO/releases/latest" \
         | tr -d '\r' | sed -n 's/^[Ll]ocation: .*\/releases\/tag\/v\{0,1\}\([0-9][0-9.]*\)$/\1/p')"
  if [ -z "$loc" ]; then log "check failed (no network or GitHub unreachable)"; exit 0; fi
fi
newer="$(printf '%s\n%s\n' "${cur:-0}" "$loc" | sort -V | tail -n 1)"
if [ "$loc" = "$cur" ] || [ "$newer" != "$loc" ]; then exit 0; fi
log "update available: ${cur:-unknown} -> $loc (updatemode=$mode)"
if [ "$mode" != 2 ]; then exit 0; fi
if flatpak ps --columns=application 2>/dev/null | grep -qx "$APP_ID"; then
    log "VipleStream is running; will install after it closes"
    exit 0
fi

# §REVIEW-1223 R9-L8：同一版安裝失敗太多次就改成一天試一次（下載好的檔會留著重用）。以前每 6 小時整包重抓一次，
# 在手機熱點上會一直耗流量；完全停下來的話，空間不足這類原因排除之後也不會再試。
FAILED_FILE="$DEST/update-failed"
MAX_FAILS=3
fails=0
failed_ver=
if [ -f "$FAILED_FILE" ]; then read -r failed_ver fails < "$FAILED_FILE" || true; fi
case "$fails" in ''|*[!0-9]*) fails=0 ;; esac
if [ "$failed_ver" != "$loc" ]; then fails=0; fi
if [ "$fails" -ge "$MAX_FAILS" ]; then
  if [ -z "$(find "$FAILED_FILE" -mmin +1440 2>/dev/null)" ]; then
    log "v$loc failed to install $fails times; trying again a day after the last attempt"
    exit 0
  fi
  log "v$loc failed to install $fails times; trying once more today"
fi

# 上一輪下載好、雜湊相符的檔案留著用（下面會重驗），其他版本的刪掉
if [ -L "${WORK:?}" ]; then rm -f -- "$WORK"; fi
mkdir -p -m 0700 "$WORK" || { log "cannot create the download folder"; exit 0; }
find "$WORK" -mindepth 1 -maxdepth 1 ! -name "VipleStream-*-$loc-*" -exec rm -rf -- {} +
sums=
if [ -z "$api" ]; then
  api="$(curl -fsS --max-time 30 -H 'Accept: application/vnd.github+json' "https://api.github.com/repos/$REPO/releases/tags/v$loc")" || api=
  if [ -z "$api" ]; then
    # §REVIEW-1223 R9-L8：GitHub API 每個對外 IP 有次數上限（共用 IP 的網路常被用光）。跟其他平台一樣改讀 release 裡的
    # 校驗檔；檔名要完全相符，查不到雜湊的檔案一樣不裝。
    base="https://github.com/$REPO/releases/download/v$loc"
    sums="$(curl -fsSL --max-time 30 --max-filesize 1048576 "$base/VipleStream-$loc-SHA256SUMS.txt")" || sums=
    if [ -z "$sums" ]; then log "release API failed"; exit 0; fi
    log "release API failed; using the checksum file"
    api="$(printf '%s' "$sums" | python3 -c '
import json, re, sys
base = sys.argv[1]
assets = []
for line in sys.stdin:
    m = re.fullmatch(r"([0-9A-Fa-f]{64}) [ *]([A-Za-z0-9._+-]+)", line.rstrip("\r\n"))
    if m:
        assets.append({"name": m.group(2), "digest": "sha256:" + m.group(1).lower(),
                       "browser_download_url": base + "/" + m.group(2)})
print(json.dumps({"assets": assets}))
' "$base")" || { log "cannot parse the checksum file"; exit 0; }
  fi
fi
plan="$(printf '%s' "$api" | python3 -c '
import json, sys
v = sys.argv[1]
by = {}
for a in json.load(sys.stdin).get("assets", []):
    name = a.get("name")
    if name:
        by[name] = a

def emit(kind, name):
    a = by.get(name)
    if not a:
        return
    d = (a.get("digest") or "").strip().lower()
    sha = d.split(":", 1)[1] if d.startswith("sha256:") and len(d) == 71 else ""
    print(kind, name, sha, a.get("browser_download_url") or "")

run_name = "VipleStream-SteamFrame-%s-linux-arm64.run" % v
if run_name in by:
    emit("run", run_name)
else:
    emit("bundle", "VipleStream-Client-%s-linux-arm64.flatpak" % v)
    emit("installer", "VipleStream-SteamFrame-%s-linux-arm64-install.sh" % v)
' "$loc")" || { log "cannot parse release"; exit 0; }
n=0
asset_kind=legacy
run_file=
inst_file=
bundle_file=
# §REVIEW-1111（第二輪）：release 裡沒有頭盔的檔案時 plan 是空的；原本照樣進迴圈一次、記成「沒有 sha256」
# §FRAME-RUN：有單一 .run 就只下載它。沒有才退回兩檔；任一個缺 digest、下載失敗或雜湊不符都放棄，不改走另一條。
if [ -z "$plan" ]; then log "release v$loc is missing the Steam Frame files"; exit 0; fi
while read -r kind name sha url; do
    sha=$(printf '%s' "$sha" | tr '[:upper:]' '[:lower:]')
    if [ -z "$sha" ] || [ -z "$url" ]; then log "$name has no sha256 digest; refusing"; exit 0; fi
    if [ -n "$API_URL" ] && ! url_ok "$url"; then log "refusing download url for $name"; exit 0; fi
    case "$name" in ''|.*|*/*) log "refusing file name"; exit 0 ;; esac
    if [ -f "$WORK/$name" ] && [ ! -L "$WORK/$name" ] \
        && [ "$(sha256sum "$WORK/$name" | awk '{print $1}')" = "$sha" ]; then
        log "reusing the downloaded $name"
    elif [ -n "$API_URL" ]; then
        # 測試 JSON 不能把下載轉到別台。正式 GitHub asset 會 302，所以只有這條拿掉 -L。
        code=$(curl -sS --max-time 1800 -o "$WORK/$name" -w '%{http_code}' "$url") || { log "download failed: $name"; exit 0; }
        if [ "$code" != 200 ]; then log "download status $code: $name"; rm -f "$WORK/$name"; exit 0; fi
    else
        curl -fsSL --max-time 1800 -o "$WORK/$name" "$url" || { log "download failed: $name"; exit 0; }
    fi
    got="$(sha256sum "$WORK/$name" | awk '{print $1}' | tr '[:upper:]' '[:lower:]')"
    if [ "$got" != "$sha" ]; then log "sha256 mismatch: $name"; rm -f "$WORK/$name"; exit 0; fi
    if [ "$kind" = "run" ]; then
        asset_kind=run
        run_file=$name
    elif [ "$kind" = "installer" ]; then
        inst_file=$name
    elif [ "$kind" = "bundle" ]; then
        bundle_file=$name
    fi
    n=$((n + 1))
done <<< "$plan"
if [ "$asset_kind" = "run" ]; then
    if [ "$n" != 1 ]; then log "release v$loc .run plan is incomplete"; exit 0; fi
elif [ "$n" != 2 ]; then
    log "release v$loc is missing the Steam Frame files"
    exit 0
fi
if flatpak ps --columns=application 2>/dev/null | grep -qx "$APP_ID"; then
    log "VipleStream started while downloading; will install next time"
    exit 0
fi
if [ "$asset_kind" = "run" ]; then
    log "using $run_file"
else
    log "no .run in release v$loc; using the two-file installer"
fi
log "installing v$loc"
# §REVIEW-1119：安裝時若指定 --no-steam，標記檔還在就原樣傳下去，避免自動更新補上 Steam 捷徑。
nosteam=
if [ -f "$DEST/no-steam" ]; then nosteam=--no-steam; fi
install_ok=0
if [ "$asset_kind" = "run" ]; then
    # §FRAME-RUN：參數只沿用目前安裝的 --no-steam。單一檔自己會把包進去的 flatpak 交給安裝腳本。
    bash "$WORK/$run_file" $nosteam >> "$LOG" 2>&1 && install_ok=1
else
    bash "$WORK/$inst_file" $nosteam "$WORK/$bundle_file" >> "$LOG" 2>&1 && install_ok=1
fi
if [ "$install_ok" = 1 ]; then
    log "updated to v$loc"
    rm -rf -- "${WORK:?}"
    rm -f -- "$FAILED_FILE"
else
    fails=$((fails + 1))
    printf '%s %s\n' "$loc" "$fails" > "$FAILED_FILE.tmp" && mv -f -- "$FAILED_FILE.tmp" "$FAILED_FILE"
    log "install of v$loc failed (see above)"
fi
AUTO_EOF
chmod 755 "$DEST/auto-update.sh.tmp"
mv -f "$DEST/auto-update.sh.tmp" "$DEST/auto-update.sh"
cat > "$HOME/.config/systemd/user/viplestream-update.service" <<'UPD_EOF'
[Unit]
Description=VipleStream automatic update check
After=network-online.target

[Service]
Type=oneshot
ExecStart=%h/.local/share/viplestream-frame/auto-update.sh
Nice=10
UPD_EOF
cat > "$HOME/.config/systemd/user/viplestream-update.timer" <<'UPD_EOF'
[Unit]
Description=VipleStream automatic update check (every 6 hours)

[Timer]
OnBootSec=10min
OnUnitActiveSec=6h
RandomizedDelaySec=20min
Persistent=true

[Install]
WantedBy=timers.target
UPD_EOF
systemctl --user daemon-reload 2>/dev/null || true
systemctl --user enable --now viplestream-update.timer 2>/dev/null || true
say "automatic updates enabled (viplestream-update.timer; choose 'App updates' in VipleStream's settings to change)"

# §VR-NETSEL：網路狀態小服務（同樣先寫暫存檔再 rename）
cat > "$DEST/netmode.sh.tmp" <<'NETMODE_EOF'
#!/bin/bash
# netmode.sh — VipleStream for Steam Frame 的網路狀態服務（§VR-NETSEL；install-steamframe.sh 安裝成 viplestream-netmode.service）
# 讀 app 的請求 netmode-request.json（{"mode":"adapter-only"|"normal","t":<epoch>}），寫狀態 netmode-status.json。
# 只做兩件事：wlan0 交出／交還 NetworkManager 的管理。安全規則：請求超過 5 秒沒更新、轉接器的熱點沒有連線、
# 或連續 6 小時，一律交還；服務停止時也交還。家用 Wi-Fi 的名稱只存雜湊（當「地點」用）。
set -uo pipefail
DIR="$HOME/.var/app/io.github.finaltwinsen.VipleStream/data/viplestream"
REQ="$DIR/netmode-request.json"
STATUS="$DIR/netmode-status.json"
applied=normal
since=0
loc=""
err=""
station=false; wl=""; next_probe=0; reconnecting_until=0  # §REVIEW-1118：閒置時沿用上一輪網卡狀態，不要每秒重查

# §REVIEW-1205 U066#2：回傳 nmcli 的結果、錯誤文字印到 stdout。原本一律當成功，交還那一次失敗（NetworkManager
# 正在重啟、D-Bus 逾時）之後狀態仍記成 normal，不再重試，wlan0 停在 unmanaged，頭盔要到服務重啟才能上網。
give_back() {
    nmcli device set wlan0 managed yes 2>&1
}
trap 'give_back >/dev/null; exit 0' TERM INT
# 開機或服務重啟：一律從「交還」開始。這一次失敗（NetworkManager 還沒起來）就記著，主迴圈每圈再試。
giveback_pending=0
give_back >/dev/null || giveback_pending=1

ap_iface() { iw dev 2>/dev/null | awk '/Interface/ {i=$2} /type AP/ {print i; exit}'; }

while :; do
    printf -v now '%(%s)T' -1 2>/dev/null || now=$(date +%s)  # §REVIEW-1118：內建時鐘，省掉每秒的 date。格式不支援才退回 date。
    want=normal
    mode=normal
    t=0
    if [ -f "$REQ" ]; then
        # §REVIEW-1215 R084：不修——請求檔是連結或很大時這裡會照讀（FIFO 與裝置檔過不了 -f，不會卡住）。要擋就得每秒用
        # python 以 O_NOFOLLOW 開檔並限制大小，正是 §REVIEW-1118 為了省電拿掉的成本；讀到的內容只用來比對 mode 與 t，
        # 不會寫到別處。改法要在頭盔上量閒置耗電與切換延遲才能定，沒有機器。
        # §REVIEW-1118：沒有空白的 JSON 用 bash 取 mode／t，省掉每秒的 python。對不上就當 normal，不會誤暫停家用 Wi-Fi。
        req_raw=$(<"$REQ") || req_raw=
        req_raw=${req_raw//[[:space:]]/}
        case "$req_raw" in *'"mode":"adapter-only"'*) mode=adapter-only ;; esac
        req_t=${req_raw#*'"t":'}; [ "$req_t" != "$req_raw" ] && t=${req_t%%[^0-9]*}; [ -n "$t" ] || t=0
        # §REVIEW-1118：t 在未來很遠（時鐘被回撥）時 now-t 是負的，-le 5 會成立，家用 Wi-Fi 會一直停著。
        # 容許超前 2 秒：app 在我們讀完時鐘之後才寫請求、剛好跨秒時 t 會比 now 大 1；當成不新鮮會讓暫停中的 Wi-Fi 被交還一圈再暫停。
        if [ "$mode" = adapter-only ] && [ $((t - now)) -le 2 ] && [ $((now - t)) -le 5 ]; then want=adapter-only; fi
    fi
    # §REVIEW-1118：沒在暫停、也沒有新要求時，網卡 5 秒才查一次。要暫停或已暫停則每次都查，不能拿過期 station 去動 wlan0。
    probe_rest=0
    # §REVIEW-1119：交還後 20 秒內每圈查，避免狀態檔的 wlan0 晚 5 秒才變成 connected。
    # 不能用「只要不是 connected 就每圈查」：平常沒連家用 Wi-Fi 時會把 5 秒快取整段關掉，閒置仍每 3 秒 fork iw／nmcli。
    if [ "$want" = adapter-only ] || [ "$applied" = adapter-only ] || [ "$now" -ge "$next_probe" ] || [ "$now" -lt "$reconnecting_until" ]; then
    ap="$(ap_iface)"
    station=false
    if [ -n "$ap" ] && iw dev "$ap" station dump 2>/dev/null | grep -q '^Station'; then station=true; fi
    probe_rest=1; next_probe=$((now + 5))
    fi # §REVIEW-1118：沒進來就沿用上一輪 station，不重跑 iw
    [ "$station" = true ] || want=normal
    if [ "$applied" = adapter-only ] && [ $((now - since)) -ge 21600 ]; then want=normal; fi

    if [ "$want" != "$applied" ]; then
        if [ "$want" = adapter-only ]; then
            if out="$(nmcli device set wlan0 managed no 2>&1)"; then
                applied=adapter-only; since=$now; err=""; giveback_pending=0
                echo "[VIPLE-VR-NETSEL] home Wi-Fi paused (adapter only)"
            else
                err="${out:0:200}"
                echo "[VIPLE-VR-NETSEL] could not pause home Wi-Fi: $err"
            fi
        elif out="$(give_back)"; then
            applied=normal; err=""; giveback_pending=0
            next_probe=$now  # §REVIEW-1118：剛交還，下一圈就重查 wlan0，不要吃到 5 秒快取
            reconnecting_until=$((now + 20))
            echo "[VIPLE-VR-NETSEL] home Wi-Fi given back"
        else
            # §REVIEW-1205 U066#2：applied 留在 adapter-only，下一圈 want 仍不等於 applied，會再試一次。
            # 同樣的錯誤只印一次，不要每秒寫一行 journal。
            out="${out:0:200}"; [ -n "$out" ] || out="nmcli failed"
            [ "$out" = "$err" ] || echo "[VIPLE-VR-NETSEL] could not give back home Wi-Fi (retrying every second): $out"
            err="$out"
        fi
    elif [ "$want" = normal ]; then
        # §REVIEW-1205 U066#2：啟動時那一次交還沒成功，補做到成功為止
        if [ "$giveback_pending" = 1 ] && give_back >/dev/null; then
            giveback_pending=0
            next_probe=$now; reconnecting_until=$((now + 20))
            echo "[VIPLE-VR-NETSEL] home Wi-Fi given back"
        fi
        # §REVIEW-1119：暫停失敗時 applied 仍是 normal。之後要求回到 normal 進不了上面的分支，err 會一直留在狀態檔。
        # app 看到非空的 err 會當成這一次暫停失敗。已經停在 normal 就清掉。
        err=""
    fi
    if [ "$probe_rest" = 1 ]; then
    # 地點：目前連著的家用 Wi-Fi 名稱的雜湊（不存名稱本身）；暫停中沿用上一次的
    ssid="$(iw dev wlan0 link 2>/dev/null | sed -n 's/^[[:space:]]*SSID: //p')"
    [ -n "$ssid" ] && loc="$(printf '%s' "$ssid" | sha256sum | cut -c1-16)"
    # LC_ALL=C：nmcli 的狀態字會跟著語系翻譯（connected → 已連線），介面那邊是比對英文
    wl="$(LC_ALL=C nmcli -t -f DEVICE,STATE device 2>/dev/null | sed -n 's/^wlan0://p')"
    fi # §REVIEW-1118：沒進來就沿用上一輪的 loc 與 wlan0，不重跑 iw／nmcli
    # §REVIEW-1118：目錄在就不要每秒 mkdir。狀態改由 shell 組（欄位順序與 json.dumps 相同）；跳脫引號與換行，避免錯誤文字把 JSON 弄壞。
    [ -d "$DIR" ] || mkdir -p -m 0700 "$DIR"
    # §REVIEW-1119：Tab 和其他控制字元沒跳脫的話，整份 JSON 會壞，app 會當成服務沒在跑。
    e_wl=$wl; e_wl=${e_wl//\\/\\\\}; e_wl=${e_wl//\"/\\\"}; e_wl=${e_wl//[[:cntrl:]]/ }
    e_err=$err; e_err=${e_err//\\/\\\\}; e_err=${e_err//\"/\\\"}; e_err=${e_err//[[:cntrl:]]/ }
    if [ "$station" = true ]; then ap_json=true; else ap_json=false; fi
    printf -v now '%(%s)T' -1 2>/dev/null || now=$(date +%s)  # §REVIEW-1118：nmcli 之後再取時間，t 才不會把查詢耗掉的秒數算進 5 秒新鮮窗口
    # §REVIEW-1205 U066#1：這個目錄 app（沙盒內）也寫得到。暫存檔若被換成符號連結，這個沙盒外的服務會跟著連結去
    # 截斷別的檔；是連結就先拿掉（之後 mv 蓋掉的是連結本身，不會跟過去）。
    # §REVIEW-1215 R084：不修——檢查與開檔之間仍有空隙，$DIR 本身是連結也沒擋。要補齊得比照 update-hotspot.sh 每秒跑一次
    # python（dir_fd＋O_NOFOLLOW），推翻 §REVIEW-1118 的省電決定；能利用的前提是 app 本身已被攻破，寫進去的只有這一行
    # 固定格式的 JSON，同一個使用者、拿不到程式執行。要改得在頭盔上量每秒多一個 python 的耗電，沒有機器。
    [ -L "$STATUS.tmp" ] && rm -f "$STATUS.tmp"
    printf '{"t": %s, "applied": "%s", "ap_station": %s, "loc": "%s", "wlan0": "%s", "err": "%s"}\n' \
        "$now" "$applied" "$ap_json" "$loc" "$e_wl" "$e_err" > "$STATUS.tmp" && mv -f "$STATUS.tmp" "$STATUS"
    # §REVIEW-1118：沒有 VipleStream、也沒在切換時改 3 秒醒一次。t 超過 5 秒 app 會當成服務不在，所以不睡更久；暫停中仍 1 秒。
    nap=1
    { [ "$applied" = adapter-only ] || [ "$want" = adapter-only ] || pgrep -x viplestream >/dev/null 2>&1 || pgrep -x VipleStream >/dev/null 2>&1; } || nap=3
    sleep "$nap"
done
NETMODE_EOF
chmod 755 "$DEST/netmode.sh.tmp"
mv -f "$DEST/netmode.sh.tmp" "$DEST/netmode.sh"
cat > "$HOME/.config/systemd/user/viplestream-netmode.service" <<'NETMODE_EOF'
[Unit]
Description=VipleStream headset network mode helper
After=default.target

[Service]
Type=simple
ExecStart=%h/.local/share/viplestream-frame/netmode.sh
ExecStopPost=-/usr/bin/nmcli device set wlan0 managed yes
Restart=always
RestartSec=3

[Install]
WantedBy=default.target
NETMODE_EOF
systemctl --user daemon-reload 2>/dev/null || true
systemctl --user enable viplestream-netmode.service 2>/dev/null || true
systemctl --user restart viplestream-netmode.service 2>/dev/null || true
say "installed viplestream-netmode.service (lets VipleStream pause home Wi-Fi during VR; see 'Headset network during VR' in its settings)"

# Steam 用的封面圖與圖示（2.0.3 起的 bundle 才有）
ART="$(flatpak --user info --show-location "$APP_ID//$BRANCH" 2>/dev/null)/files/share/viplestream/steam"
ICON="$APP_ID"
if [ -f "$ART/icon.png" ]; then
    cp "$ART/icon.png" "$DEST/icon.png"
    ICON="$DEST/icon.png"
fi

# 和 Flatpak 匯出的 .desktop 同名：~/.local/share/applications 排在 exports 前面，選單裡的捷徑也改走啟動器
# §REVIEW-1215 SV-R084：不修——Exec 沒有依 Desktop Entry 規格加引號，HOME 含空白時桌面選單啟動會被切成多個參數。
# 這個檔同時交給 steamos-add-to-steam 建 Steam 捷徑：它怎麼解析帶引號的 Exec（exe 與啟動選項怎麼切、依名稱去重時
# 會不會改到既有捷徑）要在頭盔上實跑才知道（shortcut_query 的 norm_exe 本身已會去掉引號）；頭盔的 HOME 固定不含空白。
cat > "$DESKTOP" <<EOF
[Desktop Entry]
Name=VipleStream
Comment=Stream games, SteamVR and videos from your PC
Exec=$LAUNCHER
Icon=$ICON
StartupWMClass=viplestream
Terminal=false
Type=Application
Categories=Qt;Game;Network;RemoteAccess;
EOF

# 自我檢查：沙盒裡的 1 號行程要是 systemd（沒有 PID namespace），不是 bwrap
pid1="$(FLATPAK_BWRAP="$SHIM" flatpak run --branch=$BRANCH --arch=aarch64 --command=cat "$APP_ID" /proc/1/comm 2>/dev/null || true)"
if [ "$pid1" = bwrap ] || [ -z "$pid1" ]; then
    die "launcher check failed (sandbox PID 1 = '${pid1:-none}'); VR and video mode would stay disabled"
fi
say "launcher check OK (sandbox PID 1 = $pid1)"

# §SHORTCUT-OWN（2026-12-13）：只碰「這個安裝程式自己建立的那一個」Steam 捷徑。
# 舊版用「exe 路徑含啟動器」比對：使用者自己建的 VipleStream 捷徑（指到同一個啟動器、
# 名字不同）封面圖也會被蓋掉；而且只要有任何一筆含啟動器就跳過新增，該補的反而補不上。
# 更新時 steamos-add-to-steam 由 Steam 依名稱去重，也可能把使用者另建的「VipleStream」
# 捷徑改指向正式啟動器（12-12 開發用捷徑就是這樣被改掉）。現在第一次建立時把 appid
# 記進 $DEST/steam-shortcuts，之後只動記錄裡還在、而且 exe 仍等於啟動器的那幾筆；
# vdf 本身一律不寫。名稱已被不是我們的捷徑用走時不加、不改，只提示使用者。
STEAM_STATE="$DEST/steam-shortcuts"

SHORTCUT_PY="$(cat <<'PY'
# >>> SHORTCUT_PY >>>
import os
import struct
import sys


def parse(d, i):
    obj = {}
    while True:
        t = d[i]; i += 1
        if t == 0x08:
            return obj, i
        j = d.index(b"\0", i); key = d[i:j].decode("utf-8", "replace").lower(); i = j + 1
        if t == 0x00:
            v, i = parse(d, i)
        elif t == 0x01:
            j = d.index(b"\0", i); v = d[i:j]; i = j + 1
        elif t == 0x02:
            v = struct.unpack("<i", d[i:i + 4])[0]; i += 4
        elif t == 0x07:
            v = d[i:i + 8]; i += 8
        else:
            raise ValueError(t)
        obj[key] = v


def text(v):
    return v.decode("utf-8", "replace") if isinstance(v, bytes) else str(v)


def norm_exe(v):
    p = text(v).strip()
    if len(p) >= 2 and p[0] == '"' and p[-1] == '"':
        p = p[1:-1]
    return os.path.normpath(p)


mode, launcher, state, *vdfs = sys.argv[1:]
launcher = os.path.normpath(launcher)
live = {}
names = set()
for path in vdfs:
    try:
        root, _ = parse(open(path, "rb").read(), 0)
    except Exception:
        continue
    for e in root.get("shortcuts", {}).values():
        if not isinstance(e, dict) or not isinstance(e.get("appid"), int):
            continue
        key = (os.path.dirname(path), str(e["appid"] & 0xFFFFFFFF))
        live.setdefault(key, []).append(e)
        names.add(text(e.get("appname", b"")).strip())

# 我們建立過的：記錄檔裡還在、而且 exe 仍指向我們啟動器的那些
owned = []
try:
    with open(state, encoding="utf-8") as f:
        for line in f:
            cfg, _, appid = line.rstrip("\n").partition("\t")
            key = (cfg, appid)
            if key in live and norm_exe(live[key][0].get("exe", b"")) == launcher:
                owned.append(key)
except OSError:
    pass

# 舊版沒有記錄檔：只有名字與 exe 都剛好是我們的才收養（不修改 vdf）
if not owned:
    cands = [k for k, es in live.items() for e in es
             if norm_exe(e.get("exe", b"")) == launcher
             and text(e.get("appname", b"")).strip() == "VipleStream"]
    if len(cands) == 1:
        owned = cands

if mode == "has":
    sys.exit(0 if owned else 1)
if mode == "name":
    sys.exit(0 if "VipleStream" in names else 1)
if mode == "list":
    if owned:
        os.makedirs(os.path.dirname(state), exist_ok=True)
        with open(state, "w", encoding="utf-8") as f:
            for cfg, appid in owned:
                f.write("%s\t%s\n" % (cfg, appid))
    for cfg, appid in owned:
        print("%s\t%s" % (cfg, appid))
sys.exit(0)
# <<< SHORTCUT_PY <<<
PY
)"

# 用法：shortcut_query has|list|name。has＝我們自己的捷徑還在；name＝有任一筆叫 VipleStream
shortcut_query() {
    python3 -c "$SHORTCUT_PY" "$1" "$LAUNCHER" "$STEAM_STATE" \
        "$HOME"/.local/share/Steam/userdata/*/config/shortcuts.vdf 2>/dev/null
}

# 封面圖放進 Steam 的 grid 資料夾（<appid>.png 橫幅、p 直式、_hero、_logo）。Steam 開著時可能要重開才看得到
install_art() {
    [ -f "$ART/capsule.png" ] || return 0
    local ids="" i
    for i in $(seq 1 15); do  # steamos-add-to-steam 是請執行中的 Steam 加，寫進 shortcuts.vdf 要一點時間
        ids="$(shortcut_query list)"
        [ -n "$ids" ] && break
        sleep 1
    done
    if [ -z "$ids" ]; then
        say "the Steam shortcut is not saved yet: run this script again later to add its library artwork"
        return 0
    fi
    # §REVIEW-1119：路徑改用 Tab 分隔，HOME 含空白才不會切錯欄位。缺圖就跳過那一張，不要讓 set -e 中止整個安裝。
    while IFS=$'\t' read -r cfg appid; do
        mkdir -p "$cfg/grid"
        cp "$ART/capsule.png" "$cfg/grid/$appid.png"
        [ -f "$ART/portrait.png" ] && cp "$ART/portrait.png" "$cfg/grid/${appid}p.png"
        [ -f "$ART/hero.png" ] && cp "$ART/hero.png" "$cfg/grid/${appid}_hero.png"
        [ -f "$ART/logo.png" ] && cp "$ART/logo.png" "$cfg/grid/${appid}_logo.png"
        say "Steam library artwork set (shortcut $appid)"
    done <<< "$ids"
}

if [ "$ADD_STEAM" = 1 ]; then
    if shortcut_query has; then
        say "Steam shortcut already present (ours; other VipleStream shortcuts are left alone)"
        install_art
    elif shortcut_query name; then
        say "a Steam shortcut named VipleStream already exists but this installer did not create it; leaving it alone"
        say "remove or rename that shortcut, then run this script again if you want the installer to create its own"
    elif command -v steamos-add-to-steam >/dev/null && pgrep -x steam >/dev/null; then
        steamos-add-to-steam "$DESKTOP" && say "added VipleStream to your Steam library" && install_art
    else
        say "Steam is not running: add it later with  steamos-add-to-steam $DESKTOP  and run this script again for the artwork"
    fi
fi

say "done. Start VipleStream from your Steam library (not from 'flatpak run')."
