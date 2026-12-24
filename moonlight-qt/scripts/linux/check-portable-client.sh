#!/usr/bin/env bash
# VipleStream §LINUX-PORTABLE-CLIENT（2026-12-24）— 可攜 x64 client AppDir 的相依檢查。
#
# 可攜 AppImage 以 Ubuntu 22.04（glibc 2.35、libstdc++ GLIBCXX_3.4.30）為基準。
# 本腳本對 AppDir 裡每一個 ELF 檢查三件事，任一失敗就 exit 1（用法或工具問題 exit 2）：
#   1. readelf -V 的 Version needs（不是 version definitions）裡 GLIBC_x.y 最大值
#      不得超過 --max-glibc（預設 2.35），GLIBCXX_x.y.z 不得超過 --max-glibcxx
#      （預設 3.4.30）。GLIBC_PRIVATE 一律拒絕；GLIBC_ABI_DT_RELR 是 glibc 2.36
#      才有的版本，預設也拒絕。
#   2. readelf -d 的 NEEDED：每個 soname 要嘛在 AppDir 裡（以檔名或符號連結名比對），
#      要嘛在下面的「用系統的」允許清單。兩邊都沒有就是缺的函式庫。
#   3. AppDir 裡不得帶驅動／顯示堆疊的函式庫（NVIDIA、libva、VDPAU 驅動、Vulkan
#      loader/ICD、libdrm、libgbm、GL/EGL/GLVND 等）。這些要跟著主機驅動走，而且
#      有檔名對應的驅動程式也不該被 AppImage 包進去。
#
# 允許清單刻意只收 ABI 長期穩定、且跟主機驅動或服務綁在一起的系統函式庫；Qt、
# FFmpeg、libplacebo、dav1d、SDL2、OpenSSL、Opus 等要包在 AppDir 裡，不在清單裡。
# 若把 OpenSSL 留在系統（libssl.so.3／libcrypto.so.3）也放行，但只認 3 這個 soname。
#
# 用法：check-portable-client.sh [--max-glibc X.Y] [--max-glibcxx X.Y.Z] <AppDir>
# 範例：check-portable-client.sh squashfs-root
#       check-portable-client.sh --max-glibc 2.35 --max-glibcxx 3.4.30 deploy-release

set -euo pipefail

MAX_GLIBC="2.35"
MAX_GLIBCXX="3.4.30"

usage()
{
	printf '%s\n' "usage: check-portable-client.sh [--max-glibc X.Y] [--max-glibcxx X.Y.Z] <AppDir>" >&2
}

if [[ $# -eq 1 && ( $1 == -h || $1 == --help ) ]]; then
	usage
	exit 0
fi

root=""
while [[ $# -gt 0 ]]; do
	case "$1" in
		--max-glibc)
			[[ $# -ge 2 ]] || { usage; exit 2; }
			MAX_GLIBC=$2
			shift 2
			;;
		--max-glibcxx)
			[[ $# -ge 2 ]] || { usage; exit 2; }
			MAX_GLIBCXX=$2
			shift 2
			;;
		-h|--help)
			usage
			exit 0
			;;
		--)
			shift
			break
			;;
		-*)
			printf 'error: unknown option: %s\n' "$1" >&2
			usage
			exit 2
			;;
		*)
			if [[ -n $root ]]; then
				printf 'error: more than one AppDir given\n' >&2
				usage
				exit 2
			fi
			root=$1
			shift
			;;
	esac
done
while [[ $# -gt 0 ]]; do
	if [[ -n $root ]]; then
		printf 'error: more than one AppDir given\n' >&2
		usage
		exit 2
	fi
	root=$1
	shift
done

if [[ -z $root ]]; then
	usage
	exit 2
fi
if [[ ! -d $root ]]; then
	printf 'error: AppDir not found or not a directory: %s\n' "$root" >&2
	exit 2
fi

# 版本格式只收數字與點，避免把 --max-* 的錯字比成「很大」或「很小」。
[[ $MAX_GLIBC =~ ^[0-9]+(\.[0-9]+)*$ ]] || { printf 'error: bad --max-glibc: %s\n' "$MAX_GLIBC" >&2; exit 2; }
[[ $MAX_GLIBCXX =~ ^[0-9]+(\.[0-9]+)*$ ]] || { printf 'error: bad --max-glibcxx: %s\n' "$MAX_GLIBCXX" >&2; exit 2; }

for tool in readelf od awk sed grep head; do
	if ! command -v "$tool" >/dev/null 2>&1; then
		printf 'error: required tool not found: %s\n' "$tool" >&2
		exit 2
	fi
done

work=$(mktemp -d)
cleanup()
{
	# mktemp -d 只會在 /tmp 或 /var/tmp；其他路徑不刪。
	case ${work:-} in
		/tmp/*|/var/tmp/*)
			if [[ -n $work && -d $work && ! -L $work ]]; then
				rm -rf -- "$work"
			fi
			;;
	esac
}
trap cleanup EXIT

# 只比數字版本；回傳 0 表示 a > b。
version_gt()
{
	local a=$1 b=$2
	local -a av bv
	local IFS=.
	local i x y n
	# shellcheck disable=SC2206
	av=($a)
	# shellcheck disable=SC2206
	bv=($b)
	n=${#av[@]}
	[[ ${#bv[@]} -gt $n ]] && n=${#bv[@]}
	for ((i = 0; i < n; i++)); do
		x=${av[i]:-0}
		y=${bv[i]:-0}
		if (( 10#$x > 10#$y )); then
			return 0
		fi
		if (( 10#$x < 10#$y )); then
			return 1
		fi
	done
	return 1
}

needed_system_ok()
{
	local base=$1
	case "$base" in
		# glibc 家族（libdl／libpthread／librt 在 glibc 2.34 起已併入 libc）
		libc.so.*|libm.so.*|libmvec.so.*|libdl.so.*|libpthread.so.*|librt.so.*|libresolv.so.*|libutil.so.*|libanl.so.*|libnsl.so.*)
			return 0
			;;
		ld-linux*.so.*|libnss_*.so.*)
			return 0
			;;
		# 編譯器執行期：AppDir 有包就用包內的，沒包才用系統的
		libstdc++.so.*|libgcc_s.so.*)
			return 0
			;;
		# 顯示／解碼堆疊，跟著主機驅動走
		libGL.so.*|libEGL.so.*|libGLX.so.*|libGLdispatch.so.*|libOpenGL.so.*|libGLESv2.so.*)
			return 0
			;;
		libdrm.so.*|libgbm.so.*)
			return 0
			;;
		libva.so.*|libva-*.so.*)
			return 0
			;;
		libvdpau.so.*)
			return 0
			;;
		libvulkan.so.*)
			return 0
			;;
		# X11／xcb 與 XWayland
		libX11.so.*|libX11-xcb.so.*|libXext.so.*|libXfixes.so.*|libXrender.so.*|libXrandr.so.*|libXi.so.*|libXcursor.so.*|libXtst.so.*|libXss.so.*|libXcomposite.so.*|libXdamage.so.*|libXinerama.so.*|libXxf86vm.so.*|libXau.so.*|libXdmcp.so.*)
			return 0
			;;
		libxcb.so.*|libxcb-*.so.*)
			return 0
			;;
		libxkbcommon.so.*|libxkbcommon-x11.so.*)
			return 0
			;;
		libwayland-*.so.*)
			return 0
			;;
		# 音訊／輸入／桌面服務
		libpulse.so.*|libpulse-*.so.*|libasound.so.*|libpipewire-*.so.*)
			return 0
			;;
		libudev.so.*|libdbus-1.so.*|libsystemd.so.*)
			return 0
			;;
		libgio-2.0.so.*|libgobject-2.0.so.*|libglib-2.0.so.*|libgmodule-2.0.so.*)
			return 0
			;;
		# 字型與基礎 C 函式庫；一般桌面必有，AppImage 慣例不打包
		libfontconfig.so.*|libfreetype.so.*|libharfbuzz.so.*|libfribidi.so.*|libexpat.so.*|libz.so.*)
			return 0
			;;
		libSM.so.*|libICE.so.*)
			return 0
			;;
		# OpenSSL 3 的 soname 在 Ubuntu 22.04 以後都有；只放行 3，不放行 1.1
		libssl.so.3|libcrypto.so.3)
			return 0
			;;
		*)
			return 1
			;;
	esac
}

# 驅動／顯示堆疊的廠商函式庫、ICD 與 DRI 驅動：不能由 AppImage 帶進去。
# 注意 libva.so、libvdpau.so、libvulkan.so（loader）是 API 函式庫，不是驅動本身；
# 驅動是 libvdpau_*.so、*_drv_video.so、libvulkan_*.so、*_dri.so 這些。
forbidden_driver_name()
{
	local base=$1
	case "$base" in
		libcuda.so*|libcudart.so*|libnvcuvid.so*|libnvrtc*.so*|libnvoptix*.so*|libnvJitLink*.so*|libnvidia-*.so*)
			return 0
			;;
		libGLX_nvidia.so*|libEGL_nvidia.so*|libGLESv2_nvidia.so*|libnvidia-gl*.so*)
			return 0
			;;
		libvdpau_*.so*|*_drv_video.so*)
			return 0
			;;
		libvulkan_*.so*|libEGL_mesa*.so*|libGLX_mesa*.so*|libGLESv2_mesa*.so*|*_dri.so*)
			return 0
			;;
		*)
			return 1
			;;
	esac
}

printf 'check-portable-client: %s (max GLIBC %s, max GLIBCXX %s)\n' "$root" "$MAX_GLIBC" "$MAX_GLIBCXX"

# 先建立 AppDir 內所有檔名（含符號連結本身的名稱），給 NEEDED 比對。
declare -A BUNDLED=()
while IFS= read -r -d '' path; do
	BUNDLED["${path##*/}"]=1
done < <(find "$root" \( -type f -o -type l \) -print0)

fail=0
elf_count=0
overall_glibc="-"
overall_glibcxx="-"

# 先查不該帶進去的驅動檔名（含符號連結）；這一步不需要 readelf。
while IFS= read -r -d '' path; do
	base=${path##*/}
	if forbidden_driver_name "$base"; then
		printf 'FAIL DRIVER %s (must come from the host, not be bundled)\n' "${path#"$root"/}"
		fail=1
	fi
done < <(find "$root" \( -type f -o -type l \) -print0)

while IFS= read -r -d '' path; do
	# 用 magic 判斷 ELF：readelf -h 對非 ELF 會印警告，od 較安靜也較快。
	magic=$(LC_ALL=C od -An -tx1 -N4 -- "$path" 2>/dev/null | tr -d ' \n' || true)
	[[ $magic == 7f454c46 ]] || continue
	elf_count=$((elf_count + 1))
	rel=${path#"$root"/}

	if ! readelf -V -- "$path" >"$work/version" 2>"$work/version.err"; then
		printf 'FAIL READELF %s: readelf -V failed\n' "$rel"
		cat "$work/version.err" >&2 || true
		fail=1
		continue
	fi
	if ! readelf -d -- "$path" >"$work/dynamic" 2>"$work/dynamic.err"; then
		printf 'FAIL READELF %s: readelf -d failed\n' "$rel"
		cat "$work/dynamic.err" >&2 || true
		fail=1
		continue
	fi

	# 只要 Version needs section '.gnu.version_r' 的 Name: GLIBC*，不要版本定義區。
	awk '
		/Version needs section/ { in_needs = 1; next }
		in_needs && /Version (definition|symbols) section/ { in_needs = 0 }
		in_needs && /File:/ {
			f = $0
			sub(/.*File:[[:space:]]*/, "", f)
			sub(/[[:space:]].*/, "", f)
			cur = f
		}
		in_needs && /Name:[[:space:]]*GLIBC/ {
			v = $0
			sub(/.*Name:[[:space:]]*/, "", v)
			sub(/[[:space:]].*/, "", v)
			if (v ~ /^GLIBC(XX)?_[0-9]/ || v == "GLIBC_PRIVATE" || v ~ /^GLIBC_ABI_/)
				print v, cur
		}
	' "$work/version" >"$work/versions"

	file_glibc="-"
	file_glibcxx="-"
	file_bad=0

	while read -r ver owner; do
		[[ -n ${ver:-} ]] || continue
		case "$ver" in
			GLIBC_PRIVATE)
				printf 'FAIL GLIBC %s: GLIBC_PRIVATE symbol/version required (%s)\n' "$rel" "${owner:-?}"
				file_bad=1
				fail=1
				;;
			GLIBC_ABI_*)
				# GLIBC_ABI_DT_RELR 是 glibc 2.36 才有的 ABI 版本。
				if [[ $ver == GLIBC_ABI_DT_RELR ]]; then
					if version_gt "$MAX_GLIBC" 2.35; then
						:
					else
						printf 'FAIL GLIBC %s: %s requires glibc 2.36 (> %s)\n' "$rel" "$ver" "$MAX_GLIBC"
						file_bad=1
						fail=1
					fi
				else
					printf 'FAIL GLIBC %s: %s is not provably <= %s\n' "$rel" "$ver" "$MAX_GLIBC"
					file_bad=1
					fail=1
				fi
				;;
			GLIBC_*)
				v=${ver#GLIBC_}
				if version_gt "$v" "$MAX_GLIBC"; then
					printf 'FAIL GLIBC %s: %s > %s (%s)\n' "$rel" "$ver" "$MAX_GLIBC" "${owner:-?}"
					file_bad=1
					fail=1
				fi
				if [[ $file_glibc == - ]] || version_gt "$v" "$file_glibc"; then
					file_glibc=$v
				fi
				;;
			GLIBCXX_*)
				v=${ver#GLIBCXX_}
				if version_gt "$v" "$MAX_GLIBCXX"; then
					printf 'FAIL GLIBCXX %s: %s > %s (%s)\n' "$rel" "$ver" "$MAX_GLIBCXX" "${owner:-?}"
					file_bad=1
					fail=1
				fi
				if [[ $file_glibcxx == - ]] || version_gt "$v" "$file_glibcxx"; then
					file_glibcxx=$v
				fi
				;;
		esac
	done <"$work/versions"

	if [[ $file_bad -eq 0 ]]; then
		printf 'OK   ELF %s (GLIBC max %s, GLIBCXX max %s)\n' "$rel" "$file_glibc" "$file_glibcxx"
	fi

	if [[ $overall_glibc == - ]] || { [[ $file_glibc != - ]] && version_gt "$file_glibc" "$overall_glibc"; }; then
		[[ $file_glibc == - ]] || overall_glibc=$file_glibc
	fi
	if [[ $overall_glibcxx == - ]] || { [[ $file_glibcxx != - ]] && version_gt "$file_glibcxx" "$overall_glibcxx"; }; then
		[[ $file_glibcxx == - ]] || overall_glibcxx=$file_glibcxx
	fi

	# NEEDED 是否在 AppDir 或系統允許清單裡。
	while IFS= read -r soname; do
		[[ -n $soname ]] || continue
		base=${soname##*/}
		if [[ -n ${BUNDLED[$base]:-} ]]; then
			printf 'OK   NEEDED %s -> bundled\n' "$base"
		elif needed_system_ok "$base"; then
			printf 'OK   NEEDED %s -> system\n' "$base"
		else
			printf 'FAIL NEEDED %s missing from AppDir and system allowlist (%s)\n' "$base" "$rel"
			fail=1
		fi
	done < <(sed -n 's/.*Shared library: \[\([^]]*\)\].*/\1/p' "$work/dynamic")
done < <(find "$root" -type f -print0 | LC_ALL=C sort -z)

if [[ $elf_count -eq 0 ]]; then
	printf 'FAIL ELF: no ELF files found under %s\n' "$root"
	fail=1
fi

if [[ $fail -ne 0 ]]; then
	printf 'result: failed\n'
	exit 1
fi
printf 'OK   summary: %d ELF file(s); GLIBC max %s <= %s; GLIBCXX max %s <= %s\n' \
	"$elf_count" "$overall_glibc" "$MAX_GLIBC" "$overall_glibcxx" "$MAX_GLIBCXX"
printf 'result: ok\n'
exit 0
