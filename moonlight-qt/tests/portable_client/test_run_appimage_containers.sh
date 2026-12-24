#!/usr/bin/env bash
# VipleStream — 用假的 podman 測 run_appimage_containers.sh 的流程。
#
# 不需要 podman、容器、網路或 root：假的 podman 只記下呼叫、模擬通過／失敗／
# 同時啟動／逾時。另外對容器內腳本做語法與「不在容器內就拒絕」檢查。
# 保持純 LF 換行。
set -u
export LC_ALL=C

SCRIPT_DIR=$(CDPATH= cd -P -- "$(dirname -- "$0")" && pwd) || exit 2
RUNNER=$SCRIPT_DIR/run_appimage_containers.sh
INNER=$SCRIPT_DIR/test_appimage_container.sh
if [[ ! -f "$RUNNER" || ! -f "$INNER" ]]; then
  echo "error: run_appimage_containers.sh or test_appimage_container.sh not found" >&2
  exit 2
fi

for tool in bash tar gzip sha256sum mktemp find sed awk grep sort comm timeout readlink tr od; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    echo "error: required tool not found: $tool" >&2
    exit 2
  fi
done

PASS=0
FAIL=0
ok() {
  PASS=$((PASS + 1))
  printf 'PASS %s\n' "$1"
}
bad() {
  FAIL=$((FAIL + 1))
  printf 'FAIL %s\n' "$1"
}
check() {
  c_desc=$1
  shift
  if "$@"; then ok "$c_desc"; else bad "$c_desc"; fi
}
expect_rc() {
  e_desc=$1
  e_want=$2
  e_got=$3
  if [[ "$e_want" == "$e_got" ]]; then
    ok "$e_desc (rc $e_got)"
  else
    bad "$e_desc (rc $e_got, expected $e_want)"
  fi
}
has() {
  grep -F -q -- "$2" "$1"
}

WORK=$(mktemp -d) || exit 2
cleanup() {
  rm -rf -- "$WORK" || true
}
trap cleanup EXIT

FAKE_BIN=$WORK/bin
mkdir -p "$FAKE_BIN"
cat > "$FAKE_BIN/podman" <<'EOF'
#!/usr/bin/env bash
set -u
if [[ "${1:-}" == "rm" ]]; then
  printf 'rm %s\n' "$*" >> "$FAKE_DIR/rm.log"
  exit 0
fi
if [[ "${1:-}" != "run" ]]; then
  echo "fake podman: unexpected command: $*" >&2
  exit 2
fi
printf 'run %s\n' "$*" >> "$FAKE_DIR/run.log"
image=
prev=
for a in "$@"; do
  if [[ "$a" == "sh" ]]; then
    image=$prev
    break
  fi
  prev=$a
done
if [[ -z "$image" ]]; then
  echo "fake podman: cannot find image in: $*" >&2
  exit 2
fi
safe=${image//[^A-Za-z0-9_.-]/_}
printf '%s\n' "$@" > "$FAKE_DIR/args.$safe"
case "$image" in
  *slow*) exec sleep 30 ;;
esac
if [[ -n "${FAKE_EXPECT:-}" ]]; then
  : > "$FAKE_DIR/start.$safe"
  count=0
  while [[ "$count" -lt 50 ]]; do
    n=0
    for f in "$FAKE_DIR"/start.*; do
      [[ -e "$f" ]] && n=$((n + 1))
    done
    if [[ "$n" -ge "$FAKE_EXPECT" ]]; then
      break
    fi
    sleep 0.1
    count=$((count + 1))
  done
  n=0
  for f in "$FAKE_DIR"/start.*; do
    [[ -e "$f" ]] && n=$((n + 1))
  done
  if [[ "$n" -lt "$FAKE_EXPECT" ]]; then
    echo "FAIL concurrency barrier: expected $FAKE_EXPECT, saw $n"
    echo "== result: 0 passed, 2 failed, 0 skipped"
    exit 9
  fi
fi
case "$image" in
  *fail*)
    echo "FAIL simulated package check failure"
    echo "== result: 10 passed, 1 failed, 0 skipped"
    exit 3
    ;;
  *)
    echo "== result: 12 passed, 0 failed, 0 skipped"
    exit 0
    ;;
esac
EOF
chmod 755 "$FAKE_BIN/podman"

APP_NAME=VipleStream-Client-9.9.9-linux-x64.AppImage
APP_DIR=$WORK/app
mkdir -p "$APP_DIR"
APPIMAGE=$APP_DIR/$APP_NAME
printf 'fake AppImage for runner flow tests\n' > "$APPIMAGE"
APP_RESOLVED=$(readlink -f -- "$APPIMAGE") || exit 2

run_runner() {
  rr_logdir=$1
  shift
  RR_OUT=$WORK/runner.out
  RR_ERR=$WORK/runner.err
  PATH="$FAKE_BIN:$PATH" LOG_DIR="$rr_logdir" FAKE_DIR="$FAKE_DIR" bash "$RUNNER" "$@" > "$RR_OUT" 2> "$RR_ERR"
  RR_RC=$?
}

echo "== 1. help and argument validation"
bash "$RUNNER" --help > "$WORK/help.out" 2>&1
expect_rc "--help exits 0" 0 $?
check "help mentions --timeout" has "$WORK/help.out" "--timeout"
check "help lists default ubuntu 22.04" has "$WORK/help.out" "ubuntu:22.04"
check "help lists default ubuntu 24.04" has "$WORK/help.out" "ubuntu:24.04"
check "help lists default ubuntu 26.04" has "$WORK/help.out" "ubuntu:26.04"
check "help lists default debian 12" has "$WORK/help.out" "debian:12"
check "help lists default debian 13" has "$WORK/help.out" "debian:13"
check "help lists default fedora latest" has "$WORK/help.out" "fedora:latest"
check "help lists default archlinux latest" has "$WORK/help.out" "archlinux:latest"
check "help mentions --appimage-extract" has "$WORK/help.out" "--appimage-extract"
bash "$RUNNER" > "$WORK/noarg.out" 2>&1
expect_rc "missing AppImage argument exits 2" 2 $?
bash "$RUNNER" "$WORK/does-not-exist.AppImage" fake/ok:1 > "$WORK/missing.out" 2>&1
expect_rc "missing AppImage path exits 2" 2 $?
mkdir -p "$WORK/dir-input"
bash "$RUNNER" "$WORK/dir-input" fake/ok:1 > "$WORK/dir.out" 2>&1
expect_rc "directory input exits 2" 2 $?
: > "$WORK/empty.AppImage"
bash "$RUNNER" "$WORK/empty.AppImage" fake/ok:1 > "$WORK/empty.out" 2>&1
expect_rc "empty AppImage exits 2" 2 $?
bash "$RUNNER" --timeout 0 "$APPIMAGE" fake/ok:1 > "$WORK/badtimeout.out" 2>&1
expect_rc "non-positive timeout exits 2" 2 $?
bash "$RUNNER" --timeout abc "$APPIMAGE" fake/ok:1 > "$WORK/badtimeout2.out" 2>&1
expect_rc "non-numeric timeout exits 2" 2 $?
bash "$RUNNER" --timeout "$APPIMAGE" fake/ok:1 > "$WORK/badtimeout3.out" 2>&1
expect_rc "missing timeout value exits 2" 2 $?

echo "== 2. static checks on the scripts"
bash -n "$RUNNER"
expect_rc "run_appimage_containers.sh passes bash -n" 0 $?
sh -n "$INNER"
expect_rc "test_appimage_container.sh passes sh -n" 0 $?
bash -n "$INNER"
expect_rc "test_appimage_container.sh passes bash -n" 0 $?
EXPECTED_VERSION=2.1.204 sh "$INNER" "$APPIMAGE" > "$WORK/outside.out" 2>&1
expect_rc "inner refuses to run outside a container" 2 $?
check "inner explains it is outside a container" has "$WORK/outside.out" "refusing to run outside a container"

echo "== 3. success flow with a single AppImage and two separate containers"
FAKE_DIR=$WORK/fake1
mkdir -p "$FAKE_DIR"
run_runner "$WORK/logs1" "$APPIMAGE" fake/ok1:1 fake/ok2:1
expect_rc "successful run exits 0" 0 "$RR_RC"
if [[ "$RR_RC" -ne 0 ]]; then
  sed 's/^/    | /' "$RR_OUT"
  sed 's/^/    | /' "$RR_ERR"
fi
check "table header is printed" has "$RR_OUT" "STATE"
check "ok1 row passes" bash -c 'grep -E "^PASS  +fake/ok1:1 " "$1"' _ "$RR_OUT"
check "ok2 row passes" bash -c 'grep -E "^PASS  +fake/ok2:1 " "$1"' _ "$RR_OUT"
check "logs path is printed" has "$RR_OUT" "logs: $WORK/logs1"
check "one log exists per image" test -f "$WORK/logs1/fake_ok1_1.log" -a -f "$WORK/logs1/fake_ok2_1.log"
check "each log has its own result line" has "$WORK/logs1/fake_ok1_1.log" "== result: 12 passed, 0 failed, 0 skipped"
check "two separate containers were started" test "$(grep -c '^run ' "$FAKE_DIR/run.log")" -eq 2
check "containers have different names" test "$(grep -o -- '--name viple-appimage-[0-9]*-[0-9]*' "$FAKE_DIR/run.log" | sort -u | wc -l | tr -d ' ')" -eq 2
check "input AppImage is mounted read-only at /input/client.AppImage" has "$FAKE_DIR/run.log" "-v $APP_RESOLVED:/input/client.AppImage:ro"
check "test folder is mounted read-only at /tests" has "$FAKE_DIR/run.log" "-v $SCRIPT_DIR:/tests:ro"
check "container receives the expected version" has "$FAKE_DIR/run.log" "-e EXPECTED_VERSION=2.1.204"
check "container runs the in-tree inner script" has "$FAKE_DIR/run.log" "sh /tests/test_appimage_container.sh /input/client.AppImage"
check "container uses --rm" has "$FAKE_DIR/run.log" "--rm --name"
check "first image invocation is recorded" has "$FAKE_DIR/args.fake_ok1_1" "fake/ok1:1"

echo "== 4. default image list runs all seven images concurrently"
FAKE_DIR=$WORK/fake2
mkdir -p "$FAKE_DIR"
export FAKE_EXPECT=7
run_runner "$WORK/logs2" "$APPIMAGE"
unset FAKE_EXPECT
expect_rc "default image matrix exits 0" 0 "$RR_RC"
if [[ "$RR_RC" -ne 0 ]]; then
  sed 's/^/    | /' "$RR_OUT"
fi
check "default matrix prints seven PASS rows" test "$(grep -c '^PASS ' "$RR_OUT")" -eq 7
check "default matrix starts seven containers" test "$(grep -c '^run ' "$FAKE_DIR/run.log")" -eq 7
for img in ubuntu:22.04 ubuntu:24.04 ubuntu:26.04 debian:12 debian:13 fedora:latest archlinux:latest; do
  check "default matrix includes $img" has "$FAKE_DIR/run.log" "$img sh /tests/test_appimage_container.sh"
done
check "default matrix writes one log per image" test -f "$WORK/logs2/ubuntu_22.04.log" -a -f "$WORK/logs2/ubuntu_24.04.log" -a -f "$WORK/logs2/ubuntu_26.04.log" -a -f "$WORK/logs2/debian_12.log" -a -f "$WORK/logs2/debian_13.log" -a -f "$WORK/logs2/fedora_latest.log" -a -f "$WORK/logs2/archlinux_latest.log"

echo "== 5. containers really run concurrently"
FAKE_DIR=$WORK/fake3
mkdir -p "$FAKE_DIR"
export FAKE_EXPECT=3
run_runner "$WORK/logs3" "$APPIMAGE" fake/concur1:1 fake/concur2:1 fake/concur3:1
unset FAKE_EXPECT
expect_rc "three containers pass the start barrier (run at the same time)" 0 "$RR_RC"
if [[ "$RR_RC" -ne 0 ]]; then
  sed 's/^/    | /' "$RR_OUT"
fi
check "three rows pass" test "$(grep -c '^PASS ' "$RR_OUT")" -eq 3

echo "== 6. a failing image fails the run and its FAIL lines are shown"
FAKE_DIR=$WORK/fake4
mkdir -p "$FAKE_DIR"
run_runner "$WORK/logs4" "$APPIMAGE" fake/fail:1 fake/ok:1
expect_rc "one failing image exits 1" 1 "$RR_RC"
check "failing row is marked FAIL with rc=3" bash -c 'grep -E "^FAIL  +fake/fail:1 +rc=3 " "$1"' _ "$RR_OUT"
check "failing row includes its summary" has "$RR_OUT" "10 passed, 1 failed"
check "inner FAIL line is indented under the table" bash -c 'grep -F "      FAIL simulated package check failure" "$1"' _ "$RR_OUT"
check "passing row still passes" bash -c 'grep -E "^PASS  +fake/ok:1 " "$1"' _ "$RR_OUT"

echo "== 7. per-container timeout is enforced"
FAKE_DIR=$WORK/fake5
mkdir -p "$FAKE_DIR"
start=$SECONDS
run_runner "$WORK/logs5" --timeout 1 "$APPIMAGE" fake/slow:1
elapsed=$((SECONDS - start))
expect_rc "timed-out image exits 1" 1 "$RR_RC"
check "timed-out row is marked FAIL with rc=124" bash -c 'grep -E "^FAIL  +fake/slow:1 +rc=124 " "$1"' _ "$RR_OUT"
check "timed-out row explains the timeout" has "$RR_OUT" "timed out after 1s"
check "run did not wait for the 30s sleep" test "$elapsed" -lt 15
check "timed-out container is force-removed" bash -c 'grep -F -q -- "rm -f -- viple-appimage-" "$1"' _ "$FAKE_DIR/rm.log"

echo "== 8. docker works as the container engine"
FAKE_DIR=$WORK/fake6
mkdir -p "$FAKE_DIR" "$WORK/dockerbin"
cp "$FAKE_BIN/podman" "$WORK/dockerbin/docker"
chmod 755 "$WORK/dockerbin/docker"
PATH="$FAKE_BIN:$PATH" LOG_DIR="$WORK/logs6" FAKE_DIR="$FAKE_DIR" CONTAINER_ENGINE="$WORK/dockerbin/docker" \
  bash "$RUNNER" "$APPIMAGE" fake/okdocker:1 > "$WORK/docker.out" 2> "$WORK/docker.err"
docker_rc=$?
expect_rc "CONTAINER_ENGINE pointing at docker exits 0" 0 "$docker_rc"
check "docker row passes" bash -c 'grep -E "^PASS  +fake/okdocker:1 " "$1"' _ "$WORK/docker.out"
check "docker invocation was recorded" has "$FAKE_DIR/run.log" "fake/okdocker:1"

echo "== result: $PASS passed, $FAIL failed, 0 skipped"
if [[ "$FAIL" -gt 0 ]]; then
  exit 1
fi
exit 0
