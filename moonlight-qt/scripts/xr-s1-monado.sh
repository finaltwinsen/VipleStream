#!/bin/bash
# VipleStream 2.0 §VR M3a X6 — S1：Monado（無頭）上的 XR 驗測（dev-only）
#
#   bash xr-s1-monado.sh [--app-id ID] [--duration SEC] [--stream HOST] [--app NAME]
#                        [--stream-sec SEC] [--stream-args "..."] [--out DIR] [--keep-monado]
#
# 在 Linux 驗測機（S1，docs/vr_architecture.md §7）執行，對已安裝的 VipleStream Flatpak：
#   1. 起一個無頭 Monado（null compositor 90 Hz＋模擬 HMD；已有 monado-service 在跑就沿用）。
#      XRT_COMPOSITOR_NULL／SIMULATED_ENABLE 只用在這支測試腳本，不是產品設定。
#   2. 把主機的 Monado OpenXR client（libopenxr_monado.so＋libcjson.so.1）與一份指向它的 runtime
#      JSON 放到 ~/.var/app/<app-id>/data/xr-s1/（沙箱只看得到那裡）。KDE runtime 6.11 是 glibc 2.42，
#      Monado 25 的 client 最高需要 GLIBC_2.38。
#   3. flatpak run 只在這次加上 --filesystem=xdg-run/monado_comp_ipc 與 LD_LIBRARY_PATH（不改
#      manifest 的 finish-args），跑 xr-probe --session；給了 --stream 再跑一次 xr-desktop 串流
#      （有 --xr-dump-frame 讀回），結束後對 host 送 quit。
#   4. 收集 stdout、xr-probe JSON、Monado log 到 --out，印摘要；最後停掉自己起的 Monado。
#
# 需求：monado-service（apt：monado-service）、已安裝的 VipleStream Flatpak（x86_64 dev 可用
#       build-steamframe.sh --arch x86_64 --flavor dev --bundle 產出後 flatpak install --user --bundle）。
# 不用 set -e：單一步驟失敗照樣收集證據。
set -u

APP_ID="io.github.finaltwinsen.VipleStream"
DURATION=30
STREAM_HOST=""
STREAM_APP="Desktop"
STREAM_SEC=45
STREAM_ARGS="--resolution 1920x1080 --fps 60 --bitrate 10000 --no-quic"
CLIENT_EXIT_SEC=15
KILL_RT_AFTER=0
RT_KILLED_AT=0
TEARDOWN_HANG=0
OUT=""
KEEP_MONADO=0
ARCH=$(uname -m)
BRANCH=""
PLAY_SRC=""
PLAY_SEC=30
PLAY_ARGS=""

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

結束碼：0 xr-probe 成功（與串流結果無關，串流看摘要）；1 參數錯誤；2 前置條件不足；3 xr-probe 失敗。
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

[ -n "$OUT" ] || OUT="$HOME/viplestream-xr-s1-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT" || exit 2
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
log() { echo "[xr-s1] $(date +%T) $*" | tee -a "$OUT/xr-s1.log"; }

command -v monado-service >/dev/null || { log "缺 monado-service（sudo apt install monado-service）"; exit 2; }
if [ -z "$BRANCH" ]; then
	if flatpak info --arch="$ARCH" "$APP_ID//dev" >/dev/null 2>&1; then BRANCH=dev; else BRANCH=stable; fi
fi
flatpak info --arch="$ARCH" "$APP_ID//$BRANCH" >/dev/null 2>&1 || { log "沒有安裝 $APP_ID//$BRANCH（$ARCH）"; exit 2; }

MONADO_LIB=""
for d in /usr/lib/x86_64-linux-gnu /usr/lib/aarch64-linux-gnu /usr/lib64 /usr/lib; do
	[ -f "$d/libopenxr_monado.so" ] && { MONADO_LIB="$d/libopenxr_monado.so"; break; }
done
[ -n "$MONADO_LIB" ] || { log "找不到 libopenxr_monado.so"; exit 2; }
CJSON=$(ldd "$MONADO_LIB" | awk '/libcjson/ {print $3}')

# ── 1. Monado ──
TARGET=${TARGET:-xr-desktop}
ROTATE=${ROTATE:-0}
CONTROLLERS=${CONTROLLERS:-}
case "$CONTROLLERS" in ""|simple|wmr|ml2) ;; *) echo "--controllers 只能是 simple、wmr 或 ml2" 1>&2; exit 1 ;; esac
CTRL_ENV=""
[ -n "$CONTROLLERS" ] && CTRL_ENV="SIMULATED_LEFT=$CONTROLLERS SIMULATED_RIGHT=$CONTROLLERS"
case "$TARGET" in xr-desktop|pcvr) ;; *) echo "--display-target 只能是 xr-desktop 或 pcvr" 1>&2; exit 1 ;; esac

STARTED_MONADO=0
MONADO_PGID=""
if pgrep -x monado-service >/dev/null; then
	log "沿用已在執行的 monado-service（pid $(pgrep -x monado-service | head -1)）"
else
	# 上一輪若被 SIGKILL（例：--kill-runtime-after），會留下 socket 與 pid 檔；不清掉的話下面的等待
	# 迴圈看到舊 socket 就以為起好了，client 早於新 monado 綁好 socket 而拿到 RUNTIME_UNAVAILABLE
	rm -f "$XDG_RUNTIME_DIR/monado.pid" "$XDG_RUNTIME_DIR/monado_comp_ipc"
	# monado-service 會 epoll 監看 stdin，/dev/null 會讓它起不來；給一條不會結束的 pipe
	nohup setsid bash -c "tail -f /dev/null | XRT_COMPOSITOR_NULL=1 XRT_COMPOSITOR_DEFAULT_FRAMERATE=90 SIMULATED_ENABLE=1 SIMULATED_ROTATE=$ROTATE $CTRL_ENV exec monado-service" \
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
	if ! pgrep -x monado-service >/dev/null; then
		# §REVIEW-1215 R085：起不來時把剛才那一組（bash／tail）收掉，原本 tail -f 會一直留著
		# §REVIEW-1215 R085：不修——沒有加 INT／TERM 的 trap。串流中先停 Monado，沙箱內的 client 會卡在拆除（見下面 3b 的
		# 說明，實測卡過 7 分鐘）；中斷時要先等 client 結束才能清，這個順序要在有 Monado 的 Linux 機器上實跑才驗得了。
		kill -- -"$MONADO_PGID" 2>/dev/null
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
FRUN=(flatpak run --arch="$ARCH" --filesystem=xdg-run/monado_comp_ipc --env=LD_LIBRARY_PATH="$STAGE" "$APP_ID//$BRANCH")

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
	APPLOG=$(sed -n 's/^Redirecting log output to //p' "$OUT/play.out" | head -1)
	if [ -n "$APPLOG" ] && [ -f "$APPLOG" ]; then
		cp -f "$APPLOG" "$OUT/play-app.log"
	else
		cp -f "$OUT/play.out" "$OUT/play-app.log"
	fi
	grep -E "VIPLE-PLAYER|\[VIPLE-XR\] (bring-up|10s|session ended|video layer|placement)|Play error" "$OUT/play-app.log" | tail -30 | tee -a "$OUT/xr-s1.log"
fi

# ── 3b. 串流（可選）──
if [ -n "$STREAM_HOST" ]; then
	rm -f "$STAGE/dump.png"
	log "stream $STREAM_HOST $STREAM_APP --display-target $TARGET（$STREAM_SEC s）"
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
	while kill -0 "$FRUN_PID" 2>/dev/null && [ "$(date +%s)" -lt "$STREAM_END" ]; do
		if [ "$KILL_RT_AFTER" -gt 0 ] && [ "$RT_KILLED_AT" -eq 0 ] && [ $STARTED_MONADO -eq 1 ] &&
			[ $(( $(date +%s) - STREAM_START )) -ge "$KILL_RT_AFTER" ]; then
			pkill -KILL -x monado-service 2>/dev/null
			RT_KILLED_AT=$(date +%s)
			log "失敗注入：串流第 ${KILL_RT_AFTER} s 對 monado-service 送 SIGKILL（$(date +%T.%3N)）"
		fi
		sleep 1
	done
	if [ "$RT_KILLED_AT" -gt 0 ]; then
		if kill -0 "$FRUN_PID" 2>/dev/null; then
			log "runtime 被殺 $(( $(date +%s) - RT_KILLED_AT )) s 後 client 仍在執行（β 應已退回平面；PCVR 應已結束）"
		else
			log "runtime 被殺後 client 自行結束"
		fi
	fi
	# §REVIEW-1215 R085：不修——主機字串直接當正規表示式（「.」會對到任意字元、含「[」時 pgrep 失敗）。這是開發用腳本，
	# 一次只跑一個 client；改成比對 /proc/<pid>/cmdline 要在 Linux 上實跑確認沙箱內行程的命令列長相。
	CLIENT_PIDS=$(pgrep -f "^viplestream stream $STREAM_HOST" || true)
	if [ -n "$CLIENT_PIDS" ]; then
		# shellcheck disable=SC2086
		kill -TERM $CLIENT_PIDS 2>/dev/null
		T_TERM=$(date +%s)
		while [ -n "$(pgrep -f "^viplestream stream $STREAM_HOST" || true)" ] && [ $(( $(date +%s) - T_TERM )) -lt "$CLIENT_EXIT_SEC" ]; do sleep 1; done
		if [ -n "$(pgrep -f "^viplestream stream $STREAM_HOST" || true)" ]; then
			log "警告：client 收到 SIGTERM 後 ${CLIENT_EXIT_SEC} s 仍未結束（teardown hang），改送 SIGKILL"
			pkill -KILL -f "^viplestream stream $STREAM_HOST" 2>/dev/null
			TEARDOWN_HANG=1
		else
			log "client 收到 SIGTERM 後 $(( $(date +%s) - T_TERM )) s 內正常結束"
		fi
	fi
	wait "$FRUN_PID" 2>/dev/null
	log "stream 結束（teardownHang=${TEARDOWN_HANG}）"
	timeout 20 "${FRUN[@]}" quit "$STREAM_HOST" > /dev/null 2>&1
	cp -f "$STAGE/dump.png" "$OUT/" 2>/dev/null && log "讀回畫面：$OUT/dump.png"
	# Flatpak 版把 log 寫到沙箱的 cache 目錄（stdout 只有一行「Redirecting log output to …」）
	APPLOG=$(sed -n 's/^Redirecting log output to //p' "$OUT/stream.out" | head -1)
	if [ -n "$APPLOG" ] && [ -f "$APPLOG" ]; then
		cp -f "$APPLOG" "$OUT/stream-app.log"
	else
		cp -f "$OUT/stream.out" "$OUT/stream-app.log"
	fi
	grep -E "\[VIPLE-XR\] (bring-up|xr-desktop|10s|session ended|no Wayland|XrRenderer|pcvr|lost|rebuild|GPU wait|runtime)|VAAPI: offscreen|VIPLE-NET10|VIPLE-VR-(SESSION|POSE|FRAME)\\]|/cancel|Connection terminated" \
		"$OUT/stream-app.log" | tail -30 | tee -a "$OUT/xr-s1.log"
fi

# ── 4. 清理 ──
if [ $STARTED_MONADO -eq 1 ] && [ $KEEP_MONADO -eq 0 ]; then
	kill -- -"$MONADO_PGID" 2>/dev/null
	log "已停止 monado-service"
fi
log "輸出：$OUT"
[ $PROBE_RC -eq 0 ] || exit 3
exit 0
