#!/usr/bin/env bash
# §NO-RIFE（2026-12-21）：把 VkFrucRenderer 的 11 支 GLSL compute shader
# 預先編譯並驗證為 SPIR-V，匯整寫入 ffmpeg-renderers/vkfruc_shaders_spv.h。
# 修改本目錄任一 .comp 後執行此腳本重產 header。
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="$HERE/../../streaming/video/ffmpeg-renderers/vkfruc_shaders_spv.h"

GLSLANG="${GLSLANG:-glslangValidator}"
SPIRV_VAL="${SPIRV_VAL:-spirv-val}"

command -v "$GLSLANG" >/dev/null || { echo "找不到 $GLSLANG" >&2; exit 1; }
command -v "$SPIRV_VAL" >/dev/null || { echo "找不到 $SPIRV_VAL" >&2; exit 1; }

TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR"' EXIT

ITEMS=(
    "nv12_to_rgb.comp:kVkFrucNv12RgbSpv"
    "motion_est.comp:kVkFrucMotionEstSpv"
    "mv_median.comp:kVkFrucMvMedianSpv"
    "motion_est_backward.comp:kVkFrucMotionEstBackwardSpv"
    "rgb_downscale_half.comp:kVkFrucRgbDownscaleHalfSpv"
    "motion_est_half_res.comp:kVkFrucMotionEstHalfResSpv"
    "mv_uncertainty_flag.comp:kVkFrucMvUncertaintyFlagSpv"
    "motion_est_fine4x4.comp:kVkFrucMotionEstFine4x4Spv"
    "warp.comp:kVkFrucWarpSpv"
    "nvof_convert.comp:kVkFrucNvOfConvertSpv"
    "srv_warp.comp:kVkFrucSrvWarpSpv"
)

python3 - "$HERE" "$TMPDIR" "$OUT" "$GLSLANG" "$SPIRV_VAL" "${ITEMS[@]}" <<'PY'
import os, struct, subprocess, sys

here, tmpdir, out_hdr, glslang, spirv_val = sys.argv[1:6]
items = sys.argv[6:]

parts = [
    "// 由 moonlight-qt/app/shaders/vkfruc/compile.sh 產生，請勿手動編輯。",
    "// §NO-RIFE（2026-12-21）：移除 ncnn::compile_spirv_module() 後改用預編 SPIR-V。",
    "#pragma once",
    "",
    "#include <cstdint>",
    "",
]

for entry in items:
    fname, spv_name = entry.split(":", 1)
    comp = os.path.join(here, fname)
    spv = os.path.join(tmpdir, fname + ".spv")
    subprocess.run([glslang, "-V", "--target-env", "vulkan1.1", "-S", "comp", comp, "-o", spv], check=True)
    subprocess.run([spirv_val, "--target-env", "vulkan1.1", spv], check=True)
    with open(spv, "rb") as f:
        data = f.read()
    words = struct.unpack("<" + "I" * (len(data) // 4), data)
    parts.append(f"// Source: app/shaders/vkfruc/{fname}")
    parts.append(f"static const uint32_t {spv_name}[] = {{")
    for i in range(0, len(words), 8):
        parts.append("    " + ", ".join(f"0x{w:08x}" for w in words[i:i+8]) + ",")
    parts.append("};")
    parts.append("")
    print(f"OK {fname} -> {spv_name} ({len(data)} B)")

with open(out_hdr, "w", encoding="utf-8", newline="\r\n") as f:
    f.write("\n".join(parts))
print(f"Wrote {out_hdr}")
PY
