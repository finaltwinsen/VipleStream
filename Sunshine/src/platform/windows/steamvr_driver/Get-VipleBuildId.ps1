# ============================================================================
# §VRDUAL-7A：Get-VipleBuildId.ps1
# 算出 SteamVR driver 的 build id（與 server 的 cmake\prep\write_viple_build_id.cmake 同一套規則）。
# Build-SteamVRDriver.ps1 用它寫 out\gen\viple_build_id_gen.h；Stage-VipleSteamVR.ps1 用它判斷既有的 DLL 要不要重建。
#
# 規則（2026-12-05）：
#   - commit＝最後一個動到 $VipleBuildIdPaths 的提交（前 12 hex），不是整個 repo 的 HEAD。
#   - dirty＝這些路徑裡有已追蹤的檔被改過；不看子模組、不看沒追蹤的檔。
#   - git 不在或失敗 → unknown（server 也 unknown 時視為相同）。
# 這些路徑就是 driver 的全部來源（IPC 定義、driver 本身、OpenVR 標頭），driver 的內容只由它們決定。原本取整個 repo 的
# HEAD：server 與 driver 在同一次建置的不同時刻各取一次，中間有任何提交（改 client、改文件都算）兩邊就對不上，
# 每一場 VR 都印 [VIPLE-VR-BUILDID] mismatch。
# driver_version.h 排除在外（「:!」是 git pathspec 的排除寫法）：它由 version.ps1 產生，每次升版號都會變。算進來的話，
# 升版號後還沒提交就開始建置、建到一半才提交（server 已取值、driver 還沒），兩邊又對不上。版號在握手時另外交換。
# 路徑清單要與 write_viple_build_id.cmake 的 VIPLE_BID_PATHS 相同（相對於 Sunshine 目錄）。
#
# 回傳：@{ Packed = '0x8000…'; Text = '<12 hex>' 或 '<12 hex>-dirty' 或 'unknown' }
# 編碼：bit 63＝有填、bit 62＝dirty、bits 0–47＝前 12 hex。
#
# 注意：本檔必須存成 UTF-8 含 BOM（PowerShell 5.1 會以 cp950 讀無 BOM 的檔）。
# ============================================================================
param(
    [Parameter(Mandatory = $true)][string]$SunshineDir
)

$VipleBuildIdPaths = @('src/vr', 'src/platform/windows/steamvr_driver', 'third-party/openvr', ':!src/platform/windows/steamvr_driver/driver_version.h')

$result = @{ Packed = '0x8000000000000000'; Text = 'unknown' }
$git = Get-Command git -ErrorAction SilentlyContinue
if ($git) {
    # git 的 stderr 不可讓 $ErrorActionPreference = 'Stop' 的呼叫端中止（不在 git 工作樹時會寫 stderr）
    $oldEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $head = (& git -C $SunshineDir log -1 --format=%H -- @VipleBuildIdPaths 2>$null | Out-String).Trim()
        if ($LASTEXITCODE -eq 0 -and $head -match '^[0-9a-fA-F]{12}') {
            $hex12 = $head.Substring(0, 12).ToLowerInvariant()
            $por = & git -C $SunshineDir status --porcelain --untracked-files=no --ignore-submodules=all -- @VipleBuildIdPaths 2>$null
            $statusRc = $LASTEXITCODE
            # §REVIEW-1215 R014：git status 非 0 不可當成乾淨；無法確認就回 unknown，避免壞掉的 status 讓 dirty 監控失效。
            if ($statusRc -eq 0) {
                $dirty = -not [string]::IsNullOrWhiteSpace((($por | Out-String)))
                if ($dirty) {
                    $result = @{ Packed = "0xC000$hex12"; Text = "$hex12-dirty" }
                } else {
                    $result = @{ Packed = "0x8000$hex12"; Text = $hex12 }
                }
            }
        }
    } finally {
        $ErrorActionPreference = $oldEap
    }
}
return $result
