#!/usr/bin/env bash
# VipleStream § LINUX-PORTABLE §6 — 在各發行版的容器裡實際安裝薄殼 .deb。
#
#   run_deb_containers.sh [--timeout 秒] <deb 檔案或目錄> [映像 …]
#
# 目錄輸入取裡面唯一的 .deb（若有多個，只接受唯一一個 *-linux-x64-portable.deb）。
# 不給映像就跑下面的預設清單。需要 podman（或 docker）與網路（拉映像、apt 相依）。
# 原始碼以唯讀掛進容器（/src）；輸入 .deb 以唯讀掛成 /input/package.deb。
# 每個映像各自一個容器、同時跑、各自一份 log 與各自的逾時；最後印一張表。
# 全部通過回 0。環境變數：CONTAINER_ENGINE、LOG_DIR、CONTAINER_TIMEOUT（預設 1800 秒）。
set -u

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
sunshine_root=$(cd -- "$here/../.." && pwd)
runner=$here/test_portable_deb_container.sh

usage() {
  cat <<'EOF'
usage: run_deb_containers.sh [--timeout SECONDS] <deb file or directory> [image ...]

Install and verify a VipleStream portable .deb inside clean distribution
containers, one container per image, all running at the same time.

Options:
  --timeout SECONDS   per-container timeout (default: $CONTAINER_TIMEOUT or 1800)
  -h, --help          show this help

Environment:
  CONTAINER_ENGINE    container engine to use (podman or docker)
  LOG_DIR             directory for per-image logs (default: mktemp -d)
  CONTAINER_TIMEOUT   same as --timeout

Default images:
  docker.io/library/ubuntu:22.04
  docker.io/library/ubuntu:24.04
  docker.io/library/ubuntu:26.04
  docker.io/library/debian:12
EOF
}

timeout_s=${CONTAINER_TIMEOUT:-1800}
deb_arg=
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
        if [[ -z "$deb_arg" ]]; then
          deb_arg=$1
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
      if [[ -z "$deb_arg" ]]; then
        deb_arg=$1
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
if [[ -z "$deb_arg" ]]; then
  usage >&2
  echo "error: a .deb file or directory is required" >&2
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

# 解析輸入：單一 .deb，或目錄裡唯一的 .deb（優先唯一的 *-linux-x64-portable.deb）。
if [[ -e "$deb_arg" ]]; then
  if [[ -d "$deb_arg" ]]; then
    shopt -s nullglob
    all_debs=("$deb_arg"/*.deb)
    portable_debs=()
    for f in "${all_debs[@]}"; do
      case "$f" in
        *-linux-x64-portable.deb) portable_debs+=("$f") ;;
      esac
    done
    if [[ ${#portable_debs[@]} -eq 1 ]]; then
      selected_deb=${portable_debs[0]}
    elif [[ ${#all_debs[@]} -eq 1 ]]; then
      selected_deb=${all_debs[0]}
    elif [[ ${#all_debs[@]} -eq 0 ]]; then
      echo "error: no .deb files found in directory: $deb_arg" >&2
      exit 2
    else
      echo "error: directory has multiple .deb files; pass the one to test: $deb_arg" >&2
      exit 2
    fi
  elif [[ -f "$deb_arg" ]]; then
    selected_deb=$deb_arg
  else
    echo "error: input is neither a regular file nor a directory: $deb_arg" >&2
    exit 2
  fi
else
  echo "error: input not found: $deb_arg" >&2
  exit 2
fi
if [[ ! -r "$selected_deb" || ! -s "$selected_deb" ]]; then
  echo "error: .deb is not readable or is empty: $selected_deb" >&2
  exit 2
fi
deb_host=$(readlink -f -- "$selected_deb") || {
  echo "error: cannot resolve .deb path: $selected_deb" >&2
  exit 2
}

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
    docker.io/library/ubuntu:22.04
    docker.io/library/ubuntu:24.04
    docker.io/library/ubuntu:26.04
    docker.io/library/debian:12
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
  ro_container="viple-deb-$$-$ro_idx"
  set +e
  timeout -k 10 "$timeout_s" "$engine" run --rm --name "$ro_container" \
    -v "$sunshine_root":/src:ro \
    -v "$deb_host":/input/package.deb:ro \
    "$ro_image" sh /src/tests/portable/test_portable_deb_container.sh /input/package.deb \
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
