#!/usr/bin/env bash
# VipleStream — 在各發行版的乾淨容器裡檢查可攜 x64 client AppImage。
#
#   run_appimage_containers.sh [--timeout 秒] <AppImage> [映像 …]
#
# 不給映像就跑下面的預設清單。需要 podman（或 docker）與網路（拉映像、裝相依）。
# AppImage 以唯讀掛成 /input/client.AppImage；測試資料夾以唯讀掛成 /tests。
# 容器裡沒有 FUSE，用 --appimage-extract 解到容器自己的暫存目錄再跑 AppRun。
# 每個映像各自一個容器、同時跑、各自一份 log 與各自的逾時；最後印一張表。
# 全部通過回 0。環境變數：CONTAINER_ENGINE、LOG_DIR、CONTAINER_TIMEOUT（預設 1800 秒）。
set -u

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo_root=$(cd -- "$here/../../.." && pwd)
runner=$here/test_appimage_container.sh
version_file=$repo_root/moonlight-qt/app/version.txt

usage() {
  cat <<'EOF'
usage: run_appimage_containers.sh [--timeout SECONDS] <AppImage> [image ...]

Check a VipleStream client AppImage inside clean distribution containers,
one container per image, all running at the same time.

Options:
  --timeout SECONDS   per-container timeout (default: $CONTAINER_TIMEOUT or 1800)
  -h, --help          show this help

Environment:
  CONTAINER_ENGINE    container engine to use (podman or docker)
  LOG_DIR             directory for per-image logs (default: mktemp -d)
  CONTAINER_TIMEOUT   same as --timeout

Default images:
  ubuntu:22.04
  ubuntu:24.04
  ubuntu:26.04
  debian:12
  debian:13
  fedora:latest
  archlinux:latest

The AppImage is mounted read-only at /input/client.AppImage. Inside each
container the checks extract it with --appimage-extract (no FUSE needed) and
run --version, --help and the offscreen main interface as a non-root user.
Only the system packages needed by the checks are installed; the log records
which packages were requested and newly installed.
EOF
}

timeout_s=${CONTAINER_TIMEOUT:-1800}
appimage_arg=
images=()
while [[ $# -gt 0 ]]; do
  case "$1" in
    -h|--help)
      usage
      exit 0
      ;;
    --timeout)
      if [[ $# -lt 2 ]]; then
        echo "error: --timeout needs a number of seconds" >&2
        exit 2
      fi
      timeout_s=$2
      shift 2
      ;;
    --timeout=*)
      timeout_s=${1#--timeout=}
      shift
      ;;
    --)
      shift
      while [[ $# -gt 0 ]]; do
        if [[ -z "$appimage_arg" ]]; then
          appimage_arg=$1
        else
          images+=("$1")
        fi
        shift
      done
      break
      ;;
    -*)
      echo "error: unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
    *)
      if [[ -z "$appimage_arg" ]]; then
        appimage_arg=$1
      else
        images+=("$1")
      fi
      shift
      ;;
  esac
done

if ! [[ "$timeout_s" =~ ^[1-9][0-9]*$ ]]; then
  echo "error: timeout must be a positive integer number of seconds: $timeout_s" >&2
  exit 2
fi
if [[ -z "$appimage_arg" ]]; then
  usage >&2
  echo "error: an AppImage file is required" >&2
  exit 2
fi

for tool in timeout mktemp readlink; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    echo "error: required tool not found: $tool" >&2
    exit 2
  fi
done
if [[ ! -f "$runner" ]]; then
  echo "error: container test script not found: $runner" >&2
  exit 2
fi

if [[ ! -e "$appimage_arg" ]]; then
  echo "error: input not found: $appimage_arg" >&2
  exit 2
fi
if [[ ! -f "$appimage_arg" ]]; then
  echo "error: input is not a regular file: $appimage_arg" >&2
  exit 2
fi
if [[ ! -r "$appimage_arg" || ! -s "$appimage_arg" ]]; then
  echo "error: AppImage is not readable or is empty: $appimage_arg" >&2
  exit 2
fi
appimage_host=$(readlink -f -- "$appimage_arg") || {
  echo "error: cannot resolve AppImage path: $appimage_arg" >&2
  exit 2
}

if [[ ! -r "$version_file" ]]; then
  echo "error: version file not found: $version_file" >&2
  exit 2
fi
expected_version=$(tr -d '\r\n' < "$version_file") || {
  echo "error: cannot read version file: $version_file" >&2
  exit 2
}
if [[ -z "$expected_version" ]]; then
  echo "error: version file is empty: $version_file" >&2
  exit 2
fi
if ! [[ "$expected_version" =~ ^[0-9A-Za-z._+-]+$ ]]; then
  echo "error: version file has unexpected characters: $expected_version" >&2
  exit 2
fi

engine=${CONTAINER_ENGINE:-}
if [[ -z "$engine" ]]; then
  if command -v podman >/dev/null 2>&1; then
    engine=podman
  elif command -v docker >/dev/null 2>&1; then
    engine=docker
  else
    echo "podman or docker is required" >&2
    exit 2
  fi
fi
if ! command -v "$engine" >/dev/null 2>&1 && [[ ! -x "$engine" ]]; then
  echo "error: container engine not found or not executable: $engine" >&2
  exit 2
fi

if [[ ${#images[@]} -eq 0 ]]; then
  images=(
    ubuntu:22.04
    ubuntu:24.04
    ubuntu:26.04
    debian:12
    debian:13
    fedora:latest
    archlinux:latest
  )
fi

log_dir=${LOG_DIR:-$(mktemp -d)}
mkdir -p -- "$log_dir" || {
  echo "error: cannot create log directory: $log_dir" >&2
  exit 2
}

pids=()
log_files=()
rc_files=()
image_names=()
name_count=0

run_one() {
  ro_idx=$1
  ro_image=$2
  ro_log=$3
  ro_rcfile=$4
  ro_container="viple-appimage-$$-$ro_idx"
  set +e
  timeout -k 10 "$timeout_s" "$engine" run --rm --name "$ro_container" \
    -v "$here":/tests:ro \
    -v "$appimage_host":/input/client.AppImage:ro \
    -e EXPECTED_VERSION="$expected_version" \
    "$ro_image" sh /tests/test_appimage_container.sh /input/client.AppImage \
    > "$ro_log" 2>&1
  ro_status=$?
  if [[ "$ro_status" -eq 124 || "$ro_status" -eq 137 ]]; then
    timeout -k 5 30 "$engine" rm -f -- "$ro_container" >/dev/null 2>&1 || true
  fi
  printf '%s\n' "$ro_status" > "$ro_rcfile"
}

idx=0
for image in "${images[@]}"; do
  safe=${image//[^A-Za-z0-9_.-]/_}
  name=$safe
  if [[ "$name_count" -gt 0 ]]; then
    for existing in "${log_files[@]}"; do
      if [[ "$existing" == "$log_dir/$name.log" ]]; then
        name="$safe.$idx"
        break
      fi
    done
  fi
  name_count=$((name_count + 1))
  log_file=$log_dir/$name.log
  rc_file=$log_dir/$name.rc
  rm -f -- "$log_file" "$rc_file"
  log_files+=("$log_file")
  rc_files+=("$rc_file")
  image_names+=("$image")
  run_one "$idx" "$image" "$log_file" "$rc_file" &
  pids+=($!)
  idx=$((idx + 1))
done

for pid in "${pids[@]}"; do
  wait "$pid" || true
done

failed=0
printf '%-5s %-45s %-8s %s\n' "STATE" "IMAGE" "RC" "SUMMARY"
i=0
while [[ "$i" -lt "${#image_names[@]}" ]]; do
  image=${image_names[$i]}
  log=${log_files[$i]}
  rc_file=${rc_files[$i]}
  rc=1
  if [[ -r "$rc_file" ]]; then
    rc=$(cat -- "$rc_file" 2>/dev/null || echo 1)
  fi
  case "$rc" in
    ""|*[!0-9]*) rc=1 ;;
  esac
  summary=$(grep '^== result' "$log" 2>/dev/null | tail -n 1 || true)
  summary=${summary#== result: }
  if [[ "$rc" -eq 124 || "$rc" -eq 137 ]]; then
    summary="timed out after ${timeout_s}s"
  elif [[ -z "$summary" ]]; then
    summary="no result line in log"
  fi
  if [[ "$rc" -eq 0 ]]; then
    printf '%-5s %-45s %-8s %s\n' "PASS" "$image" "rc=$rc" "$summary"
  else
    failed=1
    printf '%-5s %-45s %-8s %s\n' "FAIL" "$image" "rc=$rc" "$summary"
    grep '^FAIL' "$log" 2>/dev/null | sed 's/^/      /' || true
  fi
  i=$((i + 1))
done
echo "logs: $log_dir"
exit "$failed"
