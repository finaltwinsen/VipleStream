# ============================================================================
# Export-OpenCompositeSource.ps1
# 產生 OpenComposite (GPL-3.0) 的對應原始碼壓縮檔（含上游 commit 原始碼、
# 我們的 patch、子模組 openxr-sdk／glm、OpenVR 2.12.14 標頭、atlbase_shim 與
# 建置腳本），供上傳至永久 release tag（見 vr_pkg_pins.json 的 source_tag）。
#
# 注意：本檔必須存成 UTF-8 含 BOM（PowerShell 5.1 會以 cp950 讀無 BOM 的檔）。
# ============================================================================
param(
    [string]$SunshineDir = '',
    [string]$OutFile = '',
    [string]$CacheDir = '',
    [string]$OfflineDir = ''
)

$ErrorActionPreference = 'Stop'

function Fail([string]$msg) {
    Write-Host ''
    Write-Host "[OC-SRC] [ERROR] $msg" -ForegroundColor Red
    exit 1
}

function Say([string]$msg) {
    Write-Host "[OC-SRC] $msg"
}

function Get-Sha256Hex([string]$path) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $fs = [System.IO.File]::OpenRead($path)
        try {
            $bytes = $sha.ComputeHash($fs)
        } finally {
            $fs.Dispose()
        }
    } finally {
        $sha.Dispose()
    }
    return (($bytes | ForEach-Object { $_.ToString('x2') }) -join '')
}

function Download-VerifiedFile([string]$url, [string]$dest, [string]$expectedSha256, [string]$offlineHint, [switch]$OfflineRequired) {
    if ((Test-Path -LiteralPath $dest) -and ((Get-Sha256Hex $dest) -eq $expectedSha256)) {
        return
    }
    if ($offlineHint -and (Test-Path -LiteralPath $offlineHint)) {
        if ((Get-Sha256Hex $offlineHint) -eq $expectedSha256) {
            New-Item -ItemType Directory -Force -Path (Split-Path $dest -Parent) | Out-Null
            Copy-Item -LiteralPath $offlineHint -Destination $dest -Force
            return
        }
        Fail "離線檔案 sha256 不符：$offlineHint"
    }
    # §REVIEW-1215 R034：指定 -OfflineDir 時缺檔要直接失敗，不可靜默改走網路下載
    if ($OfflineRequired) {
        Fail "離線模式缺少所需檔案：$offlineHint"
    }
    New-Item -ItemType Directory -Force -Path (Split-Path $dest -Parent) | Out-Null
    Say "下載 $url"
    $curl = Get-Command curl.exe -ErrorAction SilentlyContinue
    if ($curl) {
        & $curl.Source -fSL --retry 3 -o $dest $url
        if ($LASTEXITCODE -ne 0) {
            Remove-Item -LiteralPath $dest -Force -ErrorAction SilentlyContinue
            Fail "下載失敗：$url"
        }
    } else {
        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
        Invoke-WebRequest -Uri $url -OutFile $dest -UseBasicParsing
    }
    $got = Get-Sha256Hex $dest
    if ($got -ne $expectedSha256) {
        Remove-Item -LiteralPath $dest -Force -ErrorAction SilentlyContinue
        Fail "sha256 不符（$url）：預期 $expectedSha256，實際 $got"
    }
}

function Extract-GitHubArchive([string]$tarball, [string]$destDir) {
    if (Test-Path -LiteralPath $destDir) { Remove-Item -LiteralPath $destDir -Recurse -Force }
    $tmp = "$destDir.tmp_extract"
    if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Recurse -Force }
    New-Item -ItemType Directory -Force -Path $tmp | Out-Null
    $sysTar = Join-Path $env:SystemRoot 'System32\tar.exe'
    $tarExe = if (Test-Path -LiteralPath $sysTar) { $sysTar } else { 'tar.exe' }
    & $tarExe -xzf $tarball -C $tmp
    if ($LASTEXITCODE -ne 0) { Fail "tar 解壓失敗：$tarball" }
    $top = @(Get-ChildItem -LiteralPath $tmp -Directory)
    if ($top.Count -ne 1) { Fail "壓縮檔結構不符預期：$tarball" }
    New-Item -ItemType Directory -Force -Path (Split-Path $destDir -Parent) | Out-Null
    Move-Item -LiteralPath $top[0].FullName -Destination $destDir -Force
    Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

if ([string]::IsNullOrWhiteSpace($SunshineDir)) {
    $SunshineDir = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
} else {
    $SunshineDir = (Resolve-Path -LiteralPath $SunshineDir).Path
}
$RepoRoot = (Resolve-Path (Join-Path $SunshineDir '..')).Path

$pinsPath = Join-Path $SunshineDir 'tools\win_vr\vr_pkg_pins.json'
$pins = Get-Content -LiteralPath $pinsPath -Raw -Encoding UTF8 | ConvertFrom-Json
$oc = $pins.opencomposite
$commit12 = $oc.commit.Substring(0, 12)

if ([string]::IsNullOrWhiteSpace($CacheDir)) {
    $CacheDir = Join-Path $SunshineDir 'build_mingw\_deps\opencomposite'
}
$dlDir = Join-Path $CacheDir 'downloads'
New-Item -ItemType Directory -Force -Path $dlDir | Out-Null

if ([string]::IsNullOrWhiteSpace($OutFile)) {
    $relDir = Join-Path $RepoRoot 'release'
    New-Item -ItemType Directory -Force -Path $relDir | Out-Null
    $OutFile = Join-Path $relDir $oc.source_archive
} else {
    New-Item -ItemType Directory -Force -Path (Split-Path $OutFile -Parent) | Out-Null
}

$gitExe = (Get-Command git.exe -ErrorAction SilentlyContinue).Source
if (-not $gitExe) { Fail '找不到 git.exe' }

$stageParent = Join-Path $CacheDir "src_export_$commit12"
$pkgName = "opencomposite-$commit12-source"
$pkgDir = Join-Path $stageParent $pkgName
if (Test-Path -LiteralPath $stageParent) { Remove-Item -LiteralPath $stageParent -Recurse -Force }
New-Item -ItemType Directory -Force -Path $pkgDir | Out-Null

# 1. 上游 commit 原始碼（含 .git 以便直接重現 git apply / rev-parse，或移除 .git 省空間）
$srcDir = Join-Path $pkgDir 'opencomposite-patched'
# §REVIEW-1215 SV-R034：不修——帶 -OfflineDir 時這裡仍然連網 clone 主要原始碼。改成從離線目錄取，要先定主要來源在離線目錄裡的檔名
# 與雜湊欄位（和 Build-OpenComposite.ps1 的離線包佈局一起定），屬於離線包格式的決定；真正離線時這裡會以「git clone OpenOVR 失敗」結束
Say "clone OpenOVR ($commit12)..."
& $gitExe clone --filter=blob:none --no-checkout $oc.upstream $srcDir
if ($LASTEXITCODE -ne 0) { Fail 'git clone OpenOVR 失敗' }
& $gitExe -C $srcDir checkout --detach $oc.commit
if ($LASTEXITCODE -ne 0) { Fail "git checkout $($oc.commit) 失敗" }
$head = (& $gitExe -C $srcDir rev-parse HEAD).Trim()
if ($head -ne $oc.commit) { Fail "HEAD 不符：$head" }

# 子模組
foreach ($prop in $oc.submodules.PSObject.Properties) {
    $subRel = $prop.Name
    $subInfo = $prop.Value
    $subName = Split-Path $subRel -Leaf
    $tarPath = Join-Path $dlDir "$subName-$($subInfo.commit.Substring(0, 12)).tar.gz"
    $offlineSub = ''
    if ($OfflineDir) {
        foreach ($candName in @("$subName.tar.gz", "$subName-$($subInfo.commit.Substring(0, 12)).tar.gz", "$($subInfo.commit).tar.gz")) {
            $p = Join-Path $OfflineDir $candName
            if (Test-Path -LiteralPath $p) { $offlineSub = $p; break }
        }
    }
    # §REVIEW-1215 R034：離線模式下子模組缺檔直接失敗，不可 fallback 下載
    Download-VerifiedFile $subInfo.archive_url $tarPath $subInfo.archive_sha256 $offlineSub -OfflineRequired:(-not [string]::IsNullOrWhiteSpace($OfflineDir))
    Extract-GitHubArchive $tarPath (Join-Path $srcDir ($subRel.Replace('/', '\')))
}

# OpenVR 2.12.14 標頭
$ovrHdrInfo = $oc.openvr_header
$ovrDl = Join-Path $dlDir 'openvr-2.12.14.h'
$ovrOffline = if ($OfflineDir) { Join-Path $OfflineDir 'openvr-2.12.14.h' } else { '' }
# §REVIEW-1215 R034：離線模式下 OpenVR 標頭缺檔直接失敗，不可 fallback 下載
Download-VerifiedFile $ovrHdrInfo.url $ovrDl $ovrHdrInfo.sha256 $ovrOffline -OfflineRequired:(-not [string]::IsNullOrWhiteSpace($OfflineDir))
$ovrDest = Join-Path $srcDir ($ovrHdrInfo.dest.Replace('/', '\'))
New-Item -ItemType Directory -Force -Path (Split-Path $ovrDest -Parent) | Out-Null
Copy-Item -LiteralPath $ovrDl -Destination $ovrDest -Force

# 套用 patch（並另附原始 patch 檔與建置腳本）
$patchPath = Join-Path $RepoRoot ($oc.patch.Replace('/', '\'))
& $gitExe -C $srcDir apply --check $patchPath
if ($LASTEXITCODE -ne 0) { Fail 'opencomposite.patch --check 失敗' }
& $gitExe -C $srcDir apply $patchPath
if ($LASTEXITCODE -ne 0) { Fail 'opencomposite.patch 套用失敗' }
# 刪除 .git 目錄讓原始碼壓縮檔乾淨且可重現
Remove-Item -LiteralPath (Join-Path $srcDir '.git') -Recurse -Force

# 2. 附上我們的 patch 與完整建置腳本
# §REVIEW-1215 R034：維持與 repo 相同的相對目錄結構，讓內附 Build-OpenComposite.ps1 的預設路徑可直接找到 pins/patch/Import-VcVars/shim
$patchDestDir = Join-Path $pkgDir 'docs\third_party\patches'
$winVrDestDir = Join-Path $pkgDir 'Sunshine\tools\win_vr'
$ocDestDir = Join-Path $winVrDestDir 'opencomposite'
$shimDestDir = Join-Path $ocDestDir 'atlbase_shim'
$steamVrDestDir = Join-Path $pkgDir 'Sunshine\src\platform\windows\steamvr_driver'
New-Item -ItemType Directory -Force -Path $patchDestDir, $shimDestDir, $steamVrDestDir | Out-Null
Copy-Item -LiteralPath $patchPath -Destination (Join-Path $patchDestDir 'opencomposite.patch') -Force
Copy-Item -LiteralPath $pinsPath -Destination (Join-Path $winVrDestDir 'vr_pkg_pins.json') -Force
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'Build-OpenComposite.ps1') -Destination (Join-Path $ocDestDir 'Build-OpenComposite.ps1') -Force
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'atlbase_shim\atlbase.h') -Destination (Join-Path $shimDestDir 'atlbase.h') -Force
Copy-Item -LiteralPath (Join-Path $SunshineDir 'src\platform\windows\steamvr_driver\Import-VcVars.ps1') -Destination (Join-Path $steamVrDestDir 'Import-VcVars.ps1') -Force

# 3. 寫入說明檔
$readme = @"
OpenComposite (OpenOVR) Corresponding Source Archive for VipleStream
=====================================================================

Release Tag: $($oc.source_tag)
Upstream   : $($oc.upstream)
Base Commit: $($oc.commit)
OC_VERSION : $($oc.oc_version)
License    : GPL-3.0 (see opencomposite-patched/LICENSE.txt)

Contents:
  opencomposite-patched/  - Upstream OpenOVR at commit $($oc.commit) with:
                            - docs/third_party/patches/opencomposite.patch applied
                            - libs/openxr-sdk ($($oc.submodules.'libs/openxr-sdk'.commit))
                            - libs/glm ($($oc.submodules.'libs/glm'.commit))
                            - OpenVRHeaders/openvr-2.12.14.h (sha256 $($ovrHdrInfo.sha256))
  docs/third_party/patches/opencomposite.patch
  Sunshine/tools/win_vr/vr_pkg_pins.json
  Sunshine/tools/win_vr/opencomposite/Build-OpenComposite.ps1
  Sunshine/tools/win_vr/opencomposite/atlbase_shim/atlbase.h
  Sunshine/src/platform/windows/steamvr_driver/Import-VcVars.ps1

To build vrclient_x64.dll on Windows (VS 2022 BuildTools + Vulkan SDK $($pins.vulkan_sdk.version) + Python 3):
  Run the bundled script from the extracted archive root (paths match the repo layout):
    powershell -NoProfile -ExecutionPolicy Bypass -File Sunshine\tools\win_vr\opencomposite\Build-OpenComposite.ps1
  This script clones the pinned upstream commit and applies docs/third_party/patches/opencomposite.patch.
  Or build opencomposite-patched manually:
  Copy Vulkan SDK Include/ and Lib/vulkan-1.lib into opencomposite-patched/libs/vulkan/
  Set INCLUDE=%CD%\Sunshine\tools\win_vr\opencomposite\atlbase_shim;%INCLUDE%
  cmake -S opencomposite-patched -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo ^
    -DOC_VERSION=$($oc.oc_version) -DCMAKE_MSVC_RUNTIME_LIBRARY=$($oc.crt) ^
    -DCMAKE_C_FLAGS="/Brepro" -DCMAKE_CXX_FLAGS="/Brepro" ^
    -DCMAKE_SHARED_LINKER_FLAGS="/Brepro /PDBALTPATH:vrclient_x64.pdb"
  cmake --build build --target OCOVR
"@
$utf8NoBom = New-Object System.Text.UTF8Encoding $false
[System.IO.File]::WriteAllText((Join-Path $pkgDir 'README-SOURCE.txt'), $readme, $utf8NoBom)

if (Test-Path -LiteralPath $OutFile) { Remove-Item -LiteralPath $OutFile -Force }
$sysTar = Join-Path $env:SystemRoot 'System32\tar.exe'
$tarExe = if (Test-Path -LiteralPath $sysTar) { $sysTar } else { 'tar.exe' }
& $tarExe -czf $OutFile -C $stageParent $pkgName
if ($LASTEXITCODE -ne 0) { Fail "tar 打包失敗：$OutFile" }
Remove-Item -LiteralPath $stageParent -Recurse -Force -ErrorAction SilentlyContinue

$sha = Get-Sha256Hex $OutFile
Say "已產出對應原始碼包：$OutFile (sha256=$sha)"
# §REVIEW-1215 R034：離線建置時 Build-OpenComposite.ps1 會用 pins 的 opencomposite.source_archive_sha256 驗證此壓縮檔
Say "請把 sha256=$sha 填入 vr_pkg_pins.json 的 opencomposite.source_archive_sha256 以供離線驗證"
Say "上傳至永久 tag 的指令："
Say "  gh release create $($oc.source_tag) `"$OutFile`" --title `"OpenComposite Source ($commit12)`" --notes `"Corresponding GPL-3.0 source for OpenComposite ($($oc.oc_version)) shipped with VipleStream Server.`""
