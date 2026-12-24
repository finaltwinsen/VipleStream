#!/bin/bash
# xr-s1-monado.sh 的單元測試：用假的 flatpak／apt-get／dpkg／monado-service 跑整支腳本。
# 用法：bash moonlight-qt/tests/xr_s1/run.sh
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
SCRIPT=$(cd "$HERE/../.." && pwd)/scripts/xr-s1-monado.sh
TRIPLET=""
case "$(uname -m)" in
	x86_64|amd64) TRIPLET=x86_64-linux-gnu ;;
	aarch64|arm64) TRIPLET=aarch64-linux-gnu ;;
	armv7l|armv7*) TRIPLET=arm-linux-gnueabihf ;;
	i386|i486|i586|i686) TRIPLET=i386-linux-gnu ;;
	*) TRIPLET="$(uname -m)-linux-gnu" ;;
esac

TMPROOT=$(mktemp -d "${TMPDIR:-/tmp}/xr-s1-test.XXXXXX") || exit 1
TESTBIN="$TMPROOT/bin"
mkdir -p "$TESTBIN"
cp -f "$HERE"/fakes/* "$TESTBIN"/ || exit 1
chmod +x "$TESTBIN"/* || exit 1
REAL_SLEEP=$(command -v sleep)
REAL_TAIL=$(command -v tail)
export SLEEP_REAL="$REAL_SLEEP" TAIL_REAL="$REAL_TAIL"
export FAKE_FAKEBIN="$TESTBIN" FAKE_TRIPLET="$TRIPLET"
PATH="$TESTBIN:$PATH"
export PATH
unset LD_LIBRARY_PATH
# 腳本輪詢用 sleep 0.5；測試裡只在等假 monado 就緒時真的睡一下，其餘立刻返回，
# 避免每個 30 次迴圈都在 MSYS 上 spawn 30 個行程。
sleep()
{
	if [ "${1:-}" = "0.5" ]; then
		if [ -n "${FAKE_MONADO_READY_FILE:-}" ] && [ ! -e "$FAKE_MONADO_READY_FILE" ]; then
			"$SLEEP_REAL" 0.02
		fi
		return 0
	fi
	"$SLEEP_REAL" "$@"
}
export -f sleep

fail()
{
	echo "  FAIL: $*" >&2
	exit 1
}

assert_eq()
{
	local got="$1" want="$2" what="${3:-value}"
	[ "$got" = "$want" ] || fail "$what: 預期 [$want]，得到 [$got]"
}

assert_contains_str()
{
	local hay="$1" needle="$2" what="${3:-字串}"
	case "$hay" in
		*"$needle"*) ;;
		*) fail "$what 缺少 [$needle]（實際：$hay）" ;;
	esac
}

assert_contains_file()
{
	[ -f "$1" ] || fail "缺少檔案 $1"
	grep -Fq -- "$2" "$1" || fail "$1 缺少 [$2]"
}

assert_line()
{
	[ -f "$1" ] || fail "缺少檔案 $1"
	grep -Fxq -- "$2" "$1" || fail "$1 缺少整行 [$2]"
}

assert_not_contains_file()
{
	[ -f "$1" ] || return 0
	if grep -Fq -- "$2" "$1"; then fail "$1 不應含 [$2]"; fi
	return 0
}

assert_cmp_file()
{
	cmp -s "$1" "$2" || fail "$1 與 $2 內容不同"
}

assert_tmp_empty()
{
	local left
	left=$(ls -A "$TMPDIR" 2>/dev/null || true)
	[ -z "$left" ] || fail "TMPDIR 還有暫存殘留：$left"
}

wait_dead()
{
	local pid="$1" i
	for i in $(seq 1 40); do
		kill -0 "$pid" 2>/dev/null || return 0
		"$REAL_SLEEP" 0.05
	done
	return 1
}

track_pid()
{
	printf '%s\n' "$1" >> "$CASE_PIDS"
}

cleanup_case_processes()
{
	local pid
	[ -n "${CASE_PIDS:-}" ] && [ -f "$CASE_PIDS" ] || return 0
	while IFS= read -r pid; do
		[ -n "$pid" ] || continue
		kill -TERM "$pid" 2>/dev/null
		kill -KILL "$pid" 2>/dev/null
	done < "$CASE_PIDS"
}

cleanup_all()
{
	rm -rf "$TMPROOT"
}
trap cleanup_all EXIT

new_case()
{
	local name="$1"
	CASE="$TMPROOT/$name"
	rm -rf "$CASE"
	mkdir -p "$CASE" || exit 1
	CASE_PIDS="$CASE/harness-pids"
	: > "$CASE_PIDS"
	trap cleanup_case_processes EXIT
	HOME="$CASE/home dir"
	mkdir -p "$HOME"
	XDG_RUNTIME_DIR="$CASE/runtime dir"
	mkdir -p "$XDG_RUNTIME_DIR"
	OUT="$CASE/out dir"
	TMPDIR="$CASE/tmp dir"
	mkdir -p "$TMPDIR"
	DRI_DIR="$CASE/dri"
	mkdir -p "$DRI_DIR"
	GL_LOC="$CASE/gl runtime"
	mkdir -p "$GL_LOC/files/lib/$TRIPLET"
	: > "$GL_LOC/files/lib/$TRIPLET/libvulkan_lvp.so"
	CALLS="$CASE/calls"
	mkdir -p "$CALLS"
	export HOME XDG_RUNTIME_DIR TMPDIR
	export XR_S1_TEST_DRI_DIR="$DRI_DIR"
	export FAKE_APP_ID="io.github.finaltwinsen.VipleStream"
	export FAKE_FLATPAK_CALLS="$CALLS/flatpak"
	export FAKE_APT_CALLS="$CALLS/apt-get"
	export FAKE_DPKG_CALLS="$CALLS/dpkg"
	export FAKE_PKILL_CALLS="$CALLS/pkill"
	export FAKE_GL_LOCATION="$GL_LOC"
	export FAKE_MONADO_PIDFILE="$OUT/monado-service.pid"
	export FAKE_MONADO_PID_OUT="$CASE/monado.pid.out"
	export FAKE_MONADO_READY_FILE="$CASE/monado.ready"
	export FAKE_KDE_BRANCH=6.11
	export FAKE_FREEDESKTOP_BRANCH=25.08
	export FAKE_GL_BRANCH=25.08
	unset FAKE_STREAM_SCENARIO FAKE_STREAM_LOG_FILE FAKE_STREAM_RC FAKE_STREAM_SLEEP \
		FAKE_APT_FAIL FAKE_DPKG_FAIL FAKE_MONADO_RECORD FAKE_MONADO_LOG_LINES \
		FAKE_OUTSIDE_LOG FAKE_PROBE_RC FAKE_QUIT_RC FAKE_PLAY_RC \
		FAKE_CLIENT_PIDS_FILE FAKE_INSTALLED_BRANCHES 2>/dev/null || true
}

make_prefix()
{
	local p="$1"
	mkdir -p "$p/usr/bin" "$p/usr/lib/$TRIPLET" || exit 1
	cp -f "$TESTBIN/monado-service" "$p/usr/bin/monado-service" || exit 1
	chmod +x "$p/usr/bin/monado-service" || exit 1
	printf 'fake monado openxr client library\n' > "$p/usr/lib/$TRIPLET/libopenxr_monado.so"
	printf 'fake cjson library\n' > "$p/usr/lib/$TRIPLET/libcjson.so.1"
}

run_s1_to()
{
	local out="$1" logfile="$2"
	shift 2
	OUT="$out"
	export FAKE_MONADO_PIDFILE="$out/monado-service.pid"
	rm -f "$FAKE_MONADO_PID_OUT" "$FAKE_MONADO_READY_FILE"
	bash "$SCRIPT" --out "$out" "$@" > "$logfile" 2>&1
}

test_help_and_args()
{
	local rc out
	bash -n "$SCRIPT" || fail "bash -n 失敗"
	out=$(bash "$SCRIPT" --help 2>&1)
	rc=$?
	assert_eq "$rc" 0 "--help 結束碼"
	assert_contains_str "$out" "--monado-prefix"
	assert_contains_str "$out" "--fetch-monado"
	assert_contains_str "$out" "--renderer"
	assert_contains_str "$out" "4 串流在時限內沒有開始連線"

	bash "$SCRIPT" --renderer bogus >/dev/null 2>&1
	rc=$?
	assert_eq "$rc" 1 "--renderer bogus"

	bash "$SCRIPT" --monado-prefix /one --fetch-monado /two >/dev/null 2>&1
	rc=$?
	assert_eq "$rc" 1 "不同 prefix/fetch"
}

test_fetch_monado_prefix_and_reuse()
{
	local p rc apt dpkg envfile pid lines
	new_case fetch
	p="$CASE/monado prefix"
	envfile="$CASE/monado.env"
	export FAKE_MONADO_RECORD="$envfile"
	run_s1_to "$OUT" "$CASE/fetch.log" --fetch-monado "$p" --renderer gpu --duration 0
	rc=$?
	assert_eq "$rc" 0 "fetch rc"
	assert_contains_file "$CASE/fetch.log" "Monado 已解開到 $p"
	apt="$CALLS/apt-get"
	dpkg="$CALLS/dpkg"
	assert_contains_file "$apt" "install -s monado-service libopenxr1-monado"
	assert_contains_file "$apt" "download monado-service libopenxr1-monado libcjson1"
	assert_contains_file "$dpkg" "-x "
	assert_contains_file "$envfile" "argv0=$p/usr/bin/monado-service"
	assert_contains_file "$envfile" "LD_LIBRARY_PATH=$p/usr/lib/$TRIPLET:$p/usr/lib/$TRIPLET/blas:$p/usr/lib/$TRIPLET/lapack:$p/usr/lib"
	assert_line "$envfile" "VK_DRIVER_FILES="
	assert_line "$envfile" "LD_LIBRARY_PATH=$p/usr/lib/$TRIPLET:$p/usr/lib/$TRIPLET/blas:$p/usr/lib/$TRIPLET/lapack:$p/usr/lib"
	assert_tmp_empty
	pid=$(cat "$FAKE_MONADO_PID_OUT")
	wait_dead "$pid" || fail "monado-service 未被停掉（pid $pid）"
	[ ! -s "$CALLS/pkill" ] || fail "不應呼叫全域 pkill"

	lines=$(wc -l < "$apt")
	run_s1_to "$OUT" "$CASE/reuse.log" --fetch-monado "$p" --renderer gpu --duration 0
	rc=$?
	assert_eq "$rc" 0 "fetch 沿用 rc"
	assert_contains_file "$CASE/reuse.log" "沿用以解開的 Monado"
	assert_eq "$(wc -l < "$apt")" "$lines" "沿用時不應再呼叫 apt-get"
	pid=$(cat "$FAKE_MONADO_PID_OUT")
	wait_dead "$pid" || fail "沿用後啟動的 monado-service 未被停掉"
}

test_legacy_installed_monado_auto_gpu()
{
	local root envfile pid rc
	new_case legacy
	root="$CASE/sysroot"
	mkdir -p "$root/usr/bin" "$root/usr/lib/$TRIPLET"
	cp -f "$TESTBIN/monado-service" "$root/usr/bin/monado-service"
	chmod +x "$root/usr/bin/monado-service"
	printf 'fake monado openxr client library\n' > "$root/usr/lib/$TRIPLET/libopenxr_monado.so"
	export PATH="$root/usr/bin:$PATH"
	: > "$DRI_DIR/renderD128"
	chmod 644 "$DRI_DIR/renderD128"
	envfile="$CASE/monado.env"
	export FAKE_MONADO_RECORD="$envfile"
	run_s1_to "$OUT" "$CASE/run.log" --renderer auto --duration 0
	rc=$?
	assert_eq "$rc" 0 "legacy rc"
	assert_contains_file "$CASE/run.log" "renderer：auto -> gpu"
	assert_contains_file "$envfile" "argv0=$root/usr/bin/monado-service"
	assert_line "$envfile" "VK_DRIVER_FILES="
	assert_line "$envfile" "LD_LIBRARY_PATH="
	[ ! -e "$CALLS/apt-get" ] || fail "已安裝 monado-service 時不應呼叫 apt-get"
	assert_not_contains_file "$CALLS/flatpak" "GL.default"
	pid=$(cat "$FAKE_MONADO_PID_OUT")
	wait_dead "$pid" || fail "legacy monado-service 未被停掉"
}

test_renderer_auto_sw_and_branch()
{
	local p envfile icd rc
	new_case autosw
	p="$CASE/monado prefix"
	make_prefix "$p"
	export FAKE_KDE_BRANCH=7.7
	export FAKE_FREEDESKTOP_BRANCH=24.08
	export FAKE_GL_BRANCH=24.08
	envfile="$CASE/monado.env"
	export FAKE_MONADO_RECORD="$envfile"
	run_s1_to "$OUT" "$CASE/run.log" --monado-prefix "$p" --duration 0
	rc=$?
	assert_eq "$rc" 0 "auto sw rc"
	assert_contains_file "$CASE/run.log" "renderer：auto -> sw"
	assert_contains_file "$CASE/run.log" "sw renderer：monado-service 使用 $GL_LOC/files/lib/$TRIPLET/libvulkan_lvp.so"
	assert_contains_file "$CALLS/flatpak" "--show-runtime $FAKE_APP_ID//dev"
	assert_contains_file "$CALLS/flatpak" "--show-extensions org.kde.Platform//7.7"
	assert_contains_file "$CALLS/flatpak" "org.freedesktop.Platform.GL.default//24.08"
	icd="$OUT/lvp_icd.json"
	assert_contains_file "$icd" "\"library_path\": \"$GL_LOC/files/lib/$TRIPLET/libvulkan_lvp.so\""
	assert_line "$envfile" "VK_DRIVER_FILES=$icd"
	assert_contains_file "$envfile" "LD_LIBRARY_PATH=$p/usr/lib/$TRIPLET:$p/usr/lib/$TRIPLET/blas:$p/usr/lib/$TRIPLET/lapack:$p/usr/lib:$GL_LOC/files/lib/$TRIPLET"
	assert_contains_file "$envfile" "SIMULATED_ROTATE=0"
}

test_auto_renderer_dri_permissions()
{
	local p envfile rc
	new_case autodri
	p="$CASE/monado prefix"
	make_prefix "$p"
	envfile="$CASE/monado.env"
	export FAKE_MONADO_RECORD="$envfile"
	: > "$DRI_DIR/renderD128"
	chmod 644 "$DRI_DIR/renderD128"
	run_s1_to "$OUT" "$CASE/rw.log" --monado-prefix "$p" --renderer auto --duration 0
	rc=$?
	assert_eq "$rc" 0 "auto rw rc"
	assert_contains_file "$CASE/rw.log" "renderer：auto -> gpu"
	assert_line "$envfile" "VK_DRIVER_FILES="
	assert_not_contains_file "$CALLS/flatpak" "GL.default"

	chmod 444 "$DRI_DIR/renderD128"
	local out2="$CASE/out ro"
	run_s1_to "$out2" "$CASE/ro.log" --monado-prefix "$p" --renderer auto --duration 0
	rc=$?
	assert_eq "$rc" 0 "auto ro rc"
	assert_contains_file "$CASE/ro.log" "renderer：auto -> sw"
	assert_line "$envfile" "VK_DRIVER_FILES=$out2/lvp_icd.json"
	assert_contains_file "$out2/lvp_icd.json" "$GL_LOC/files/lib/$TRIPLET/libvulkan_lvp.so"
}

test_explicit_renderer_gpu_and_sw()
{
	local p envfile rc out_sw
	new_case explicit
	p="$CASE/monado prefix"
	make_prefix "$p"
	envfile="$CASE/monado.env"
	export FAKE_MONADO_RECORD="$envfile"
	export FAKE_KDE_BRANCH=9.9
	export FAKE_FREEDESKTOP_BRANCH=42.7
	export FAKE_GL_BRANCH=42.7
	: > "$DRI_DIR/renderD128"
	chmod 644 "$DRI_DIR/renderD128"
	run_s1_to "$OUT" "$CASE/gpu.log" --monado-prefix "$p" --renderer gpu --arch aarch64 --duration 0
	rc=$?
	assert_eq "$rc" 0 "explicit gpu rc"
	assert_contains_file "$CASE/gpu.log" "renderer：gpu"
	assert_line "$envfile" "VK_DRIVER_FILES="
	assert_contains_file "$CALLS/flatpak" "--arch=aarch64"
	assert_not_contains_file "$CALLS/flatpak" "GL.default"
	out_sw="$CASE/out sw"
	run_s1_to "$out_sw" "$CASE/sw.log" --monado-prefix "$p" --renderer sw --duration 0
	rc=$?
	assert_eq "$rc" 0 "explicit sw rc"
	assert_contains_file "$CASE/sw.log" "renderer：sw"
	assert_line "$envfile" "VK_DRIVER_FILES=$out_sw/lvp_icd.json"
	assert_contains_file "$CALLS/flatpak" "--show-extensions org.kde.Platform//9.9"
	assert_contains_file "$CALLS/flatpak" "org.freedesktop.Platform.GL.default//42.7"
	assert_contains_file "$out_sw/lvp_icd.json" "$GL_LOC/files/lib/$TRIPLET/libvulkan_lvp.so"
}

test_stream_log_copy_and_summary()
{
	local p rc expected logdir
	new_case stream
	p="$CASE/monado prefix"
	make_prefix "$p"
	export FAKE_MONADO_LOG_LINES="ERROR fake monado failed: boom"
	export FAKE_MONADO_RECORD="$CASE/monado.env"
	export FAKE_STREAM_SCENARIO=ok
	expected="$CASE/expected.log"
	cat > "$expected" <<'EOF'
line one startup
[VIPLE-XR] bring-up OK
[VIPLE-XR-EXIT] had=1 detached=0 wedged=0 state_at_req=FOCUSED state_end=STOPPING total_ms=1.2
[VIPLE-XR] frame thread exit: frames=10 missed=0 (0.00%) warmupMissed=0 highest=FOCUSED state=STOPPING lost=0
last line
EOF
	export FAKE_STREAM_LOG_FILE="$expected"
	run_s1_to "$OUT" "$CASE/run.log" --monado-prefix "$p" --renderer gpu --duration 0 \
		--stream fakehost --stream-sec 1 --stream-args "--no-quic"
	rc=$?
	assert_eq "$rc" 0 "stream rc"
	assert_cmp_file "$expected" "$OUT/stream-app.log"
	logdir="$HOME/.var/app/$FAKE_APP_ID/cache/VipleStream/VipleStream/logs"
	assert_contains_file "$OUT/stream.out" "Redirecting log output to $logdir/"
	assert_not_contains_file "$OUT/stream-app.log" "Redirecting log output to"
	assert_contains_file "$CASE/run.log" "[VIPLE-XR-EXIT] had=1 detached=0"
	assert_contains_file "$CASE/run.log" "[VIPLE-XR] frame thread exit: frames=10"
	assert_contains_file "$CASE/run.log" "VIPLE-XR-STATE 最後狀態：FOCUSED"
	assert_contains_file "$CASE/run.log" "monado.log ERROR 行（1 行）"
	assert_contains_file "$CASE/run.log" "ERROR fake monado failed: boom"
	assert_contains_file "$CASE/run.log" "client 當掉=否（exit 0）"
	assert_contains_file "$CALLS/flatpak" " quit fakehost"
	[ ! -s "$CALLS/pkill" ] || fail "串流不應呼叫全域 pkill"
}

test_stream_log_path_validation()
{
	local p rc out2
	new_case logreject
	p="$CASE/monado prefix"
	make_prefix "$p"
	mkdir -p "$HOME/.var/app/$FAKE_APP_ID/cache/VipleStream/VipleStream/logs"

	export FAKE_STREAM_SCENARIO=log_outside
	export FAKE_OUTSIDE_LOG="$CASE/outside secret.log"
	run_s1_to "$OUT" "$CASE/outside.log" --monado-prefix "$p" --renderer gpu --duration 0 \
		--stream fakehost --stream-sec 0
	rc=$?
	assert_eq "$rc" 0 "outside log rc"
	assert_not_contains_file "$OUT/stream-app.log" "TOP-SECRET-OUTSIDE"
	assert_contains_file "$OUT/stream-app.log" "Redirecting log output to $FAKE_OUTSIDE_LOG"
	assert_contains_file "$CASE/outside.log" "警告：Redirecting log 路徑不在"

	export FAKE_STREAM_SCENARIO=log_dir
	out2="$CASE/out dirpath"
	run_s1_to "$out2" "$CASE/dirpath.log" --monado-prefix "$p" --renderer gpu --duration 0 \
		--stream fakehost --stream-sec 0
	rc=$?
	assert_eq "$rc" 0 "dir log rc"
	assert_contains_file "$out2/stream-app.log" "Redirecting log output to"
	assert_contains_file "$CASE/dirpath.log" "警告：Redirecting log 路徑不在"

	export FAKE_STREAM_SCENARIO=log_traversal
	out2="$CASE/out traversal"
	run_s1_to "$out2" "$CASE/traversal.log" --monado-prefix "$p" --renderer gpu --duration 0 \
		--stream fakehost --stream-sec 0
	rc=$?
	assert_eq "$rc" 0 "traversal log rc"
	assert_not_contains_file "$out2/stream-app.log" "TOP-SECRET-OUTSIDE"
	assert_contains_file "$CASE/traversal.log" "警告：Redirecting log 路徑不在"
}

test_stream_unpaired_fails_fast()
{
	local p rc t0 t1
	new_case unpaired
	p="$CASE/monado prefix"
	make_prefix "$p"
	export FAKE_STREAM_SCENARIO=unpaired
	t0=$(date +%s)
	run_s1_to "$OUT" "$CASE/run.log" --monado-prefix "$p" --renderer gpu --duration 0 \
		--stream fakehost --stream-sec 30
	rc=$?
	t1=$(date +%s)
	assert_eq "$rc" 4 "unpaired 固定結束碼"
	[ $((t1 - t0)) -lt 10 ] || fail "unpaired 等了 $((t1 - t0)) 秒，應很快離開"
	assert_contains_file "$CASE/run.log" "串流未開始連線：Stream failed: Computer FakeHost has not been paired."
	assert_contains_file "$CASE/run.log" "client 當掉=否"
	assert_not_contains_file "$CALLS/flatpak" " quit fakehost"
	if grep -Eq ' run .* pair' "$CALLS/flatpak"; then fail "腳本不可自己配對"; fi
	assert_tmp_empty
}

test_stream_no_connect_timeout()
{
	local p rc t0 t1
	new_case noconnect
	p="$CASE/monado prefix"
	make_prefix "$p"
	export FAKE_STREAM_SCENARIO=no_connect
	t0=$(date +%s)
	run_s1_to "$OUT" "$CASE/run.log" --monado-prefix "$p" --renderer gpu --duration 0 \
		--stream fakehost --stream-sec 30
	rc=$?
	t1=$(date +%s)
	assert_eq "$rc" 4 "no_connect 固定結束碼"
	[ $((t1 - t0)) -lt 10 ] || fail "no_connect 等了 $((t1 - t0)) 秒，應很快離開"
	assert_contains_file "$CASE/run.log" "串流在 15 s 內沒有開始連線"
	assert_contains_file "$OUT/stream-app.log" "[VIPLE-XR] bring-up OK"
	assert_not_contains_file "$CALLS/flatpak" " quit fakehost"
}

test_stream_crash_summary()
{
	local p rc t0 t1
	new_case crash
	p="$CASE/monado prefix"
	make_prefix "$p"
	export FAKE_STREAM_SCENARIO=crash
	t0=$(date +%s)
	run_s1_to "$OUT" "$CASE/run.log" --monado-prefix "$p" --renderer gpu --duration 0 \
		--stream fakehost --stream-sec 5
	rc=$?
	t1=$(date +%s)
	assert_eq "$rc" 0 "crash 仍依 probe rc 0 結束"
	[ $((t1 - t0)) -lt 5 ] || fail "crash 情境不應等 stream-sec"
	assert_contains_file "$CASE/run.log" "client 當掉=是"
	assert_contains_file "$CASE/run.log" "rc=139"
	assert_contains_file "$CASE/run.log" "VIPLE-XR-STATE 最後狀態：FOCUSED"
}

test_kill_runtime_after_own_monado()
{
	local p rc pid
	new_case killrt
	p="$CASE/monado prefix"
	make_prefix "$p"
	export FAKE_MONADO_PID_OUT="$CASE/kill.pid"
	export FAKE_STREAM_SCENARIO=long
	export FAKE_STREAM_SLEEP=1.5
	run_s1_to "$OUT" "$CASE/run.log" --monado-prefix "$p" --renderer gpu --duration 0 \
		--stream fakehost --stream-sec 2 --kill-runtime-after 1
	rc=$?
	assert_eq "$rc" 0 "kill-runtime-after rc"
	assert_contains_file "$CASE/run.log" "失敗注入：串流第 1 s 對 monado-service 送 SIGKILL"
	pid=$(cat "$FAKE_MONADO_PID_OUT")
	wait_dead "$pid" || fail "--kill-runtime-after 應殺掉自己起的 monado-service"
	assert_not_contains_file "$CASE/run.log" "當掉=是"
}

test_fetch_failure_cleans_temp()
{
	local rc
	new_case fetchfail
	export FAKE_APT_FAIL=1
	run_s1_to "$OUT" "$CASE/aptfail.log" --fetch-monado "$CASE/bad prefix" --renderer gpu
	rc=$?
	assert_eq "$rc" 2 "apt 失敗結束碼"
	assert_contains_file "$CASE/aptfail.log" "apt-get install -s 失敗"
	assert_tmp_empty

	unset FAKE_APT_FAIL
	export FAKE_DPKG_FAIL=1
	run_s1_to "$OUT" "$CASE/dpkgfail.log" --fetch-monado "$CASE/bad prefix" --renderer gpu
	rc=$?
	assert_eq "$rc" 2 "dpkg 失敗結束碼"
	assert_contains_file "$CASE/dpkgfail.log" "dpkg -x 失敗"
	assert_tmp_empty
}

test_stops_only_own_monado()
{
	local p rc out_keep out_own out_reuse pid_keep pid_own decoy decoy_pidfile decoy_service
	new_case own
	p="$CASE/monado prefix"
	make_prefix "$p"
	export FAKE_MONADO_RECORD="$CASE/monado.env"

	out_keep="$CASE/out keep"
	export FAKE_MONADO_PID_OUT="$CASE/keep.pid"
	run_s1_to "$out_keep" "$CASE/keep.log" --monado-prefix "$p" --renderer gpu --duration 0 --keep-monado
	rc=$?
	assert_eq "$rc" 0 "keep-monado rc"
	pid_keep=$(cat "$FAKE_MONADO_PID_OUT")
	kill -0 "$pid_keep" 2>/dev/null || fail "--keep-monado 應留下 monado-service"
	track_pid "$pid_keep"
	assert_not_contains_file "$CASE/keep.log" "已停止 monado-service"
	kill -TERM "$pid_keep" 2>/dev/null
	wait_dead "$pid_keep" || fail "測試收尾無法停掉 keep monado"

	out_own="$CASE/out own"
	export FAKE_MONADO_PID_OUT="$CASE/own.pid"
	run_s1_to "$out_own" "$CASE/own.log" --monado-prefix "$p" --renderer gpu --duration 0
	rc=$?
	assert_eq "$rc" 0 "own rc"
	pid_own=$(cat "$FAKE_MONADO_PID_OUT")
	wait_dead "$pid_own" || fail "腳本起的 monado-service 應被停掉"
	assert_contains_file "$CASE/own.log" "已停止 monado-service"

	out_reuse="$CASE/out reuse"
	mkdir -p "$out_reuse"
	decoy_pidfile="$out_reuse/monado-service.pid"
	FAKE_MONADO_PID_OUT="$CASE/decoy.pid" "$TESTBIN/monado-service" >/dev/null 2>&1 &
	decoy=$!
	track_pid "$decoy"
	for _ in $(seq 1 40); do
		[ -s "$CASE/decoy.pid" ] && break
		"$REAL_SLEEP" 0.02
	done
	[ -s "$CASE/decoy.pid" ] || fail "假 monado decoy 沒起起來"
	decoy_service=$(cat "$CASE/decoy.pid")
	printf '%s\n' "$decoy_service" > "$decoy_pidfile"
	track_pid "$decoy_service"
	run_s1_to "$out_reuse" "$CASE/reuse.log" --monado-prefix "$p" --renderer gpu --duration 0
	rc=$?
	assert_eq "$rc" 0 "reuse rc"
	assert_contains_file "$CASE/reuse.log" "沿用已在執行的 monado-service"
	kill -0 "$decoy_service" 2>/dev/null || fail "不應停掉沿用的 monado-service"
	[ -s "$decoy_pidfile" ] || fail "沿用時不應刪掉既有的 pid 檔"
	assert_not_contains_file "$CASE/reuse.log" "已停止 monado-service"
	[ ! -s "$CALLS/pkill" ] || fail "不應呼叫全域 pkill"
	kill -TERM "$decoy_service" 2>/dev/null
	kill -TERM "$decoy" 2>/dev/null
	wait_dead "$decoy_service" || fail "測試收尾無法停掉 decoy"
}

PASS=0
FAIL=0
run_test()
{
	local name="$1" func="$2"
	echo "== $name"
	if ( "$func" ); then
		PASS=$((PASS + 1))
		echo "PASS $name"
	else
		FAIL=$((FAIL + 1))
		echo "FAIL $name"
	fi
}

run_test help_and_args test_help_and_args
run_test fetch_monado_prefix_and_reuse test_fetch_monado_prefix_and_reuse
run_test legacy_installed_monado_auto_gpu test_legacy_installed_monado_auto_gpu
run_test renderer_auto_sw_and_branch test_renderer_auto_sw_and_branch
run_test auto_renderer_dri_permissions test_auto_renderer_dri_permissions
run_test explicit_renderer_gpu_and_sw test_explicit_renderer_gpu_and_sw
run_test stream_log_copy_and_summary test_stream_log_copy_and_summary
run_test stream_log_path_validation test_stream_log_path_validation
run_test stream_unpaired_fails_fast test_stream_unpaired_fails_fast
run_test stream_no_connect_timeout test_stream_no_connect_timeout
run_test stream_crash_summary test_stream_crash_summary
run_test kill_runtime_after_own_monado test_kill_runtime_after_own_monado
run_test fetch_failure_cleans_temp test_fetch_failure_cleans_temp
run_test stops_only_own_monado test_stops_only_own_monado

echo "passed=$PASS failed=$FAIL"
[ "$FAIL" -eq 0 ]
