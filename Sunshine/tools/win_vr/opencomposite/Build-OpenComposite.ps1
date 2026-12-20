# ============================================================================
# Build-OpenComposite.ps1
# 從固定上游 commit＋本地 patch＋子模組＋atlbase_shim 以 MSVC (/MT) 建置
# OpenComposite (vrclient_x64.dll)，依輸入雜湊快取於 CacheDir，並驗證匯出、
# CRT 與本機路徑清理。
#
# 注意：本檔必須存成 UTF-8 含 BOM（PowerShell 5.1 會以 cp950 讀無 BOM 的檔）。
# ============================================================================
param(
    [string]$SunshineDir = '',
    [string]$CacheDir = '',
    [string]$OfflineDir = '',
    [switch]$Force
)

$ErrorActionPreference = 'Stop'

function Fail([string]$msg) {
    Write-Host ''
    Write-Host "[OC-BUILD] [ERROR] $msg" -ForegroundColor Red
    exit 1
}

function Say([string]$msg) {
    Write-Host "[OC-BUILD] $msg"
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

function Get-StringSha256Hex([string]$text) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $bytes = $sha.ComputeHash([System.Text.Encoding]::UTF8.GetBytes($text))
    } finally {
        $sha.Dispose()
    }
    return (($bytes | ForEach-Object { $_.ToString('x2') }) -join '')
}

function Find-Python3 {
    $candidates = @()
    foreach ($name in @('python3', 'python', 'py')) {
        $cmds = @(Get-Command $name -All -ErrorAction SilentlyContinue)
        foreach ($c in $cmds) {
            if ($c.Source -and ($c.Source -notlike '*\WindowsApps\*')) {
                $candidates += $c.Source
            }
        }
    }
    $localPy = Get-ChildItem -Path "$env:LOCALAPPDATA\Programs\Python\Python3*\python.exe" -ErrorAction SilentlyContinue | Sort-Object FullName -Descending
    foreach ($p in $localPy) { $candidates += $p.FullName }
    if (Test-Path -LiteralPath 'C:\msys64\ucrt64\bin\python3.exe') { $candidates += 'C:\msys64\ucrt64\bin\python3.exe' }

    foreach ($exe in ($candidates | Select-Object -Unique)) {
        try {
            & $exe -c "import sys; sys.exit(0 if sys.version_info >= (3, 8) else 1)" 2>$null
            if ($LASTEXITCODE -eq 0) { return $exe }
        } catch {}
    }
    Fail '找不到 Python 3.8+（OpenComposite split_headers.py 需要）'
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
    if (Test-Path -LiteralPath $destDir) {
        Remove-Item -LiteralPath $destDir -Recurse -Force
    }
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

function Find-MsvcTool([string]$exeName, [string]$vsPath) {
    $cmd = Get-Command $exeName -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    if ($vsPath) {
        $cmkRoot = Join-Path $vsPath 'Common7\IDE\CommonExtensions\Microsoft\CMake'
        $candidates = @(
            (Join-Path $cmkRoot "CMake\bin\$exeName"),
            (Join-Path $cmkRoot "Ninja\$exeName")
        )
        foreach ($c in $candidates) {
            if (Test-Path -LiteralPath $c) { return $c }
        }
    }
    Fail "找不到 $exeName"
}

function Test-OcBinary([string]$dllPath, [string]$crtMode) {
    if (-not (Test-Path -LiteralPath $dllPath)) { Fail "找不到產物：$dllPath" }

    $hdr = & dumpbin.exe /nologo /headers $dllPath
    if ($LASTEXITCODE -ne 0) { Fail 'dumpbin /headers 失敗' }
    if (-not ($hdr | Select-String -SimpleMatch 'machine (x64)')) { Fail 'vrclient_x64.dll 不是 x64' }

    $exp = & dumpbin.exe /nologo /exports $dllPath
    if ($LASTEXITCODE -ne 0) { Fail 'dumpbin /exports 失敗' }
    $exports = New-Object System.Collections.Generic.List[string]
    $inTable = $false
    foreach ($l in $exp) {
        if ($l -match '^\s+ordinal\s+hint\s+RVA\s+name') { $inTable = $true; continue }
        if ($inTable) {
            if ($l -match '^\s*Summary\s*$') { break }
            if ($l -match '^\s+\d+\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+(\S+)') { $exports.Add($matches[1]) }
        }
    }
    foreach ($req in @('VRClientCoreFactory', 'HmdSystemFactory')) {
        if (-not ($exports -contains $req)) {
            Fail "vrclient_x64.dll 缺少匯出：$req（實際：$($exports -join ', ')）"
        }
    }

    $dep = & dumpbin.exe /nologo /dependents $dllPath
    if ($LASTEXITCODE -ne 0) { Fail 'dumpbin /dependents 失敗' }
    $deps = New-Object System.Collections.Generic.List[string]
    $inDep = $false
    foreach ($l in $dep) {
        if ($l -match 'Image has the following dependencies') { $inDep = $true; continue }
        if ($inDep) {
            if ($l -match '^\s*Summary\s*$' -or $l -match 'delay load') { break }
            $t = $l.Trim()
            if ($t -ne '') { $deps.Add($t) }
        }
    }
    if ($crtMode -eq 'MultiThreaded') {
        foreach ($d in $deps) {
            if ($d -imatch '^(MSVCP140|VCRUNTIME140|api-ms-win-crt-)') {
                Fail "vrclient_x64.dll 仍動態匯入 CRT：$d（應為靜態 /MT）"
            }
        }
    }

    # 掃描本機路徑洩漏（ASCII / UTF-16LE）
    $rawBytes = [System.IO.File]::ReadAllBytes($dllPath)
    $ascii = [System.Text.Encoding]::GetEncoding(28591).GetString($rawBytes)
    $utf16 = [System.Text.Encoding]::Unicode.GetString($rawBytes)
    $leakPatterns = @('C:\Users', 'C:/Users', '\Mission\', '/Mission/', 'VipleStream\Sunshine', 'VipleStream/Sunshine', 'VipleStream\temp', 'VipleStream/temp', 'C:\msys64', 'C:/msys64')
    # 「D:/」只有三個位元組，在 6 MB 的機器碼裡會碰巧出現；後面至少接四個路徑字元才算路徑
    foreach ($text in @($ascii, $utf16)) {
        if ($text -imatch 'D:[\\/][A-Za-z0-9_ .\-\\/]{4,}') {
            Fail "vrclient_x64.dll 內含本機路徑字串：$($Matches[0])"
        }
    }
    foreach ($pattern in $leakPatterns) {
        if ($ascii.IndexOf($pattern, [System.StringComparison]::OrdinalIgnoreCase) -ge 0 -or
            $utf16.IndexOf($pattern, [System.StringComparison]::OrdinalIgnoreCase) -ge 0) {
            Fail "vrclient_x64.dll 內含本機路徑字串：$pattern"
        }
    }
    Say "PE 檢查通過：exports=$($exports -join ',') dependents=$($deps -join ',')"
}

# ── 主流程 ──────────────────────────────────────────────────────────────────
if ([string]::IsNullOrWhiteSpace($SunshineDir)) {
    $SunshineDir = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
} else {
    $SunshineDir = (Resolve-Path -LiteralPath $SunshineDir).Path
}
$RepoRoot = (Resolve-Path (Join-Path $SunshineDir '..')).Path

if ([string]::IsNullOrWhiteSpace($CacheDir)) {
    $CacheDir = Join-Path $SunshineDir 'build_mingw\_deps\opencomposite'
}
New-Item -ItemType Directory -Force -Path $CacheDir | Out-Null

$pinsPath = Join-Path $SunshineDir 'tools\win_vr\vr_pkg_pins.json'
if (-not (Test-Path -LiteralPath $pinsPath)) { Fail "找不到 pins：$pinsPath" }
$pins = Get-Content -LiteralPath $pinsPath -Raw -Encoding UTF8 | ConvertFrom-Json
$oc = $pins.opencomposite

$patchPath = Join-Path $RepoRoot ($oc.patch.Replace('/', '\'))
if (-not (Test-Path -LiteralPath $patchPath)) { Fail "找不到 patch：$patchPath" }
$shimDir = Join-Path $PSScriptRoot 'atlbase_shim'
$shimHeader = Join-Path $shimDir 'atlbase.h'
if (-not (Test-Path -LiteralPath $shimHeader)) { Fail "找不到 atlbase_shim：$shimHeader" }

if ([string]::IsNullOrWhiteSpace($env:VULKAN_SDK)) {
    Fail '沒有 VULKAN_SDK 環境變數（需要 Vulkan SDK）'
}
$vkSdk = $env:VULKAN_SDK.TrimEnd('\', '/')
if (-not (Test-Path -LiteralPath (Join-Path $vkSdk 'Include\vulkan\vulkan.h')) -or
    -not (Test-Path -LiteralPath (Join-Path $vkSdk 'Lib\vulkan-1.lib'))) {
    Fail "VULKAN_SDK 不完整：$vkSdk"
}

$importVcVars = Join-Path $SunshineDir 'src\platform\windows\steamvr_driver\Import-VcVars.ps1'
try {
    $vc = & $importVcVars
} catch {
    Fail $_.Exception.Message
}
$vcToolsVer = if ($env:VCToolsVersion) { $env:VCToolsVersion } else { 'unknown' }
$vkVerFile = Split-Path $vkSdk -Leaf

$ocJsonCanon = ($oc | ConvertTo-Json -Depth 10 -Compress)
$keyInput = @(
    $ocJsonCanon,
    (Get-Sha256Hex $patchPath),
    (Get-Sha256Hex $shimHeader),
    (Get-Sha256Hex $PSCommandPath),
    $vcToolsVer,
    $vkVerFile
) -join '|'
$fullKey = Get-StringSha256Hex $keyInput
$shortKey = $fullKey.Substring(0, 16)
$entryDir = Join-Path $CacheDir $shortKey
$entryDll = Join-Path $entryDir 'bin\vrclient_x64.dll'
$entryPdb = Join-Path $entryDir 'bin\vrclient_x64.pdb'
$buildJsonPath = Join-Path $entryDir 'build.json'

$licenseFiles = @('LICENSE.txt', 'LICENCE_BUILD_UTIL.txt', 'LICENCE_DEBUG_BREAK.txt', 'LICENSE_INIH.txt', 'LICENSE_OPENVR.txt')

if (-not $Force -and (Test-Path -LiteralPath $buildJsonPath) -and (Test-Path -LiteralPath $entryDll)) {
    try {
        $meta = Get-Content -LiteralPath $buildJsonPath -Raw -Encoding UTF8 | ConvertFrom-Json
        $allLic = $true
        foreach ($lf in $licenseFiles) {
            if (-not (Test-Path -LiteralPath (Join-Path $entryDir $lf))) { $allLic = $false; break }
        }
        if ($meta.key -eq $fullKey -and $allLic) {
            # §REVIEW-1215 R034：快取命中也要比對 DLL 雜湊並重跑二進位檢查，避免回傳損壞或被替換的 DLL
            if ((Get-Sha256Hex $entryDll) -ne $meta.dll_sha256) {
                Say "快取 DLL 雜湊不符，重建 ($shortKey)"
            } else {
                Test-OcBinary $entryDll $oc.crt
                Say "命中快取 ($shortKey)：$entryDll"
                return [pscustomobject]@{
                    CacheEntry = $entryDir
                    Dll        = $entryDll
                    Pdb        = $entryPdb
                    BuildJson  = $buildJsonPath
                    Key        = $fullKey
                    ShortKey   = $shortKey
                    Cached     = $true
                }
            }
        }
    } catch {}
}

$gitExe = (Get-Command git.exe -ErrorAction SilentlyContinue).Source
if (-not $gitExe) { Fail '找不到 git.exe' }
$cmakeExe = Find-MsvcTool 'cmake.exe' $vc.VsPath
$ninjaExe = Find-MsvcTool 'ninja.exe' $vc.VsPath
$pythonExe = Find-Python3

$dlDir = Join-Path $CacheDir 'downloads'
New-Item -ItemType Directory -Force -Path $dlDir | Out-Null

$workDir = Join-Path $CacheDir "work_$shortKey"
if (Test-Path -LiteralPath $workDir) { Remove-Item -LiteralPath $workDir -Recurse -Force }
$srcDir = Join-Path $workDir 'src'
$buildDir = Join-Path $workDir 'build'
New-Item -ItemType Directory -Force -Path $workDir | Out-Null

# 取得 OpenOVR 上游原始碼
$cloned = $false
# §REVIEW-1215 R034：指定 -OfflineDir 即為離線模式，驗雜湊且缺檔／結構不符直接失敗，不改連網 clone
$offlineMode = -not [string]::IsNullOrWhiteSpace($OfflineDir)
if ($offlineMode) {
    if (-not (Test-Path -LiteralPath $OfflineDir)) { Fail "找不到 OfflineDir：$OfflineDir" }
    $offlineSrc = Join-Path $OfflineDir $oc.source_archive
    if (-not (Test-Path -LiteralPath $offlineSrc)) { Fail "離線包缺少原始碼壓縮檔：$offlineSrc" }
    $wantSrcSha = $oc.source_archive_sha256
    if ([string]::IsNullOrWhiteSpace($wantSrcSha)) {
        Fail 'vr_pkg_pins.json 缺少 opencomposite.source_archive_sha256，無法驗證離線原始碼包'
    }
    $gotSrcSha = Get-Sha256Hex $offlineSrc
    if ($gotSrcSha -ne $wantSrcSha.ToLowerInvariant()) {
        Fail "離線原始碼包 sha256 不符（$offlineSrc）：預期 $wantSrcSha，實際 $gotSrcSha"
    }
    Say "從離線包解開原始碼：$offlineSrc"
    $ext = Join-Path $workDir 'offline_ext'
    New-Item -ItemType Directory -Force -Path $ext | Out-Null
    $sysTar = Join-Path $env:SystemRoot 'System32\tar.exe'
    $tarExe = if (Test-Path -LiteralPath $sysTar) { $sysTar } else { 'tar.exe' }
    & $tarExe -xzf $offlineSrc -C $ext
    if ($LASTEXITCODE -ne 0) { Fail '解壓離線原始碼包失敗' }
    # §REVIEW-1215 SV-R034：不修——目前 -OfflineDir 一定失敗：pins 沒有 source_archive_sha256，Export 的包裡也只有已套 patch 的
    # opencomposite-patched、沒有 upstream_raw。要修得先定離線包的佈局（改這裡接受已套 patch 的樹、跳過子模組／標頭／git apply，
    # 或改 Export 多放一份未套 patch 的樹）並把雜湊填進 pins（會改快取 key、重建一次）；這是離線包格式的決定，而且要跑完整的離線建置才驗得了
    $cand = @(Get-ChildItem -LiteralPath $ext -Recurse -Directory -Filter 'upstream_raw' | Select-Object -First 1)
    if ($cand.Count -ne 1) {
        Fail "離線原始碼包結構不符預期（找不到 upstream_raw）：$offlineSrc"
    }
    Move-Item -LiteralPath $cand[0].FullName -Destination $srcDir -Force
    $cloned = $true
    Remove-Item -LiteralPath $ext -Recurse -Force -ErrorAction SilentlyContinue
}
if (-not $cloned) {
    if ($offlineMode) { Fail '離線模式未取得 OpenOVR 原始碼' }
    Say "clone OpenOVR ($($oc.commit.Substring(0, 12)))"
    & $gitExe clone --filter=blob:none --no-checkout $oc.upstream $srcDir
    if ($LASTEXITCODE -ne 0) { Fail 'git clone OpenOVR 失敗' }
    & $gitExe -C $srcDir checkout --detach $oc.commit
    if ($LASTEXITCODE -ne 0) { Fail "git checkout $($oc.commit) 失敗" }
    $head = (& $gitExe -C $srcDir rev-parse HEAD).Trim()
    if ($head -ne $oc.commit) { Fail "HEAD 不符預期：預期 $($oc.commit)，實際 $head" }
}

# 子模組（依 pin 的 archive_sha256 下載驗證）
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
    # §REVIEW-1215 R034：離線模式下子模組也必須來自離線包，不可 fallback 下載
    Download-VerifiedFile $subInfo.archive_url $tarPath $subInfo.archive_sha256 $offlineSub -OfflineRequired:$offlineMode
    Extract-GitHubArchive $tarPath (Join-Path $srcDir ($subRel.Replace('/', '\')))
}

# OpenVR 2.12.14 標頭
$ovrHdrInfo = $oc.openvr_header
$ovrDl = Join-Path $dlDir 'openvr-2.12.14.h'
$ovrOffline = if ($OfflineDir) { Join-Path $OfflineDir 'openvr-2.12.14.h' } else { '' }
# §REVIEW-1215 R034：離線模式下 OpenVR 標頭缺檔直接失敗，不改走網路
Download-VerifiedFile $ovrHdrInfo.url $ovrDl $ovrHdrInfo.sha256 $ovrOffline -OfflineRequired:$offlineMode
$ovrDest = Join-Path $srcDir ($ovrHdrInfo.dest.Replace('/', '\'))
New-Item -ItemType Directory -Force -Path (Split-Path $ovrDest -Parent) | Out-Null
Copy-Item -LiteralPath $ovrDl -Destination $ovrDest -Force

# 套用我們的 patch
Say "套用 patch：$($oc.patch)"
& $gitExe -C $srcDir apply --check $patchPath
if ($LASTEXITCODE -ne 0) { Fail 'opencomposite.patch --check 失敗' }
& $gitExe -C $srcDir apply $patchPath
if ($LASTEXITCODE -ne 0) { Fail 'opencomposite.patch 套用失敗' }

# Vulkan SDK 檔案放到 libs/vulkan（同 oc_src CMakeLists.txt 預期）
$vkDestInc = Join-Path $srcDir 'libs\vulkan\Include'
$vkDestLib = Join-Path $srcDir 'libs\vulkan\Lib'
New-Item -ItemType Directory -Force -Path $vkDestInc, $vkDestLib | Out-Null
Copy-Item -Path (Join-Path $vkSdk 'Include\*') -Destination $vkDestInc -Recurse -Force
Copy-Item -LiteralPath (Join-Path $vkSdk 'Lib\vulkan-1.lib') -Destination (Join-Path $vkDestLib 'vulkan-1.lib') -Force

# CMake + Ninja 建置（/MT、/Brepro、/PDBALTPATH、/d1trimfile 去本機路徑）
$srcFwd = $srcDir.Replace('\', '/')
$srcBck = $srcDir.Replace('/', '\')
$bldFwd = $buildDir.Replace('\', '/')
$bldBck = $buildDir.Replace('/', '\')
$repoBck = $RepoRoot.Replace('/', '\')
$repoFwd = $RepoRoot.Replace('\', '/')
$trimFlags = @(
    "/d1trimfile:$srcBck\",
    "/d1trimfile:$srcFwd/",
    "/d1trimfile:$bldBck\",
    "/d1trimfile:$bldFwd/",
    "/d1trimfile:$repoBck\",
    "/d1trimfile:$repoFwd/"
) -join ' '

$cFlags = "/DWIN32 /D_WINDOWS /Brepro $trimFlags"
$cxxFlags = "/DWIN32 /D_WINDOWS /GR /EHsc /Brepro $trimFlags"
$linkFlags = '/machine:x64 /Brepro /PDBALTPATH:vrclient_x64.pdb'

$savedInclude = $env:INCLUDE
$savedPath = $env:PATH
try {
    $env:INCLUDE = "$shimDir;$savedInclude"
    $pyDir = Split-Path $pythonExe -Parent
    $ninjaDir = Split-Path $ninjaExe -Parent
    $env:PATH = "$ninjaDir;$pyDir;$savedPath"

    Say "設定 CMake（CRT=$($oc.crt), OC_VERSION=$($oc.oc_version)）..."
    & $cmakeExe -S $srcDir -B $buildDir -G Ninja `
        "-DCMAKE_MAKE_PROGRAM=$ninjaExe" `
        "-DPython3_EXECUTABLE=$pythonExe" `
        "-DPYTHON_EXECUTABLE=$pythonExe" `
        '-DCMAKE_BUILD_TYPE=RelWithDebInfo' `
        "-DOC_VERSION=$($oc.oc_version)" `
        "-DCMAKE_MSVC_RUNTIME_LIBRARY=$($oc.crt)" `
        "-DCMAKE_C_FLAGS=$cFlags" `
        "-DCMAKE_CXX_FLAGS=$cxxFlags" `
        "-DCMAKE_SHARED_LINKER_FLAGS=$linkFlags"
    if ($LASTEXITCODE -ne 0) { Fail 'CMake configure 失敗' }

    Say '建置 OCOVR...'
    & $cmakeExe --build $buildDir --target OCOVR
    if ($LASTEXITCODE -ne 0) { Fail 'CMake build OCOVR 失敗' }
} finally {
    $env:INCLUDE = $savedInclude
    $env:PATH = $savedPath
}

$builtDll = Join-Path $buildDir 'bin\vrclient_x64.dll'
$builtPdb = Join-Path $buildDir 'bin\vrclient_x64.pdb'
Test-OcBinary $builtDll $oc.crt

# 原子寫入快取項目
$stageEntry = "$entryDir.staging"
if (Test-Path -LiteralPath $stageEntry) { Remove-Item -LiteralPath $stageEntry -Recurse -Force }
New-Item -ItemType Directory -Force -Path (Join-Path $stageEntry 'bin') | Out-Null
Copy-Item -LiteralPath $builtDll -Destination (Join-Path $stageEntry 'bin\vrclient_x64.dll') -Force
if (Test-Path -LiteralPath $builtPdb) {
    Copy-Item -LiteralPath $builtPdb -Destination (Join-Path $stageEntry 'bin\vrclient_x64.pdb') -Force
}
foreach ($lf in $licenseFiles) {
    $srcLic = Join-Path $srcDir $lf
    if (-not (Test-Path -LiteralPath $srcLic)) { Fail "OpenComposite 原始碼缺少授權檔：$srcLic" }
    Copy-Item -LiteralPath $srcLic -Destination (Join-Path $stageEntry $lf) -Force
}

$metaObj = [ordered]@{
    key            = $fullKey
    short_key      = $shortKey
    oc_version     = $oc.oc_version
    commit         = $oc.commit
    crt            = $oc.crt
    vc_tools       = $vcToolsVer
    vulkan_sdk     = $vkVerFile
    dll_sha256     = (Get-Sha256Hex $builtDll)
    built_utc      = [DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ')
}
$utf8NoBom = New-Object System.Text.UTF8Encoding $false
[System.IO.File]::WriteAllText((Join-Path $stageEntry 'build.json'), ($metaObj | ConvertTo-Json -Depth 5), $utf8NoBom)

if (Test-Path -LiteralPath $entryDir) { Remove-Item -LiteralPath $entryDir -Recurse -Force }
Move-Item -LiteralPath $stageEntry -Destination $entryDir -Force
Remove-Item -LiteralPath $workDir -Recurse -Force -ErrorAction SilentlyContinue

Say "完成並快取於 $entryDir"
return [pscustomobject]@{
    CacheEntry = $entryDir
    Dll        = $entryDll
    Pdb        = $entryPdb
    BuildJson  = $buildJsonPath
    Key        = $fullKey
    ShortKey   = $shortKey
    Cached     = $false
}
