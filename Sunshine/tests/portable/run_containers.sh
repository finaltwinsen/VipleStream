#!/usr/bin/env bash
# VipleStream § LINUX-PORTABLE — 在各發行版的容器裡跑 test_portable_install.sh。
#
#   run_containers.sh [映像 …]
#
# 不給映像就跑下面的預設清單。需要 podman（或 docker）與網路（拉映像、裝 sudo／zstd）。
# 原始碼以唯讀掛進容器；容器用完就丟，不會動到主機。
# 每個映像印一行結果；全部通過回 0。完整輸出放在 $LOG_DIR（預設是 mktemp 的目錄）。
#
# glibc 比 2.35 舊的映像（清單裡以 reject: 開頭）只驗「install.sh 會拒絕並說明原因」。
set -u

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
sunshine_root=$(cd -- "$here/../.." && pwd)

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

images=("$@")
if [[ ${#images[@]} -eq 0 ]]; then
  images=(
    docker.io/library/ubuntu:26.04
    docker.io/library/ubuntu:24.04
    docker.io/library/ubuntu:22.04
    docker.io/library/debian:12
    docker.io/library/debian:13
    docker.io/library/fedora:latest
    docker.io/library/archlinux:latest
    docker.io/opensuse/tumbleweed:latest
    reject:docker.io/library/almalinux:9
  )
fi

log_dir=${LOG_DIR:-$(mktemp -d)}
mkdir -p "$log_dir"

# 容器裡先裝測試要用的工具，再跑測試。套件管理員看哪一個存在。
read -r -d '' inner <<'EOS' || true
set -u
export DEBIAN_FRONTEND=noninteractive
if command -v apt-get >/dev/null 2>&1; then
  apt-get update -qq >/dev/null 2>&1
  apt-get install -y -qq --no-install-recommends sudo zstd tar findutils util-linux passwd >/dev/null 2>&1
elif command -v dnf >/dev/null 2>&1; then
  dnf install -y -q sudo zstd tar findutils util-linux shadow-utils >/dev/null 2>&1
elif command -v zypper >/dev/null 2>&1; then
  zypper -n -q install sudo zstd tar findutils util-linux shadow >/dev/null 2>&1
elif command -v pacman >/dev/null 2>&1; then
  pacman -Sy --noconfirm --needed sudo zstd tar findutils util-linux >/dev/null 2>&1
fi
if [ "${EXPECT_REJECT:-0}" = 1 ]; then
  mkdir -p /srv/pkg/bin
  cp /src/packaging/linux/portable/install.sh /src/packaging/linux/portable/layout-common.sh /srv/pkg/
  printf '#!/bin/sh\nexit 0\n' > /srv/pkg/bin/viplestream-server
  chmod 755 /srv/pkg/bin/viplestream-server
  printf '1.0.0 test\n' > /srv/pkg/VERSION
  (cd /srv/pkg && sha256sum -- VERSION bin/viplestream-server install.sh layout-common.sh > MANIFEST.sha256)
  out=$(sh /srv/pkg/install.sh --system 2>&1)
  rc=$?
  printf '%s\n' "$out"
  if [ "$rc" -ne 0 ] && printf '%s\n' "$out" | grep -q '^FAIL libc: ' && [ ! -e /opt/viplestream-server ]; then
    echo "== result: rejected as expected"
    exit 0
  fi
  echo "== result: NOT rejected (rc $rc)"
  exit 1
fi
exec sh /src/tests/portable/test_portable_install.sh /src/packaging/linux/portable /src/src_assets/linux/misc/self-update-helper.sh
EOS

failed=0
for entry in "${images[@]}"; do
  expect_reject=0
  image=$entry
  if [[ "$entry" == reject:* ]]; then
    expect_reject=1
    image=${entry#reject:}
  fi
  name=${image//[^A-Za-z0-9_.-]/_}
  log=$log_dir/$name.log
  "$engine" run --rm -e EXPECT_REJECT="$expect_reject" -v "$sunshine_root":/src:ro "$image" sh -c "$inner" > "$log" 2>&1
  rc=$?
  summary=$(grep '^== result' "$log" | tail -n 1)
  if [[ $rc -eq 0 ]]; then
    printf 'PASS  %-45s %s\n' "$image" "${summary#== result: }"
  else
    failed=1
    printf 'FAIL  %-45s rc=%s %s\n' "$image" "$rc" "${summary#== result: }"
    grep '^FAIL' "$log" | sed 's/^/      /'
  fi
done
echo "logs: $log_dir"
exit "$failed"
