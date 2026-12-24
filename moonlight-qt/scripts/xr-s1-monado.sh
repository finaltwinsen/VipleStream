#!/bin/bash
# VipleStream 2.0 §VR M3a X6 — S1：Monado（無頭）上的 XR 驗測（dev-only）
#
#   bash xr-s1-monado.sh [--app-id ID] [--duration SEC] [--stream HOST] [--app NAME]
#                        [--stream-sec SEC] [--stream-args "..."] [--out DIR] [--keep-monado]
#                        [--monado-prefix DIR] [--fetch-monado DIR] [--renderer auto|gpu|sw]
#
# 在 Linux 驗測機（S1，docs/vr_architecture.md §7）執行，對已安裝的 VipleStream Flatpak：
#   1. 起一個無頭 Monado（null compositor 90 Hz＋模擬 HMD；已有 monado-service 在跑就沿用）。
#      XRT_COMPOSITOR_NULL／SIMULATED_ENABLE 只用在這支測試腳本，不是產品設定。
#      --fetch-monado 用 apt-get install -s 列出相依、apt-get download 下載，再 dpkg -x 解到
#      使用者資料夾（不裝進系統、不需要 root）；--monado-prefix 直接用已解開的目錄。
#   2. 把主機的 Monado OpenXR client（libopenxr_monado.so＋libcjson.so.1）與一份指向它的 runtime
#      JSON 放到 ~/.var/app/<app-id>/data/xr-s1/（沙箱只看得到那裡）。KDE runtime 6.11 是 glibc 2.42，
#      Monado 25 的 client 最高需要 GLIBC_2.38。
#   3. flatpak run 只在這次加上 --filesystem=xdg-run/monado_comp_ipc 與 LD_LIBRARY_PATH（不改
#      manifest 的 finish-args），跑 xr-probe --session；給了 --stream 再跑一次 xr-desktop 串流
#      （有 --xr-dump-frame 讀回），結束後對 host 送 quit。--renderer sw（或 auto 碰到沒有讀寫權限的
#      renderD 節點）讓 monado-service 改用 Flatpak org.freedesktop.Platform.GL.default 同分支的
#      libvulkan_lvp.so，透過自寫 ICD json 的 VK_DRIVER_FILES 載入（兩邊 Mesa 版本一致才不會在
#      xrCreateSwapchain 失敗）。分支由 flatpak info 查 KDE runtime 的基底，不寫死。
#   4. 收集 stdout、xr-probe JSON、Monado log 到 --out，印摘要；最後停掉自己起的 Monado。
#      串流 client 的 log 轉寫到 ~/.var/app/<app-id>/cache/VipleStream/VipleStream/logs/ 時，複製
#      真正的 log；啟動後在合理時間內未開始連線（例：尚未配對）就說明原因並以結束碼 4 離開。
#      結束摘要含 [VIPLE-XR-EXIT]、frame thread exit、最後 VIPLE-XR-STATE、monado ERROR 與是否
#      signal 結束。
#
# 需求：monado-service（apt：monado-service，或用 --fetch-monado／--monado-prefix）、已安裝的
#       VipleStream Flatpak（x86_64 dev 可用 build-steamframe.sh --arch x86_64 --flavor dev --bundle
#       產出後 flatpak install --user --bundle）。
# 不用 set -e：單一步驟失敗照樣收集證據。
set -u

APP_ID="io.github.finaltwinsen.VipleStream"
DURATION=30
STREAM_HOST=""
STREAM_APP="Desktop"
STREAM_SEC=45
STREAM_ARGS="--resolution 1920x1080 --fps 60 --bitrate 10000 --no-quic"
CLIENT_EXIT_SEC=15
CONNECT_START_SEC=15
KILL_RT_AFTER=0
RT_KILLED_AT=0
TEARDOWN_HANG=0
OUT=""
KEEP_MONADO=0
HOST_ARCH=$(uname -m)
ARCH="$HOST_ARCH"
BRANCH=""
MONADO_PREFIX=""
FETCH_MONADO=""
RENDERER="auto"
RENDER_MODE=""
# 測試注入用；使用者用 --renderer 選，不用環境變數當設定。
DRI_DIR="${XR_S1_TEST_DRI_DIR:-/dev/dri}"
PLAY_SRC=""
PLAY_SEC=30
PLAY_ARGS=""
TRIPLET=""
PREFIX_LDLP=""
MONADO_BIN=""
MONADO_LIB=""
CJSON=""
MONADO_SERVICE_PID_FILE=""
MONADO_SERVICE_PID=""
MONADO_PGID=""
STARTED_MONADO=0
LVP_DIR=""
LVP_ICD=""
GL_BRANCH=""
FETCH_TMP=""
STREAM_RC=""
STREAM_ABORTED=0
STREAM_LAUNCH_FAILED=0
STREAM_CONNECTED=0
CLIENT_PIDS_BEFORE=" "
CLIENT_TERM_SENT=0
CLIENT_KILL_SENT=0
PROBE_RC=0
PLAY_RC=0

cleanup_tmp()
{
	if [ -n "${FETCH_TMP:-}" ] && [ -d "$FETCH_TMP" ]; then
		rm -rf "$FETCH_TMP"
	fi
}
trap cleanup_tmp EXIT

usage()
{
	cat <<'EOF'
VipleStream S1（Monado 無頭）XR 驗測（dev-only）

用法：
  bash xr-s1-monado.sh [選項]

選項：
  --app-id ID         Flatpak app-id（預設 io.github.finaltwinsen.VipleStream）
  --duration SEC      xr-probe --session 的 frame loop 秒數（預設 30）
  --stream HOST       另外對 HOST 跑一次 --display-target xr-desktop 串流（沒給就只跑 xr-probe）
  --app NAME          串流的 app（預設 Desktop）
  --stream-sec SEC    串流秒數（預設 45）
  --stream-args "..." 串流參數（預設 "--resolution 1920x1080 --fps 60 --bitrate 10000 --no-quic"）
  --out DIR           輸出目錄（預設 ~/viplestream-xr-s1-<時間>）
  --keep-monado       結束時不停掉這支腳本起的 monado-service
  --branch BRANCH     Flatpak branch（預設：該 arch 有裝 dev 就用 dev，否則 stable）
  --arch ARCH         flatpak run 的 arch（預設本機 uname -m；兩種 arch 都裝時不寫可能挑到 qemu 的 aarch64）
  --monado-prefix DIR 用已解開的 Monado（DIR/usr/bin/monado-service 與 DIR/usr/lib/...）；不要求系統安裝
  --fetch-monado DIR  用 apt-get install -s／apt-get download／dpkg -x 解開到 DIR 再使用；DIR 已有就沿用
  --renderer MODE     auto（預設；renderD 節點沒有讀寫權限就走 sw）、gpu 或 sw
                      sw 用 Flatpak org.freedesktop.Platform.GL.default 同分支的 libvulkan_lvp.so
  --display-target T  串流的顯示目標：xr-desktop（預設，β 虛擬螢幕）或 pcvr（M4a，projection＋XR tracking）
  --rotate            模擬 HMD 持續旋轉（Monado SIMULATED_ROTATE=1；只在本腳本起 monado 時生效），用來驗 pose 會變
  --controllers TYPE  模擬左右控制器（Monado SIMULATED_LEFT／SIMULATED_RIGHT，例：simple、wmr、ml2；只在本腳本起
                      monado 時生效）。模擬控制器不會自己按鍵，按鍵用串流參數 --vr-test-input 合成（M4a R2）
  --kill-runtime-after SEC
                      失敗注入：串流開始 SEC 秒後對 monado-service 送 SIGKILL（模擬 Frame 上 SteamVR 串流中
                      當掉），記錄 client 何時自行結束或進入平面；只在本腳本起 monado 時生效
  --play SOURCE       §VR-PLAYER：跑一次影片模式（viplestream play）。SOURCE 是本機檔案（會複製到沙箱看得到的地方）
                      或網址；給了 --play 而沒給 --stream 時不跑 xr-probe
  --play-sec SEC      影片模式播幾秒（預設 30，帶 --duration）
  --play-args "..."   影片模式的其他參數（例："--vr-format flat-sbs --test-script 5:pause,7:play"）
  -h, --help          顯示這段說明

結束碼：0 xr-probe 成功（與串流結果無關，串流看摘要）；1 參數錯誤；2 前置條件不足；3 xr-probe 失敗；
        4 串流在時限內沒有開始連線（例：client 尚未跟主機配對；腳本不代為配對）。
EOF
}

while [ $# -gt 0 ]; do
	case "$1" in
		--app-id) APP_ID=${2:?}; shift 2 ;;
		--duration) DURATION=${2:?}; shift 2 ;;
		--stream) STREAM_HOST=${2:?}; shift 2 ;;
		--app) STREAM_APP=${2:?}; shift 2 ;;
		--stream-sec) STREAM_SEC=${2:?}; shift 2 ;;
		--stream-args) STREAM_ARGS=${2:?}; shift 2 ;;
		--out) OUT=${2:?}; shift 2 ;;
		--keep-monado) KEEP_MONADO=1; shift ;;
		--arch) ARCH=${2:?}; shift 2 ;;
		--kill-runtime-after) KILL_RT_AFTER=${2:?}; shift 2 ;;
		--branch) BRANCH=${2:?}; shift 2 ;;
		--monado-prefix) MONADO_PREFIX=${2:?}; shift 2 ;;
		--fetch-monado) FETCH_MONADO=${2:?}; shift 2 ;;
		--renderer) RENDERER=${2:?}; shift 2 ;;
		--display-target) TARGET=${2:?}; shift 2 ;;
		--rotate) ROTATE=1; shift ;;
		--controllers) CONTROLLERS=${2:?}; shift 2 ;;
		--play) PLAY_SRC=${2:?}; shift 2 ;;
		--play-sec) PLAY_SEC=${2:?}; shift 2 ;;
		--play-args) PLAY_ARGS=${2:?}; shift 2 ;;
		-h|--help) usage; exit 0 ;;
		*) echo "未知參數：$1（--help 看用法）" 1>&2; exit 1 ;;
	esac
done

case "$RENDERER" in
	auto|gpu|sw) ;;
	*) echo "--renderer 只能是 auto、gpu 或 sw" 1>&2; exit 1 ;;
esac
if [ -n "$MONADO_PREFIX" ] && [ -n "$FETCH_MONADO" ] && [ "$MONADO_PREFIX" != "$FETCH_MONADO" ]; then
	echo "--monado-prefix 與 --fetch-monado 指向不同目錄：$MONADO_PREFIX / $FETCH_MONADO" 1>&2
	exit 1
fi

[ -n "$OUT" ] || OUT="$HOME/viplestream-xr-s1-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT" || exit 2
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
log() { echo "[xr-s1] $(date +%T) $*" | tee -a "$OUT/xr-s1.log"; }

case "$HOST_ARCH" in
	x86_64|amd64) TRIPLET=x86_64-linux-gnu ;;
	aarch64|arm64) TRIPLET=aarch64-linux-gnu ;;
	armv7l|armv7*) TRIPLET=arm-linux-gnueabihf ;;
	i386|i486|i586|i686) TRIPLET=i386-linux-gnu ;;
	*) TRIPLET="$HOST_ARCH-linux-gnu" ;;
esac
CLIENT_LOG_DIR="$HOME/.var/app/$APP_ID/cache/VipleStream/VipleStream/logs"

canonical_log_path()
{
	local dir="$1" raw="$2" dir_real file_real
	[ -n "$dir" ] && [ -n "$raw" ] || return 1
	case "$raw" in
		"~/"*) raw="$HOME/${raw#\~/}" ;;
		/*) ;;
		*) return 1 ;;
	esac
	[ -f "$raw" ] || return 1
	dir_real=$(realpath -e -- "$dir" 2>/dev/null) || return 1
	file_real=$(realpath -e -- "$raw" 2>/dev/null) || return 1
	[ -f "$file_real" ] || return 1
	case "$file_real" in
		"$dir_real"/*) printf '%s\n' "$file_real"; return 0 ;;
	esac
	return 1
}

copy_client_log()
{
	local out_file="$1" raw_out="$2" raw resolved
	raw=$(sed -n 's/^Redirecting log output to //p' "$raw_out" 2>/dev/null | tr -d '\r' | tail -1)
	if [ -n "$raw" ]; then
		if resolved=$(canonical_log_path "$CLIENT_LOG_DIR" "$raw"); then
			if cp -f "$resolved" "$out_file"; then
				return 0
			fi
		fi
		log "警告：Redirecting log 路徑不在 $CLIENT_LOG_DIR 底下或不是一般檔案：$raw"
	fi
	cp -f "$raw_out" "$out_file"
}

prefix_has_monado()
{
	local p="$1" d
	[ -x "$p/usr/bin/monado-service" ] || return 1
	for d in "$p/usr/lib/$TRIPLET" "$p/usr/lib" "$p/usr/lib64"; do
		[ -f "$d/libopenxr_monado.so" ] && return 0
	done
	return 1
}

fetch_monado()
{
	local dest="$1" fetch_tmp logfile pkg p existing deb count=0
	if prefix_has_monado "$dest"; then
		log "沿用以解開的 Monado：$dest"
		return 0
	fi
	mkdir -p "$dest" || { log "無法建立目錄：$dest"; return 1; }
	fetch_tmp=$(mktemp -d "${TMPDIR:-/tmp}/xr-s1-monado.XXXXXX") || { log "無法建立暫存目錄（TMPDIR=${TMPDIR:-/tmp}）"; return 1; }
	FETCH_TMP="$fetch_tmp"
	logfile="$OUT/fetch-monado.log"
	if ! LC_ALL=C apt-get install -s monado-service libopenxr1-monado > "$logfile" 2>&1; then
		log "apt-get install -s 失敗，見 $logfile"
		rm -rf "$fetch_tmp"; FETCH_TMP=""
		return 1
	fi
	local -a pkgs=()
	for pkg in monado-service libopenxr1-monado; do
		pkgs+=("$pkg")
	done
	while IFS= read -r pkg; do
		[ -n "$pkg" ] || continue
		existing=0
		for p in "${pkgs[@]}"; do
			if [ "$p" = "$pkg" ]; then existing=1; break; fi
		done
		[ "$existing" -eq 1 ] || pkgs+=("$pkg")
	done < <(awk '$1 == "Inst" { print $2 }' "$logfile")
	mkdir -p "$fetch_tmp/debs" || { log "無法建立下載暫存目錄"; rm -rf "$fetch_tmp"; FETCH_TMP=""; return 1; }
	if ! ( cd "$fetch_tmp/debs" && LC_ALL=C apt-get download "${pkgs[@]}" ) >> "$logfile" 2>&1; then
		log "apt-get download 失敗，見 $logfile"
		rm -rf "$fetch_tmp"; FETCH_TMP=""
		return 1
	fi
	for deb in "$fetch_tmp/debs"/*.deb; do
		[ -f "$deb" ] || continue
		if ! dpkg -x "$deb" "$dest" >> "$logfile" 2>&1; then
			log "dpkg -x 失敗：$deb（見 $logfile）"
			rm -rf "$fetch_tmp"; FETCH_TMP=""
			return 1
		fi
		count=$((count + 1))
	done
	rm -rf "$fetch_tmp"; FETCH_TMP=""
	if [ "$count" -eq 0 ]; then
		log "apt-get download 沒有下載任何 .deb（見 $logfile）"
		return 1
	fi
	if ! prefix_has_monado "$dest"; then
		log "解開後找不到 monado-service 或 libopenxr_monado.so（$dest）"
		return 1
	fi
	log "Monado 已解開到 $dest（$count 個套件）"
	return 0
}

resolve_renderer()
{
	local dev rw=0
	case "$RENDERER" in
		gpu)
			RENDER_MODE=gpu
			log "renderer：gpu（--renderer gpu）"
			;;
		sw)
			RENDER_MODE=sw
			log "renderer：sw（--renderer sw）"
			;;
		auto)
			for dev in "$DRI_DIR"/renderD*; do
				[ -e "$dev" ] || continue
				if [ -r "$dev" ] && [ -w "$dev" ]; then rw=1; break; fi
			done
			if [ "$rw" -eq 1 ]; then
				RENDER_MODE=gpu
				log "renderer：auto -> gpu（$DRI_DIR 有可讀寫的 renderD 節點）"
			else
				RENDER_MODE=sw
				log "renderer：auto -> sw（$DRI_DIR 沒有可讀寫的 renderD 節點）"
			fi
			;;
	esac
}

resolve_gl_branch()
{
	local ref rid branch next meta depth=0
	GL_BRANCH=""
	ref=$(flatpak info --arch="$ARCH" --show-runtime "$APP_ID//$BRANCH" 2>/dev/null | tr -d '\r' | head -1)
	if [ -z "$ref" ]; then
		ref=$(flatpak info --arch="$ARCH" --show-metadata "$APP_ID//$BRANCH" 2>/dev/null | tr -d '\r' | sed -n 's/^runtime=//p' | head -1)
	fi
	if [ -z "$ref" ]; then
		log "flatpak info 查不到 $APP_ID//$BRANCH 的 runtime（sw renderer 需要）"
		return 1
	fi
	while [ "$depth" -lt 8 ]; do
		ref=${ref#runtime/}
		rid=${ref%%/*}
		branch=${ref##*/}
		if [ "$rid" = "org.freedesktop.Platform" ]; then
			GL_BRANCH="$branch"
			return 0
		fi
		next=$(flatpak info --arch="$ARCH" --show-runtime "$rid//$branch" 2>/dev/null | tr -d '\r' | head -1)
		if [ -z "$next" ] || [ "$next" = "$ref" ] || [ "$next" = "$rid//$branch" ]; then
			meta=$(flatpak info --arch="$ARCH" --show-metadata "$rid//$branch" 2>/dev/null | tr -d '\r' || true)
			next=$(printf '%s\n' "$meta" | sed -n 's/^[[:space:]]*runtime=//p' | head -1)
		fi
		if [ -z "$next" ]; then
			log "flatpak info 查不到 $rid//$branch 的基底 runtime（sw renderer 需要）"
			return 1
		fi
		ref="$next"
		depth=$((depth + 1))
	done
	log "flatpak runtime 鏈太深，查不到 org.freedesktop.Platform 的分支（sw renderer 需要）"
	return 1
}

prepare_lvp()
{
	local gl_loc lvp_lib escaped
	resolve_gl_branch || return 1
	if ! flatpak info --arch="$ARCH" "org.freedesktop.Platform.GL.default//$GL_BRANCH" >/dev/null 2>&1; then
		log "缺少 Flatpak runtime org.freedesktop.Platform.GL.default//$GL_BRANCH（sw renderer 需要）"
		return 1
	fi
	gl_loc=$(flatpak info --arch="$ARCH" --show-location "org.freedesktop.Platform.GL.default//$GL_BRANCH" 2>/dev/null | tr -d '\r' | head -1)
	if [ -z "$gl_loc" ] || [ ! -d "$gl_loc" ]; then
		for base in "$HOME/.local/share/flatpak/runtime" "/var/lib/flatpak/runtime"; do
			for candidate in "$base/org.freedesktop.Platform.GL.default/$ARCH/$GL_BRANCH/active" \
				"$base/org.freedesktop.Platform.GL.default/$ARCH/$GL_BRANCH"; do
				if [ -d "$candidate" ]; then gl_loc="$candidate"; break 2; fi
			done
		done
	fi
	if [ -z "$gl_loc" ] || [ ! -d "$gl_loc" ]; then
		log "flatpak info --show-location 沒有可用路徑：org.freedesktop.Platform.GL.default//$GL_BRANCH"
		return 1
	fi
	lvp_lib=$(find -L "$gl_loc" -type f -name libvulkan_lvp.so -print -quit 2>/dev/null)
	if [ -z "$lvp_lib" ]; then
		log "在 $gl_loc 找不到 libvulkan_lvp.so（org.freedesktop.Platform.GL.default//$GL_BRANCH）"
		return 1
	fi
	LVP_DIR=$(dirname "$lvp_lib")
	LVP_ICD="$OUT/lvp_icd.json"
	escaped=$(printf '%s' "$lvp_lib" | sed 's/\\/\\\\/g; s/"/\\"/g')
	if ! printf '{\n  "file_format_version": "1.0.0",\n  "ICD": {\n    "library_path": "%s",\n    "api_version": "1.3.0"\n  }\n}\n' "$escaped" > "$LVP_ICD"; then
		log "無法寫入 ICD json：$LVP_ICD"
		return 1
	fi
	log "sw renderer：monado-service 使用 $lvp_lib（VK_DRIVER_FILES=$LVP_ICD）"
	return 0
}

stream_first_event()
{
	grep -m1 -E '^(Loading app list\.\.\.|Session created for |Stream failed:|Stream error:|Play error:|Error: |Another app \()' "$OUT/stream.out" 2>/dev/null || true
}

client_pids_pattern()
{
	pgrep -f "^viplestream stream $STREAM_HOST" 2>/dev/null || true
}

own_client_pids()
{
	local p out=""
	while IFS= read -r p; do
		[ -n "$p" ] || continue
		case "$CLIENT_PIDS_BEFORE" in
			*" $p "*) ;;
			*) out="$out $p" ;;
		esac
	done < <(client_pids_pattern)
	printf '%s\n' "${out# }"
}

signal_client_pids()
{
	local sig="$1" p
	while IFS= read -r p; do
		[ -n "$p" ] || continue
		kill -"$sig" "$p" 2>/dev/null
	done <<< "$(own_client_pids)"
	if [ "$sig" = "TERM" ]; then
		CLIENT_TERM_SENT=1
	elif [ "$sig" = "KILL" ]; then
		CLIENT_KILL_SENT=1
	fi
}

# ── 0. 取得 Monado（系統安裝／--fetch-monado／--monado-prefix）──
if [ -n "$FETCH_MONADO" ]; then
	fetch_monado "$FETCH_MONADO" || exit 2
	[ -n "$MONADO_PREFIX" ] || MONADO_PREFIX="$FETCH_MONADO"
fi

if [ -n "$MONADO_PREFIX" ]; then
	PREFIX=${MONADO_PREFIX%/}
	[ -n "$PREFIX" ] || PREFIX=/
	if [ -x "$PREFIX/usr/bin/monado-service" ]; then
		MONADO_BIN="$PREFIX/usr/bin/monado-service"
	elif [ -x "$PREFIX/bin/monado-service" ]; then
		MONADO_BIN="$PREFIX/bin/monado-service"
	elif [ -x "$PREFIX/monado-service" ]; then
		MONADO_BIN="$PREFIX/monado-service"
	fi
	[ -n "$MONADO_BIN" ] || { log "找不到可執行的 monado-service（--monado-prefix $MONADO_PREFIX）"; exit 2; }
	PREFIX_LDLP="$PREFIX/usr/lib/$TRIPLET:$PREFIX/usr/lib/$TRIPLET/blas:$PREFIX/usr/lib/$TRIPLET/lapack:$PREFIX/usr/lib"
	for d in "$PREFIX/usr/lib/$TRIPLET" "$PREFIX/usr/lib" "$PREFIX/usr/lib64"; do
		[ -f "$d/libopenxr_monado.so" ] && { MONADO_LIB="$d/libopenxr_monado.so"; break; }
	done
	if [ -z "$MONADO_LIB" ]; then
		for d in "$PREFIX"/usr/lib/*; do
			[ -f "$d/libopenxr_monado.so" ] && { MONADO_LIB="$d/libopenxr_monado.so"; break; }
		done
	fi
	[ -n "$MONADO_LIB" ] || { log "在 $MONADO_PREFIX 找不到 libopenxr_monado.so"; exit 2; }
	for d in "$PREFIX/usr/lib/$TRIPLET" "$PREFIX/usr/lib" "$PREFIX/usr/lib64"; do
		[ -f "$d/libcjson.so.1" ] && { CJSON="$d/libcjson.so.1"; break; }
		for f in "$d"/libcjson.so.1.*; do
			[ -f "$f" ] && { CJSON="$f"; break; }
		done
		[ -n "$CJSON" ] && break
	done
	if [ -z "$CJSON" ]; then
		CJSON=$(LD_LIBRARY_PATH="$PREFIX_LDLP" ldd "$MONADO_LIB" 2>/dev/null | awk '/libcjson/ {print $3}')
	fi
else
	command -v monado-service >/dev/null || { log "缺 monado-service（sudo apt install monado-service，或用 --fetch-monado DIR／--monado-prefix DIR）"; exit 2; }
	MONADO_BIN=$(command -v monado-service)
	SERVICE_DIR=$(dirname "$MONADO_BIN")
	MONADO_LIB=""
	for d in "$SERVICE_DIR/../lib/$TRIPLET" "$SERVICE_DIR/../lib" /usr/lib/x86_64-linux-gnu /usr/lib/aarch64-linux-gnu /usr/lib64 /usr/lib; do
		[ -f "$d/libopenxr_monado.so" ] && { MONADO_LIB="$d/libopenxr_monado.so"; break; }
	done
	[ -n "$MONADO_LIB" ] || { log "找不到 libopenxr_monado.so"; exit 2; }
	CJSON=$(ldd "$MONADO_LIB" 2>/dev/null | awk '/libcjson/ {print $3}')
fi

if [ -z "$BRANCH" ]; then
	if flatpak info --arch="$ARCH" "$APP_ID//dev" >/dev/null 2>&1; then BRANCH=dev; else BRANCH=stable; fi
fi
flatpak info --arch="$ARCH" "$APP_ID//$BRANCH" >/dev/null 2>&1 || { log "沒有安裝 $APP_ID//$BRANCH（$ARCH）"; exit 2; }

# ── 1. Monado ──
TARGET=${TARGET:-xr-desktop}
ROTATE=${ROTATE:-0}
CONTROLLERS=${CONTROLLERS:-}
case "$CONTROLLERS" in ""|simple|wmr|ml2) ;; *) echo "--controllers 只能是 simple、wmr 或 ml2" 1>&2; exit 1 ;; esac
case "$TARGET" in xr-desktop|pcvr) ;; *) echo "--display-target 只能是 xr-desktop 或 pcvr" 1>&2; exit 1 ;; esac

resolve_renderer
if [ "$RENDER_MODE" = "sw" ]; then
	prepare_lvp || exit 2
fi

SERVICE_LDLP=""
[ -n "$PREFIX_LDLP" ] && SERVICE_LDLP="$PREFIX_LDLP"
if [ "$RENDER_MODE" = "sw" ]; then
	if [ -n "$SERVICE_LDLP" ]; then SERVICE_LDLP="$SERVICE_LDLP:$LVP_DIR"; else SERVICE_LDLP="$LVP_DIR"; fi
fi
if [ -n "$SERVICE_LDLP" ] && [ -n "${LD_LIBRARY_PATH:-}" ]; then
	SERVICE_LDLP="$SERVICE_LDLP:$LD_LIBRARY_PATH"
fi

MONADO_PGID=""
if pgrep -x monado-service >/dev/null; then
	log "沿用已在執行的 monado-service（pid $(pgrep -x monado-service | head -1)）"
else
	MONADO_SERVICE_PID_FILE="$OUT/monado-service.pid"
	# 上一輪若被 SIGKILL（例：--kill-runtime-after），會留下 socket 與 pid 檔；不清掉的話下面的等待
	# 迴圈看到舊 socket 就以為起好了，client 早於新 monado 綁好 socket 而拿到 RUNTIME_UNAVAILABLE
	rm -f "$XDG_RUNTIME_DIR/monado.pid" "$XDG_RUNTIME_DIR/monado_comp_ipc" "$MONADO_SERVICE_PID_FILE"
	# monado-service 會 epoll 監看 stdin，/dev/null 會讓它起不來；給一條不會結束的 pipe
	MONADO_ENV=("XRT_COMPOSITOR_NULL=1" "XRT_COMPOSITOR_DEFAULT_FRAMERATE=90" "SIMULATED_ENABLE=1" "SIMULATED_ROTATE=$ROTATE")
	if [ -n "$CONTROLLERS" ]; then
		MONADO_ENV+=("SIMULATED_LEFT=$CONTROLLERS" "SIMULATED_RIGHT=$CONTROLLERS")
	fi
	if [ -n "$SERVICE_LDLP" ]; then
		MONADO_ENV+=("LD_LIBRARY_PATH=$SERVICE_LDLP")
	fi
	if [ "$RENDER_MODE" = "sw" ]; then
		MONADO_ENV+=("VK_DRIVER_FILES=$LVP_ICD")
	fi
	nohup setsid bash -c 'tail -f /dev/null | { echo "$BASHPID" > "$1"; shift; exec env "$@"; }' _ \
		"$MONADO_SERVICE_PID_FILE" "${MONADO_ENV[@]}" "$MONADO_BIN" \
		> "$OUT/monado.log" 2>&1 < /dev/null &
	# 非互動腳本的背景工作不是行程群組 leader，setsid 會直接 exec：$! 即新 session 的 leader，
	# 也就是這組 bash／tail／monado-service 的行程群組 id（清理時只停這一組）
	MONADO_PGID=$!
	disown
	for _ in $(seq 1 30); do
		[ -S "$XDG_RUNTIME_DIR/monado_comp_ipc" ] && pgrep -x monado-service >/dev/null &&
			grep -q "The Monado service has started" "$OUT/monado.log" 2>/dev/null && break
		sleep 0.5
	done
	if [ -s "$MONADO_SERVICE_PID_FILE" ]; then
		read -r MONADO_SERVICE_PID < "$MONADO_SERVICE_PID_FILE" || true
		case "$MONADO_SERVICE_PID" in
			''|*[!0-9]*) MONADO_SERVICE_PID="" ;;
		esac
	fi
	if ! pgrep -x monado-service >/dev/null; then
		# §REVIEW-1215 R085：起不來時把剛才那一組（bash／tail）收掉，原本 tail -f 會一直留著
		# §REVIEW-1215 R085：不修——沒有加 INT／TERM 的 trap。串流中先停 Monado，沙箱內的 client 會卡在拆除（見下面 3b 的
		# 說明，實測卡過 7 分鐘）；中斷時要先等 client 結束才能清，這個順序要在有 Monado 的 Linux 機器上實跑才驗得了。
		kill -- -"$MONADO_PGID" 2>/dev/null
		kill "$MONADO_PGID" 2>/dev/null
		[ -n "$MONADO_SERVICE_PID" ] && kill "$MONADO_SERVICE_PID" 2>/dev/null
		rm -f "$MONADO_SERVICE_PID_FILE"
		log "monado-service 起不來，見 $OUT/monado.log"; exit 2
	fi
	STARTED_MONADO=1
	log "monado-service 已啟動（null compositor＋模擬 HMD）"
fi

# ── 2. 沙箱內可見的 runtime ──
STAGE="$HOME/.var/app/$APP_ID/data/xr-s1"
mkdir -p "$STAGE"
cp -f "$MONADO_LIB" "$STAGE/"
[ -n "$CJSON" ] && cp -fL "$CJSON" "$STAGE/libcjson.so.1"
cat > "$STAGE/openxr_monado_s1.json" <<EOF
{ "file_format_version": "1.0.0", "runtime": { "name": "Monado (S1)", "library_path": "$STAGE/libopenxr_monado.so" } }
EOF
FRUN=(flatpak run --arch="$ARCH" --filesystem=xdg-run/monado_comp_ipc "--env=LD_LIBRARY_PATH=$STAGE" "$APP_ID//$BRANCH")

# ── 3a. xr-probe --session ──
PROBE_RC=0
if [ -z "$PLAY_SRC" ] || [ -n "$STREAM_HOST" ]; then
	log "xr-probe --session --duration $DURATION"
	timeout $((DURATION + 60)) "${FRUN[@]}" xr-probe --session --duration "$DURATION" \
		--xr-runtime-json "$STAGE/openxr_monado_s1.json" --json "$STAGE/xrprobe.json" > "$OUT/xr-probe.out" 2>&1
	PROBE_RC=$?
	cp -f "$STAGE/xrprobe.json" "$OUT/" 2>/dev/null
	log "xr-probe rc=$PROBE_RC"
	grep -E "session|FOCUSED|frames|miss|refresh|vulkan" "$OUT/xr-probe.out" | grep -v "^ext:" | tail -12 | tee -a "$OUT/xr-s1.log"
fi

# ── 3c. 影片模式（可選，§VR-PLAYER）──
if [ -n "$PLAY_SRC" ]; then
	SRC="$PLAY_SRC"
	if [ -f "$SRC" ]; then
		cp -f "$SRC" "$STAGE/" && SRC="$STAGE/$(basename "$SRC")"
	fi
	rm -f "$STAGE/dump.png" "$STAGE/panel.png"
	log "play $SRC（$PLAY_SEC s）$PLAY_ARGS"
	# shellcheck disable=SC2086
	timeout -s KILL $((PLAY_SEC + 90)) "${FRUN[@]}" play "$SRC" --duration "$PLAY_SEC" \
		--xr-runtime-json "$STAGE/openxr_monado_s1.json" --xr-dump-frame "$STAGE/dump.png" --dump-panel "$STAGE/panel.png" \
		$PLAY_ARGS > "$OUT/play.out" 2>&1
	PLAY_RC=$?
	log "play rc=$PLAY_RC"
	cp -f "$STAGE/dump.png" "$OUT/play-dump.png" 2>/dev/null && log "讀回畫面：$OUT/play-dump.png"
	cp -f "$STAGE/panel.png" "$OUT/play-panel.png" 2>/dev/null && log "控制列：$OUT/play-panel.png"
	copy_client_log "$OUT/play-app.log" "$OUT/play.out"
	grep -E "VIPLE-PLAYER|\[VIPLE-XR\] (bring-up|10s|session ended|video layer|placement)|Play error" "$OUT/play-app.log" | tail -30 | tee -a "$OUT/xr-s1.log"
fi

# ── 3b. 串流（可選）──
if [ -n "$STREAM_HOST" ]; then
	rm -f "$STAGE/dump.png"
	log "stream $STREAM_HOST $STREAM_APP --display-target $TARGET（$STREAM_SEC s）"
	CLIENT_PIDS_BEFORE=" $(client_pids_pattern | tr '\n' ' ') "
	# shellcheck disable=SC2086
	# timeout 只殺得到 `flatpak run` 這個外層行程，沙箱內的 client 會繼續拆除；若腳本這時就停掉
	# Monado，client 可能卡在參照 runtime swapchain 的 GPU 工作上（2026-09-30 R4 實測卡了 7 分鐘）。
	# 所以改成：到時對沙箱內的 client 送 SIGTERM，最多等 CLIENT_EXIT_SEC 秒讓它自己結束；等不到就
	# 記 teardown hang 並 SIGKILL，之後才清 Monado。
	"${FRUN[@]}" stream "$STREAM_HOST" "$STREAM_APP" $STREAM_ARGS \
		--display-target "$TARGET" --xr-runtime-json "$STAGE/openxr_monado_s1.json" \
		--xr-dump-frame "$STAGE/dump.png" > "$OUT/stream.out" 2>&1 &
	FRUN_PID=$!
	STREAM_START=$(date +%s)
	STREAM_END=$(( STREAM_START + STREAM_SEC ))
	STREAM_ABORTED=0
	STREAM_LAUNCH_FAILED=0
	STREAM_CONNECTED=0
	STREAM_RC=""
	# 啟動後檢查：client 尚未配對等原因會停在錯誤提示；在看到開始連線（Loading app list／
	# Session created）前，見到明確錯誤就離開，否則最多等 CONNECT_START_SEC 秒。
	for _ in $(seq 1 $((CONNECT_START_SEC * 2))); do
		ev=$(stream_first_event)
		case "$ev" in
			"Loading app list..."*|"Session created for "*)
				STREAM_CONNECTED=1
				break ;;
			"Stream failed:"*|"Stream error:"*|"Play error:"*|"Error: "*|"Another app ("*)
				log "串流未開始連線：$ev"
				STREAM_ABORTED=1
				break ;;
		esac
		if ! kill -0 "$FRUN_PID" 2>/dev/null; then
			wait "$FRUN_PID" 2>/dev/null
			STREAM_RC=$?
			FRUN_PID=""
			ev=$(stream_first_event)
			case "$ev" in
				"Loading app list..."*|"Session created for "*)
					STREAM_CONNECTED=1
					break ;;
				"Stream failed:"*|"Stream error:"*|"Play error:"*|"Error: "*|"Another app ("*)
					log "串流未開始連線（client 已結束 rc=$STREAM_RC）：$ev" ;;
				*)
					log "串流未開始連線（client 已結束 rc=$STREAM_RC，未見開始連線）" ;;
			esac
			STREAM_ABORTED=1
			break
		fi
		sleep 0.5
	done
	if [ "$STREAM_ABORTED" -eq 0 ] && [ "$STREAM_CONNECTED" -eq 0 ]; then
		log "串流在 ${CONNECT_START_SEC} s 內沒有開始連線（未見 Loading app list／Session created；client 可能尚未配對、主機離線或找不到主機）；見 $OUT/stream.out"
		STREAM_ABORTED=1
	fi
	if [ "$STREAM_ABORTED" -eq 1 ]; then
		STREAM_LAUNCH_FAILED=1
		if [ -n "${FRUN_PID:-}" ] && kill -0 "$FRUN_PID" 2>/dev/null; then
			signal_client_pids TERM
			kill -TERM "$FRUN_PID" 2>/dev/null
			for _ in $(seq 1 6); do
				if ! kill -0 "$FRUN_PID" 2>/dev/null && [ -z "$(own_client_pids)" ]; then break; fi
				sleep 0.5
			done
			signal_client_pids KILL
			if kill -0 "$FRUN_PID" 2>/dev/null; then kill -KILL "$FRUN_PID" 2>/dev/null; fi
			wait "$FRUN_PID" 2>/dev/null
			STREAM_RC=$?
			FRUN_PID=""
		fi
	else
		while [ -n "${FRUN_PID:-}" ] && kill -0 "$FRUN_PID" 2>/dev/null && [ "$(date +%s)" -lt "$STREAM_END" ]; do
			if [ "$KILL_RT_AFTER" -gt 0 ] && [ "$RT_KILLED_AT" -eq 0 ] && [ $STARTED_MONADO -eq 1 ] &&
				[ $(( $(date +%s) - STREAM_START )) -ge "$KILL_RT_AFTER" ]; then
				if [ -n "$MONADO_SERVICE_PID" ]; then
					kill -KILL "$MONADO_SERVICE_PID" 2>/dev/null
				else
					kill -KILL -- -"$MONADO_PGID" 2>/dev/null
				fi
				RT_KILLED_AT=$(date +%s)
				log "失敗注入：串流第 ${KILL_RT_AFTER} s 對 monado-service 送 SIGKILL（$(date +%T.%3N)）"
			fi
			sleep 1
		done
		if [ "$RT_KILLED_AT" -gt 0 ]; then
			if [ -n "${FRUN_PID:-}" ] && kill -0 "$FRUN_PID" 2>/dev/null; then
				log "runtime 被殺 $(( $(date +%s) - RT_KILLED_AT )) s 後 client 仍在執行（β 應已退回平面；PCVR 應已結束）"
			else
				log "runtime 被殺後 client 自行結束"
			fi
		fi
		# §REVIEW-1215 R085：不修——主機字串直接當正規表示式（「.」會對到任意字元、含「[」時 pgrep 失敗）。這是開發用腳本，
		# 一次只跑一個 client；改成比對 /proc/<pid>/cmdline 要在 Linux 上實跑確認沙箱內行程的命令列長相。
		if [ -n "$(own_client_pids)" ]; then
			signal_client_pids TERM
			T_TERM=$(date +%s)
			while [ -n "$(own_client_pids)" ] && [ $(( $(date +%s) - T_TERM )) -lt "$CLIENT_EXIT_SEC" ]; do sleep 1; done
			if [ -n "$(own_client_pids)" ]; then
				log "警告：client 收到 SIGTERM 後 ${CLIENT_EXIT_SEC} s 仍未結束（teardown hang），改送 SIGKILL"
				signal_client_pids KILL
				TEARDOWN_HANG=1
			else
				log "client 收到 SIGTERM 後 $(( $(date +%s) - T_TERM )) s 內正常結束"
			fi
		fi
		if [ -n "${FRUN_PID:-}" ]; then
			if kill -0 "$FRUN_PID" 2>/dev/null; then
				for _ in $(seq 1 10); do
					kill -0 "$FRUN_PID" 2>/dev/null || break
					sleep 0.5
				done
				if kill -0 "$FRUN_PID" 2>/dev/null; then
					CLIENT_TERM_SENT=1
					kill -TERM "$FRUN_PID" 2>/dev/null
					for _ in $(seq 1 4); do
						kill -0 "$FRUN_PID" 2>/dev/null || break
						sleep 0.5
					done
					if kill -0 "$FRUN_PID" 2>/dev/null; then
						CLIENT_KILL_SENT=1
						kill -KILL "$FRUN_PID" 2>/dev/null
					fi
				fi
			fi
			wait "$FRUN_PID" 2>/dev/null
			STREAM_RC=$?
			FRUN_PID=""
		fi
		log "stream 結束（teardownHang=${TEARDOWN_HANG}）"
		timeout 20 "${FRUN[@]}" quit "$STREAM_HOST" > /dev/null 2>&1
	fi
	cp -f "$STAGE/dump.png" "$OUT/" 2>/dev/null && log "讀回畫面：$OUT/dump.png"
	copy_client_log "$OUT/stream-app.log" "$OUT/stream.out"
	grep -E "\[VIPLE-XR\] (bring-up|xr-desktop|10s|session ended|no Wayland|XrRenderer|pcvr|lost|rebuild|GPU wait|runtime)|VAAPI: offscreen|VIPLE-NET10|VIPLE-VR-(SESSION|POSE|FRAME)\]|/cancel|Connection terminated" \
		"$OUT/stream-app.log" | tail -30 | tee -a "$OUT/xr-s1.log"
fi

# ── 4. 清理 ──
if [ $STARTED_MONADO -eq 1 ] && [ $KEEP_MONADO -eq 0 ]; then
	kill -TERM -- -"$MONADO_PGID" 2>/dev/null
	kill -TERM "$MONADO_PGID" 2>/dev/null
	[ -n "$MONADO_SERVICE_PID" ] && kill -TERM "$MONADO_SERVICE_PID" 2>/dev/null
	log "已停止 monado-service"
fi
[ -n "$MONADO_SERVICE_PID_FILE" ] && rm -f "$MONADO_SERVICE_PID_FILE" 2>/dev/null

# 結束摘要
LOG_FILES=()
add_log_file()
{
	local f="$1" g i
	[ -f "$f" ] || return 0
	for ((i = 0; i < ${#LOG_FILES[@]}; i++)); do
		g=${LOG_FILES[$i]}
		if [ "$f" = "$g" ] || cmp -s "$f" "$g" 2>/dev/null; then return 0; fi
	done
	LOG_FILES+=("$f")
}
add_log_file "$OUT/play-app.log"
add_log_file "$OUT/play.out"
add_log_file "$OUT/stream-app.log"
add_log_file "$OUT/stream.out"

log "摘要：[VIPLE-XR-EXIT]"
ex_status=0
if [ "${#LOG_FILES[@]}" -gt 0 ]; then
	for f in "${LOG_FILES[@]}"; do
		while IFS= read -r line; do
			log "  $line"
			ex_status=1
		done < <(grep -E '\[VIPLE-XR-EXIT\]' "$f" 2>/dev/null | tail -5)
	done
fi
[ "$ex_status" -eq 1 ] || log "  （無）"

log "摘要：[VIPLE-XR] frame thread exit"
ft_status=0
if [ "${#LOG_FILES[@]}" -gt 0 ]; then
	for f in "${LOG_FILES[@]}"; do
		while IFS= read -r line; do
			log "  $line"
			ft_status=1
		done < <(grep -E '\[VIPLE-XR\] frame thread exit' "$f" 2>/dev/null | tail -5)
	done
fi
[ "$ft_status" -eq 1 ] || log "  （無）"

last_state=""
if [ "${#LOG_FILES[@]}" -gt 0 ]; then
	for f in "${LOG_FILES[@]}"; do
		st=$(sed -n 's/.*VIPLE-XR-STATE[[:space:]]\{1,\}\([A-Za-z0-9_][A-Za-z0-9_]*\).*/\1/p' "$f" 2>/dev/null | tail -1)
		[ -n "$st" ] && last_state="$st"
	done
fi
log "摘要：VIPLE-XR-STATE 最後狀態：${last_state:-（無）}"

monado_err_count=0
if [ -f "$OUT/monado.log" ]; then
	monado_err_count=$(grep -c 'ERROR' "$OUT/monado.log" 2>/dev/null || true)
	[ -n "$monado_err_count" ] || monado_err_count=0
fi
log "摘要：monado.log ERROR 行（$monado_err_count 行）"
if [ "$monado_err_count" -gt 0 ]; then
	while IFS= read -r line; do
		log "  $line"
	done < <(grep 'ERROR' "$OUT/monado.log" 2>/dev/null | tail -10)
fi

if [ -n "$STREAM_HOST" ]; then
	if [ -z "$STREAM_RC" ]; then
		log "摘要：client 當掉=未知（沒有 client 結束碼）"
	elif [ "$STREAM_RC" -gt 128 ]; then
		STREAM_SIGNO=$((STREAM_RC - 128))
		STREAM_SIGNAME=$(kill -l "$STREAM_SIGNO" 2>/dev/null || printf '%s' "$STREAM_SIGNO")
		if [ "$STREAM_SIGNO" -eq 15 ] && [ "$CLIENT_TERM_SENT" -eq 1 ]; then
			log "摘要：client 當掉=否（腳本送 SIGTERM 收尾，signal $STREAM_SIGNAME，rc=$STREAM_RC）"
		elif [ "$STREAM_SIGNO" -eq 9 ] && [ "$CLIENT_KILL_SENT" -eq 1 ]; then
			log "摘要：client 當掉=否（腳本送 SIGKILL 收尾，signal $STREAM_SIGNAME，rc=$STREAM_RC）"
		else
			log "摘要：client 當掉=是（signal $STREAM_SIGNAME，rc=$STREAM_RC）"
		fi
	else
		log "摘要：client 當掉=否（exit $STREAM_RC）"
	fi
fi

log "輸出：$OUT"
FINAL_RC=0
[ $PROBE_RC -eq 0 ] || FINAL_RC=3
[ $STREAM_LAUNCH_FAILED -eq 1 ] && FINAL_RC=4
exit $FINAL_RC
