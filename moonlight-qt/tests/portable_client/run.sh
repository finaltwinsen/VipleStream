#!/usr/bin/env bash
# VipleStream §LINUX-PORTABLE-CLIENT 檢查腳本的單元測試。
# 用假的 readelf 輸出（每個 fixture 旁的 .V / .d 檔）測試 check-portable-client.sh，
# 不需要真的 ELF、Linux 容器或網路。執行：bash moonlight-qt/tests/portable_client/run.sh
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
CHECK=${CHECK:-$HERE/../../scripts/linux/check-portable-client.sh}
[ -f "$CHECK" ] || { echo "checker not found: $CHECK" >&2; exit 2; }

WORK=$(mktemp -d)
cleanup()
{
	case ${WORK:-} in
		/tmp/*|/var/tmp/*)
			if [[ -n ${WORK:-} && -d $WORK && ! -L $WORK ]]; then
				rm -rf -- "$WORK"
			fi
			;;
	esac
}
trap cleanup EXIT

FAKEBIN="$WORK/bin"
mkdir -p "$FAKEBIN"
cat >"$FAKEBIN/readelf" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
mode=""
for arg in "$@"; do
	case "$arg" in
		-V|-d) mode=$arg ;;
	esac
done
file=${!#}
case "$mode" in
	-V) cat -- "$file.V" ;;
	-d) cat -- "$file.d" ;;
	*) echo "fake readelf: unsupported arguments: $*" >&2; exit 2 ;;
esac
EOF
chmod +x "$FAKEBIN/readelf"
export PATH="$FAKEBIN:$PATH"

PASS=0
FAILED=0

make_elf()
{
	local path=$1
	mkdir -p "$(dirname -- "$path")"
	printf '\177ELFfixture\n' >"$path"
	: >"$path.V"
	printf ' 0x0000000000000001 (NEEDED)             Shared library: [libc.so.6]\n' >"$path.d"
}

write_versions()
{
	local path=$1
	shift
	{
		printf "Version needs section '.gnu.version_r' contains 1 entry:\n"
		printf ' Addr: 0x0000000000000000  Offset: 0x0000  Link: 1 (.dynstr)\n'
		printf '  000000: Version: 1  File: libc.so.6  Cnt: %d\n' "$#"
		local i=12
		for ver in "$@"; do
			printf '  0x%04x:   Name: %s  Flags: none  Version: %d\n' "$i" "$ver" "$i"
			i=$((i + 1))
		done
	} >"$path.V"
}

write_needed()
{
	local path=$1
	shift
	: >"$path.d"
	for lib in "$@"; do
		printf ' 0x0000000000000001 (NEEDED)             Shared library: [%s]\n' "$lib" >>"$path.d"
	done
}

reset_case()
{
	local name=$1
	CASE="$WORK/$name"
	CASE_OUT="$WORK/$name.out"
	mkdir -p "$CASE/usr/bin" "$CASE/usr/lib"
}

expect_ok()
{
	local name=$1
	if bash "$CHECK" "$CASE" >"$CASE_OUT" 2>&1; then
		if grep -q '^result: ok$' "$CASE_OUT" && ! grep -q '^FAIL ' "$CASE_OUT"; then
			echo "PASS $name"
			PASS=$((PASS + 1))
			return 0
		fi
	fi
	echo "FAIL $name (expected success)"
	sed 's/^/  /' "$CASE_OUT"
	FAILED=$((FAILED + 1))
}

expect_fail()
{
	local name=$1 pattern=$2
	local rc=0
	bash "$CHECK" "$CASE" >"$CASE_OUT" 2>&1 || rc=$?
	if [[ $rc -eq 1 ]] && grep -q '^result: failed$' "$CASE_OUT" && grep -Fq -- "$pattern" "$CASE_OUT"; then
		echo "PASS $name"
		PASS=$((PASS + 1))
		return 0
	fi
	echo "FAIL $name: rc=$rc expected 1, pattern='$pattern'"
	sed 's/^/  /' "$CASE_OUT"
	FAILED=$((FAILED + 1))
}

# 1. 正常 AppDir：GLIBC 2.35、GLIBCXX 3.4.29，Qt/FFmpeg 等在包內、系統堆疊在允許清單。
#    版本定義區故意放 GLIBC_2.99，確認只讀 Version needs。
reset_case good
make_elf "$CASE/usr/bin/viplestream"
cat >"$CASE/usr/bin/viplestream.V" <<'EOF'
Version definition section '.gnu.version_d' contains 1 entry:
  0x0000: Rev: 1  Flags: BASE  Index: 1  Cnt: 1  Name: libfake.so
  0x0010:   Name: GLIBC_2.99  Flags: none  Version: 1
Version needs section '.gnu.version_r' contains 2 entries:
  000000: Version: 1  File: libc.so.6  Cnt: 2
  0x0010:   Name: GLIBC_2.34  Flags: none  Version: 12
  0x0020:   Name: GLIBC_2.35  Flags: none  Version: 13
  000030: Version: 1  File: libstdc++.so.6  Cnt: 1
  0x0040:   Name: GLIBCXX_3.4.29  Flags: none  Version: 14
EOF
write_needed "$CASE/usr/bin/viplestream" libQt6Core.so.6 libc.so.6
make_elf "$CASE/usr/lib/libQt6Core.so.6"
write_versions "$CASE/usr/lib/libQt6Core.so.6" GLIBC_2.35 GLIBCXX_3.4.29
write_needed "$CASE/usr/lib/libQt6Core.so.6" libc.so.6 libstdc++.so.6
make_elf "$CASE/usr/lib/libavcodec.so.62"
write_versions "$CASE/usr/lib/libavcodec.so.62" GLIBC_2.34
write_needed "$CASE/usr/lib/libavcodec.so.62" libc.so.6 libva.so.2 libvdpau.so.1 libvulkan.so.1
printf 'not an ELF\n' >"$CASE/usr/share-readme.txt"
expect_ok good
if ! grep -q 'GLIBC max 2.35' "$CASE_OUT" || ! grep -q 'GLIBCXX max 3.4.29' "$CASE_OUT"; then
	echo "FAIL good summary values"
	sed 's/^/  /' "$CASE_OUT"
	FAILED=$((FAILED + 1))
fi

# 2. GLIBC 太新
reset_case glibc_too_new
make_elf "$CASE/usr/bin/viplestream"
write_versions "$CASE/usr/bin/viplestream" GLIBC_2.34 GLIBC_2.39
expect_fail glibc_too_new "GLIBC_2.39 > 2.35"

# 3. GLIBC_ABI_DT_RELR（glibc 2.36）
reset_case dt_relr
make_elf "$CASE/usr/bin/viplestream"
write_versions "$CASE/usr/bin/viplestream" GLIBC_2.35 GLIBC_ABI_DT_RELR
expect_fail dt_relr "GLIBC_ABI_DT_RELR requires glibc 2.36"

# 4. GLIBCXX 太新
reset_case glibcxx_too_new
make_elf "$CASE/usr/bin/viplestream"
write_versions "$CASE/usr/bin/viplestream" GLIBCXX_3.4.32
expect_fail glibcxx_too_new "GLIBCXX_3.4.32 > 3.4.29"

# 5. GLIBC_PRIVATE
reset_case glibc_private
make_elf "$CASE/usr/bin/viplestream"
write_versions "$CASE/usr/bin/viplestream" GLIBC_PRIVATE
expect_fail glibc_private "GLIBC_PRIVATE"

# 6. 缺少函式庫（不在 AppDir，也不在系統允許清單）
reset_case missing_lib
make_elf "$CASE/usr/bin/viplestream"
write_needed "$CASE/usr/bin/viplestream" libQt6Quick.so.6 libc.so.6
expect_fail missing_lib "FAIL NEEDED libQt6Quick.so.6"

# 7. 不該帶進去的驅動／DRI/ICD 函式庫（API 函式庫 libva/libvulkan loader 不在內）
for lib in libcuda.so.1 libGLX_nvidia.so.0 libnvidia-encode.so.1 libvdpau_nvidia.so.1 i965_drv_video.so libvulkan_intel.so libEGL_mesa.so.0 swrast_dri.so; do
	reset_case "driver_$lib"
	make_elf "$CASE/usr/lib/$lib"
	expect_fail "driver_$lib" "FAIL DRIVER usr/lib/$lib"
done

# 7b. API 函式庫（libva.so、libvulkan loader）可以包在 AppDir，不算驅動
reset_case api_ok
make_elf "$CASE/usr/bin/viplestream"
write_needed "$CASE/usr/bin/viplestream" libva.so.2 libvulkan.so.1 libc.so.6
make_elf "$CASE/usr/lib/libva.so.2"
make_elf "$CASE/usr/lib/libvulkan.so.1"
expect_ok api_ok

# 8. 沒有 ELF 的目錄
reset_case no_elf
printf 'text\n' >"$CASE/usr/share-readme.txt"
expect_fail no_elf "no ELF files found"

# 9. 覆寫上限（證明選項有生效）
reset_case max_override
make_elf "$CASE/usr/bin/viplestream"
write_versions "$CASE/usr/bin/viplestream" GLIBC_2.39
if bash "$CHECK" --max-glibc 2.39 "$CASE" >"$CASE_OUT" 2>&1 && grep -q '^result: ok$' "$CASE_OUT"; then
	echo "PASS max_override"
	PASS=$((PASS + 1))
else
	echo "FAIL max_override"
	sed 's/^/  /' "$CASE_OUT"
	FAILED=$((FAILED + 1))
fi

echo "portable_client checker tests: $PASS passed, $FAILED failed"
[ "$FAILED" -eq 0 ]
