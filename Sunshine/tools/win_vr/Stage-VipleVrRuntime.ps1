# ============================================================================
# Stage-VipleVrRuntime.ps1
# Windows 雙顯卡 VR 加速（異色瞳）隨附檔的收集、剝除、檢查、授權與封裝腳本。
# 對應規格：temp/agents/1210/winpack/spec.md §4.6、§4.12、§4.14
#
# 三個階段：
#   -Phase stage       收集 build_mingw\vr\、PTX、OpenComposite，剝除除錯段，
#                      做新鮮度／FileVersion／build id／PE／PTX／路徑／授權檢查。
#   -Phase seal        簽章完成後產生 vr\viple-vr.sha256 與 vr\viple-vr.version。
#   -Phase verify-zip  核對已產出的 Server zip 內 vr\ 完整且與清單／版號一致。
#
# 注意：本檔必須存成 UTF-8 含 BOM（PowerShell 5.1 會以 cp950 讀無 BOM 的檔）。
# ============================================================================
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('stage', 'seal', 'verify-zip')]
    [string]$Phase,

    [string]$SunshineDir = '',
    [string]$BuildDir = '',
    [string]$OutDir = '',
    [string]$DebugOutDir = '',
    [string]$ExpectVersion = '',
    [string]$Zip = '',
    [string]$OfflineDir = '',
    [switch]$AllowIncomplete
)

$ErrorActionPreference = 'Stop'

function Fail([string]$msg) {
    Write-Host ''
    Write-Host "[VR-PKG] [ERROR] $msg" -ForegroundColor Red
    exit 1
}

function Say([string]$msg) {
    Write-Host "[VR-PKG] $msg"
}

function Warn([string]$msg) {
    Write-Host "[VR-PKG] [WARN] $msg" -ForegroundColor Yellow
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

function Get-BytesSha256Hex([byte[]]$data) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $bytes = $sha.ComputeHash($data)
    } finally {
        $sha.Dispose()
    }
    return (($bytes | ForEach-Object { $_.ToString('x2') }) -join '')
}

function Get-EmbeddedBuildId([string]$path) {
    $ascii = [System.Text.Encoding]::GetEncoding(28591).GetString([System.IO.File]::ReadAllBytes($path))
    $m = [regex]::Match($ascii, 'VIPLE_BID:([0-9a-f]{12}(?:-dirty)?|unknown)')
    if ($m.Success) { return $m.Groups[1].Value }
    return 'none'
}

function Get-GitBuildId([string]$sunshineDir, [string[]]$bidPaths) {
    $git = Get-Command git.exe -ErrorAction SilentlyContinue
    if (-not $git) { return 'unknown' }
    $oldEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $head = (& $git.Source -C $sunshineDir log -1 --format=%H -- @bidPaths 2>$null | Out-String).Trim()
        if ($LASTEXITCODE -eq 0 -and $head -match '^[0-9a-fA-F]{12}') {
            $hex12 = $head.Substring(0, 12).ToLowerInvariant()
            $por = & $git.Source -C $sunshineDir status --porcelain --untracked-files=no --ignore-submodules=all -- @bidPaths 2>$null
            $dirty = ($LASTEXITCODE -eq 0) -and -not [string]::IsNullOrWhiteSpace(($por | Out-String))
            if ($dirty) { return "$hex12-dirty" }
            return $hex12
        }
    } finally {
        $ErrorActionPreference = $oldEap
    }
    return 'unknown'
}

# §REVIEW-1215 R034：遞迴刪除前先確認輸出目錄安全，拒絕磁碟根、受保護目錄與其祖先，且限制在 repo\temp\*\vr
function Assert-SafeStageOutputDir([string]$dirPath, [string]$label, [string]$repoRoot, [string]$sunshineDir, [string]$buildDir) {
    if ([string]::IsNullOrWhiteSpace($dirPath)) { Fail "必須指定 $label" }
    if (-not [System.IO.Path]::IsPathRooted($dirPath)) {
        $dirPath = Join-Path (Get-Location).ProviderPath $dirPath
    }
    $full = [System.IO.Path]::GetFullPath($dirPath)
    $root = [System.IO.Path]::GetPathRoot($full)
    $candidate = $full.TrimEnd([char[]]@('\', '/'))
    if ($candidate -ieq $root.TrimEnd([char[]]@('\', '/'))) {
        Fail "$label 不可為磁碟根目錄：$full"
    }
    foreach ($p in @($repoRoot, $sunshineDir, $buildDir, $PSScriptRoot)) {
        if ([string]::IsNullOrWhiteSpace($p)) { continue }
        $q = ([System.IO.Path]::GetFullPath($p)).TrimEnd([char[]]@('\', '/'))
        if ($candidate -ieq $q -or $q.StartsWith($candidate + '\', [System.StringComparison]::OrdinalIgnoreCase)) {
            Fail "$label 不可為受保護目錄本身或其上層目錄：$full"
        }
    }
    $tempRoot = ([System.IO.Path]::GetFullPath((Join-Path $repoRoot 'temp'))).TrimEnd([char[]]@('\', '/'))
    if (-not $candidate.StartsWith($tempRoot + '\', [System.StringComparison]::OrdinalIgnoreCase)) {
        Fail "$label 必須位於 repo 的 temp 輸出樹下：$full"
    }
    if ((Split-Path $candidate -Leaf) -ine 'vr') {
        Fail "$label 目錄名稱必須是 vr：$full"
    }
    return $full
}

function Test-NoLocalPaths([string]$path, [string]$label) {
    $rawBytes = [System.IO.File]::ReadAllBytes($path)
    $ascii = [System.Text.Encoding]::GetEncoding(28591).GetString($rawBytes)
    $utf16 = [System.Text.Encoding]::Unicode.GetString($rawBytes)
    $leakPatterns = @('C:\Users', 'C:/Users', '\Mission\', '/Mission/', 'VipleStream\Sunshine', 'VipleStream/Sunshine', 'VipleStream\temp', 'VipleStream/temp', 'C:\msys64', 'C:/msys64')
    foreach ($pattern in $leakPatterns) {
        if ($ascii.IndexOf($pattern, [System.StringComparison]::OrdinalIgnoreCase) -ge 0 -or
            $utf16.IndexOf($pattern, [System.StringComparison]::OrdinalIgnoreCase) -ge 0) {
            Fail "$label 內含本機路徑字串：$pattern"
        }
    }
    # 「D:\」「D:/」只有三個位元組，在幾 MB 的機器碼裡會碰巧出現（2.1.71 的 vrclient_x64.dll：lea rcx,[rip+0x2F3A64] 的位移
    # 就是 64 3A 2F＝"d:/"），所以後面至少接四個路徑字元才算路徑（跟 Build-OpenComposite.ps1 同一條規則）。
    # 放行 MSYS2 預編 CRT 既有的 D:/W/B/src/mingw-w64/
    foreach ($txt in @($ascii, $utf16)) {
        if ($txt -match '(?i)D:[\\/](?!W/B/src/mingw-w64/)[A-Za-z0-9_ .\-\\/]{4,}') {
            Fail "$label 內含本機路徑字串：$($matches[0])"
        }
    }
}

function Get-PeInfo([string]$dllPath) {
    $hdr = & dumpbin.exe /nologo /headers $dllPath
    if ($LASTEXITCODE -ne 0) { Fail "dumpbin /headers 失敗：$dllPath" }
    $isX64 = [bool]($hdr | Select-String -SimpleMatch 'machine (x64)')
    $hasDebugSect = $false
    foreach ($line in $hdr) {
        if ($line -match 'name\s+\(\.debug_' -or $line -match '^\s*\.debug_') { $hasDebugSect = $true; break }
    }

    $exp = & dumpbin.exe /nologo /exports $dllPath
    if ($LASTEXITCODE -ne 0) { Fail "dumpbin /exports 失敗：$dllPath" }
    $exports = New-Object System.Collections.Generic.List[string]
    $inExp = $false
    foreach ($l in $exp) {
        if ($l -match '^\s+ordinal\s+hint\s+RVA\s+name') { $inExp = $true; continue }
        if ($inExp) {
            if ($l -match '^\s*Summary\s*$') { break }
            if ($l -match '^\s+\d+\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+(\S+)') { $exports.Add($matches[1]) }
        }
    }

    $dep = & dumpbin.exe /nologo /dependents $dllPath
    if ($LASTEXITCODE -ne 0) { Fail "dumpbin /dependents 失敗：$dllPath" }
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

    return [pscustomobject]@{
        IsX64        = $isX64
        HasDebugSect = $hasDebugSect
        Exports      = $exports.ToArray()
        Dependents   = $deps.ToArray()
    }
}

function Test-WhitelistMatch([string]$name, [string[]]$patterns) {
    foreach ($pat in $patterns) {
        if ($name -ilike $pat) { return $true }
    }
    return $false
}

function Get-CmakeCacheStrip([string]$buildDir) {
    $cache = Join-Path $buildDir 'CMakeCache.txt'
    if (Test-Path -LiteralPath $cache) {
        foreach ($line in (Get-Content -LiteralPath $cache -Encoding UTF8)) {
            if ($line -match '^CMAKE_STRIP:FILEPATH=(.+)$') {
                $p = $matches[1].Trim()
                if (Test-Path -LiteralPath $p) { return $p }
            }
        }
    }
    $fallback = 'C:\msys64\ucrt64\bin\strip.exe'
    if (Test-Path -LiteralPath $fallback) { return $fallback }
    Fail "找不到 strip.exe（CMakeCache.txt 無 CMAKE_STRIP，且 $fallback 不存在）"
}

$RequiredRelPaths = @(
    'viple_openxr.dll',
    'viple_openxr.json',
    'VkLayer_viple_dualgpu.dll',
    'vr_bgra_to_nv12.ptx',
    'LICENSE',
    'THIRD_PARTY_NOTICES.md',
    'opencomposite/bin/vrclient_x64.dll',
    'opencomposite/LICENSE.txt',
    'opencomposite/LICENCE_BUILD_UTIL.txt',
    'opencomposite/LICENCE_DEBUG_BREAK.txt',
    'opencomposite/LICENSE_INIH.txt',
    'opencomposite/LICENSE_OPENVR.txt',
    'opencomposite/SOURCE.txt',
    'dxvk/d3d11.dll',
    'dxvk/dxgi.dll',
    'dxvk/LICENSE',
    'dxvk/SOURCE.txt'
)

# ── verify-zip 階段 ──────────────────────────────────────────────────────────
if ($Phase -eq 'verify-zip') {
    if ([string]::IsNullOrWhiteSpace($Zip) -or -not (Test-Path -LiteralPath $Zip)) {
        Fail "找不到 Zip：$Zip"
    }
    if ($ExpectVersion -and ($ExpectVersion -notmatch '^\d+\.\d+\.\d+$')) {
        Fail "ExpectVersion 格式錯誤：$ExpectVersion"
    }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $za = [System.IO.Compression.ZipFile]::OpenRead((Resolve-Path -LiteralPath $Zip).Path)
    try {
        # §REVIEW-1215 R034：改用 Ordinal（大小寫敏感）字典並拒絕重複項目，避免同路徑大小寫不同被當成同一筆
        $entryMap = [System.Collections.Generic.Dictionary[string,object]]::new([System.StringComparer]::Ordinal)
        foreach ($e in $za.Entries) {
            if (-not $e.Name) { continue }
            $norm = $e.FullName.Replace('\', '/')
            if ($entryMap.ContainsKey($norm)) { Fail "zip 含重複項目：$norm" }
            $entryMap[$norm] = $e
        }

        function Read-ZipEntryBytes($entry) {
            $s = $entry.Open()
            try {
                $ms = New-Object System.IO.MemoryStream
                try {
                    $s.CopyTo($ms)
                    return ,$ms.ToArray()
                } finally {
                    $ms.Dispose()
                }
            } finally {
                $s.Dispose()
            }
        }

        if (-not $entryMap.ContainsKey('vr/viple-vr.version')) { Fail 'zip 缺少 vr/viple-vr.version' }
        if (-not $entryMap.ContainsKey('vr/viple-vr.sha256')) { Fail 'zip 缺少 vr/viple-vr.sha256' }

        $verText = [System.Text.Encoding]::ASCII.GetString((Read-ZipEntryBytes $entryMap['vr/viple-vr.version'])).Trim()
        if ($verText -notmatch '^(\d+\.\d+\.\d+)-h([0-9a-f]{8})$') {
            Fail "zip 內 vr/viple-vr.version 不合法或為 incomplete：$verText"
        }
        $zipVer = $matches[1]
        $zipHash8 = $matches[2]
        if ($ExpectVersion -and $zipVer -ne $ExpectVersion) {
            Fail "zip 內 vr/viple-vr.version 版號不符：預期 $ExpectVersion，實際 $zipVer"
        }

        $manifestBytes = Read-ZipEntryBytes $entryMap['vr/viple-vr.sha256']
        $manifestHash8 = (Get-BytesSha256Hex $manifestBytes).Substring(0, 8)
        if ($manifestHash8 -ne $zipHash8) {
            Fail "vr/viple-vr.sha256 雜湊前 8 碼 ($manifestHash8) 與 viple-vr.version ($zipHash8) 不符"
        }

        $manifestLines = [System.Text.Encoding]::ASCII.GetString($manifestBytes) -split "`n"
        $manifestMap = [System.Collections.Generic.Dictionary[string,bool]]::new([System.StringComparer]::Ordinal)
        foreach ($rawLine in $manifestLines) {
            $line = $rawLine.TrimEnd("`r")
            if ([string]::IsNullOrWhiteSpace($line)) { continue }
            # §REVIEW-1215 R034：改用大小寫敏感的 -cmatch，並拒絕含空片段／.／.. 的 vr/ 相對路徑
            if ($line -cnotmatch '^([0-9a-f]{64})  (vr/[A-Za-z0-9_.\-/]+)$') {
                Fail "vr/viple-vr.sha256 格式錯誤：$line"
            }
            $expectedHash = $matches[1]
            $rel = $matches[2]
            $segs = $rel.Split('/')
            $badSeg = $false
            foreach ($seg in $segs) {
                if ($seg -eq '' -or $seg -eq '.' -or $seg -eq '..') { $badSeg = $true; break }
            }
            if ($segs.Count -lt 2 -or $segs[0] -cne 'vr' -or $badSeg) {
                Fail "vr/viple-vr.sha256 路徑不合法：$rel"
            }
            if (-not $entryMap.ContainsKey($rel)) {
                Fail "zip 缺少清單中的檔案：$rel"
            }
            $gotHash = Get-BytesSha256Hex (Read-ZipEntryBytes $entryMap[$rel])
            if ($gotHash -ne $expectedHash) {
                Fail "zip 內檔案雜湊不符：$rel (預期 $expectedHash，實際 $gotHash)"
            }
            $manifestMap[$rel] = $true
        }

        # §REVIEW-1215 R034：反向核對 zip 內所有 vr/ 檔案都必須在清單內（前綴不分大小寫以防 Windows 大小寫不敏感），拒絕夾帶未列管檔案
        foreach ($k in @($entryMap.Keys)) {
            if (-not $k.StartsWith('vr/', [System.StringComparison]::OrdinalIgnoreCase)) { continue }
            if ($k -ceq 'vr/viple-vr.sha256' -or $k -ceq 'vr/viple-vr.version') { continue }
            if (-not $manifestMap.ContainsKey($k)) {
                Fail "zip 內含清單外的 vr/ 檔案：$k"
            }
        }

        foreach ($req in $RequiredRelPaths) {
            $full = "vr/$req"
            if (-not $manifestMap.ContainsKey($full)) {
                Fail "vr/viple-vr.sha256 缺少必要檔案：$full"
            }
        }
        Say "verify-zip OK: $($manifestMap.Count) files, version=$verText"
    } finally {
        $za.Dispose()
    }
    exit 0
}

# ── stage 與 seal 共用檢查 ───────────────────────────────────────────────────
if ([string]::IsNullOrWhiteSpace($ExpectVersion) -or ($ExpectVersion -notmatch '^\d+\.\d+\.\d+$')) {
    Fail "ExpectVersion 格式錯誤：$ExpectVersion"
}
if ([string]::IsNullOrWhiteSpace($OutDir)) {
    Fail '必須指定 -OutDir'
}

if ([string]::IsNullOrWhiteSpace($SunshineDir)) {
    $SunshineDir = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
} else {
    $SunshineDir = (Resolve-Path -LiteralPath $SunshineDir).Path
}
$RepoRoot = (Resolve-Path (Join-Path $SunshineDir '..')).Path

$pinsPath = Join-Path $SunshineDir 'tools\win_vr\vr_pkg_pins.json'
if (-not (Test-Path -LiteralPath $pinsPath)) { Fail "找不到 pins：$pinsPath" }
$pins = Get-Content -LiteralPath $pinsPath -Raw -Encoding UTF8 | ConvertFrom-Json

# ── seal 階段 ────────────────────────────────────────────────────────────────
if ($Phase -eq 'seal') {
    if (-not (Test-Path -LiteralPath $OutDir)) { Fail "找不到 OutDir：$OutDir" }
    $OutDir = (Resolve-Path -LiteralPath $OutDir).Path

    $missing = New-Object System.Collections.Generic.List[string]
    foreach ($req in $RequiredRelPaths) {
        $p = Join-Path $OutDir ($req.Replace('/', '\'))
        if (-not (Test-Path -LiteralPath $p)) { $missing.Add($req) }
    }
    if ($missing.Count -gt 0 -and -not $AllowIncomplete) {
        Fail "seal 檢查失敗，缺少檔案：$($missing -join ', ')"
    }

    $rows = New-Object System.Collections.Generic.List[string]
    $files = @(Get-ChildItem -LiteralPath $OutDir -Recurse -File | Where-Object {
            $_.Name -ne 'viple-vr.sha256' -and $_.Name -ne 'viple-vr.version'
        } | ForEach-Object {
            $rel = $_.FullName.Substring($OutDir.Length + 1).Replace('\', '/')
            [pscustomobject]@{ Rel = $rel; Full = $_.FullName }
        } | Sort-Object -Property Rel -CaseSensitive)

    foreach ($f in $files) {
        $rows.Add("$(Get-Sha256Hex $f.Full)  vr/$($f.Rel)")
    }
    $manifest = Join-Path $OutDir 'viple-vr.sha256'
    $manifestBody = if ($rows.Count -gt 0) { ($rows -join "`n") + "`n" } else { '' }
    [System.IO.File]::WriteAllText($manifest, $manifestBody, [System.Text.Encoding]::ASCII)

    if ($missing.Count -gt 0) {
        $ver = "$ExpectVersion-incomplete"
        Warn "產物不完整（缺少：$($missing -join ', ')），寫入 $ver"
    } else {
        $hash8 = (Get-Sha256Hex $manifest).Substring(0, 8)
        $ver = "$ExpectVersion-h$hash8"
    }
    [System.IO.File]::WriteAllText((Join-Path $OutDir 'viple-vr.version'), "$ver`n", [System.Text.Encoding]::ASCII)
    Say "sealed $($files.Count) 個檔 -> $OutDir (version=$ver)"
    exit 0
}

# ── stage 階段 ───────────────────────────────────────────────────────────────
if ([string]::IsNullOrWhiteSpace($BuildDir)) {
    $BuildDir = Join-Path $SunshineDir 'build_mingw'
}
if (-not (Test-Path -LiteralPath $BuildDir)) { Fail "找不到 BuildDir：$BuildDir" }
$BuildDir = (Resolve-Path -LiteralPath $BuildDir).Path

# 核對 build_win.sh 的 OpenXR pin 與 vr_pkg_pins.json 一致
$rtScript = Join-Path $SunshineDir 'tools\linux_vr\runtime\build_win.sh'
$rtText = [System.IO.File]::ReadAllText($rtScript, [System.Text.Encoding]::UTF8)
$mOxrVer = [regex]::Match($rtText, '(?m)^\s*OPENXR_VER=([^\r\n]+)')
$mOxrSha = [regex]::Match($rtText, '(?m)^\s*OPENXR_SHA256=([0-9a-fA-F]{64})')
if (-not $mOxrVer.Success -or -not $mOxrSha.Success) {
    Fail "無法從 $rtScript 讀取 OPENXR_VER / OPENXR_SHA256"
}
if ($mOxrVer.Groups[1].Value.Trim() -ne $pins.openxr_headers.version -or
    $mOxrSha.Groups[1].Value.Trim().ToLowerInvariant() -ne $pins.openxr_headers.sha256) {
    Fail "runtime/build_win.sh 與 vr_pkg_pins.json 的 openxr_headers 不一致"
}

# 1. 重建 OutDir（與 DebugOutDir）
# §REVIEW-1215 R034：先驗證兩個輸出目錄再刪除，避免誤傳 -OutDir . 或磁碟根刪掉專案／磁碟
$OutDir = Assert-SafeStageOutputDir $OutDir 'OutDir' $RepoRoot $SunshineDir $BuildDir
$haveDebugOutDir = -not [string]::IsNullOrWhiteSpace($DebugOutDir)
if ($haveDebugOutDir) {
    $DebugOutDir = Assert-SafeStageOutputDir $DebugOutDir 'DebugOutDir' $RepoRoot $SunshineDir $BuildDir
    if ($DebugOutDir -ieq $OutDir) { Fail "OutDir 與 DebugOutDir 不可相同：$OutDir" }
}
if (Test-Path -LiteralPath $OutDir) { Remove-Item -LiteralPath $OutDir -Recurse -Force }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$OutDir = (Resolve-Path -LiteralPath $OutDir).Path

if ($haveDebugOutDir) {
    if (Test-Path -LiteralPath $DebugOutDir) { Remove-Item -LiteralPath $DebugOutDir -Recurse -Force }
    New-Item -ItemType Directory -Force -Path $DebugOutDir | Out-Null
}

$missing = New-Object System.Collections.Generic.List[string]
$buildVrDir = Join-Path $BuildDir 'vr'
$stripExe = Get-CmakeCacheStrip $BuildDir

# 載入 MSVC dumpbin
try {
    $null = & (Join-Path $SunshineDir 'src\platform\windows\steamvr_driver\Import-VcVars.ps1')
} catch {
    Fail $_.Exception.Message
}

# 檢查 runtime / layer 新鮮度與版本的共用函式
function Test-BuiltVrDll {
    param(
        [string]$DllPath,
        [string]$Label,
        [string[]]$SrcDirs,
        [string[]]$SrcExts,
        [string[]]$BidPaths
    )
    if (-not (Test-Path -LiteralPath $DllPath)) { return $false }
    $dllTime = (Get-Item -LiteralPath $DllPath).LastWriteTimeUtc
    foreach ($dir in $SrcDirs) {
        if (-not (Test-Path -LiteralPath $dir)) { continue }
        $files = Get-ChildItem -LiteralPath $dir -Recurse -File | Where-Object {
            ($_.FullName -notlike '*\build\*') -and ($SrcExts -contains $_.Extension.ToLowerInvariant())
        }
        foreach ($s in $files) {
            if ($s.LastWriteTimeUtc -gt $dllTime) {
                Fail "$Label 已過期：來源 $($s.Name) 比 DLL 新。請重新執行 build_sunshine.cmd（或 cmake --build build_mingw --target viple_vr_pkg --parallel 1）"
            }
        }
    }
    $vi = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($DllPath)
    $rawVer = "$($vi.FileMajorPart).$($vi.FileMinorPart).$($vi.FileBuildPart).$($vi.FilePrivatePart)"
    if ($rawVer -ne "$ExpectVersion.0") {
        Fail "$Label FileVersionRaw=$rawVer ≠ $ExpectVersion.0。請重新執行 build_sunshine.cmd（或 cmake --build build_mingw --target viple_vr_pkg --parallel 1）"
    }
    $wantBid = Get-GitBuildId $SunshineDir $BidPaths
    $haveBid = Get-EmbeddedBuildId $DllPath
    # §REVIEW-1215 R034：直接比較完整 build id（含 -dirty），髒工作區建出的 DLL 不可當成乾淨 commit 產物
    if ($haveBid -ne $wantBid) {
        Fail "$Label build id ($haveBid) ≠ $wantBid。請重新執行 build_sunshine.cmd（或 cmake --build build_mingw --target viple_vr_pkg --parallel 1）"
    }
    return $true
}

# 2. 收集、新鮮度、剝除、PE 檢查：viple_openxr.dll + viple_openxr.json
$rtSrcDll = Join-Path $buildVrDir 'viple_openxr.dll'
$rtSrcJson = Join-Path $buildVrDir 'viple_openxr.json'
if (Test-Path -LiteralPath $rtSrcDll) {
    $null = Test-BuiltVrDll -DllPath $rtSrcDll -Label 'viple_openxr.dll' `
        -SrcDirs @((Join-Path $SunshineDir 'tools\linux_vr\runtime'), (Join-Path $SunshineDir 'tools\linux_vr\common')) `
        -SrcExts @('.cpp', '.h', '.vert', '.frag', '.sh') `
        -BidPaths @('tools/linux_vr/runtime', 'tools/linux_vr/common')

    if ($DebugOutDir) {
        Copy-Item -LiteralPath $rtSrcDll -Destination (Join-Path $DebugOutDir 'viple_openxr.dll') -Force
    }
    $rtDstDll = Join-Path $OutDir 'viple_openxr.dll'
    Copy-Item -LiteralPath $rtSrcDll -Destination $rtDstDll -Force
    & $stripExe --strip-debug $rtDstDll
    if ($LASTEXITCODE -ne 0) { Fail 'strip --strip-debug viple_openxr.dll 失敗' }

    $pe = Get-PeInfo $rtDstDll
    if (-not $pe.IsX64) { Fail 'viple_openxr.dll 不是 x64' }
    if ($pe.HasDebugSect) { Fail 'viple_openxr.dll 剝除後仍含 .debug_* 段' }
    $wantRtExp = @('viple_vr_gaze_ndc', 'viple_vr_layer_info', 'viple_vr_layer_report', 'viple_vr_swap_eyes_state', 'xrNegotiateLoaderRuntimeInterface' | Sort-Object -CaseSensitive)
    $gotRtExp = @($pe.Exports | Sort-Object -CaseSensitive)
    if (($gotRtExp -join ',') -ne ($wantRtExp -join ',')) {
        Fail "viple_openxr.dll 匯出不符：預期 $($wantRtExp -join ',')，實際 $($gotRtExp -join ',')"
    }
    $rtWhite = @('KERNEL32.dll', 'ADVAPI32.dll', 'WTSAPI32.dll', 'vulkan-1.dll', 'api-ms-win-crt-*.dll')
    foreach ($d in $pe.Dependents) {
        if (-not (Test-WhitelistMatch $d $rtWhite)) {
            Fail "viple_openxr.dll 匯入白名單外的 DLL：$d"
        }
    }
    Test-NoLocalPaths $rtDstDll 'viple_openxr.dll'
    Say "viple_openxr.dll OK (exports=$($gotRtExp -join ',') deps=$($pe.Dependents -join ','))"
} else {
    $missing.Add('viple_openxr.dll')
}

if (Test-Path -LiteralPath $rtSrcJson) {
    $rtDstJson = Join-Path $OutDir 'viple_openxr.json'
    Copy-Item -LiteralPath $rtSrcJson -Destination $rtDstJson -Force
    $jsonObj = Get-Content -LiteralPath $rtDstJson -Raw -Encoding UTF8 | ConvertFrom-Json
    if ($jsonObj.runtime.library_path -ne './viple_openxr.dll') {
        Fail "viple_openxr.json library_path 不符：$($jsonObj.runtime.library_path)"
    }
} else {
    $missing.Add('viple_openxr.json')
}

# 3. 收集、新鮮度、剝除、PE 檢查：VkLayer_viple_dualgpu.dll
$layerSrcDll = Join-Path $buildVrDir 'VkLayer_viple_dualgpu.dll'
if (Test-Path -LiteralPath $layerSrcDll) {
    $null = Test-BuiltVrDll -DllPath $layerSrcDll -Label 'VkLayer_viple_dualgpu.dll' `
        -SrcDirs @((Join-Path $SunshineDir 'tools\linux_vr\dualgpu'), (Join-Path $SunshineDir 'tools\linux_vr\common')) `
        -SrcExts @('.cpp', '.inc', '.h', '.sh', '.py') `
        -BidPaths @('tools/linux_vr/dualgpu', 'tools/linux_vr/common')

    if ($DebugOutDir) {
        Copy-Item -LiteralPath $layerSrcDll -Destination (Join-Path $DebugOutDir 'VkLayer_viple_dualgpu.dll') -Force
    }
    $layerDstDll = Join-Path $OutDir 'VkLayer_viple_dualgpu.dll'
    Copy-Item -LiteralPath $layerSrcDll -Destination $layerDstDll -Force
    & $stripExe --strip-debug $layerDstDll
    if ($LASTEXITCODE -ne 0) { Fail 'strip --strip-debug VkLayer_viple_dualgpu.dll 失敗' }

    $pe = Get-PeInfo $layerDstDll
    if (-not $pe.IsX64) { Fail 'VkLayer_viple_dualgpu.dll 不是 x64' }
    if ($pe.HasDebugSect) { Fail 'VkLayer_viple_dualgpu.dll 剝除後仍含 .debug_* 段' }
    $wantLayerExp = @(
        'VK_LAYER_VIPLE_dualgpuGetDeviceProcAddr',
        'VK_LAYER_VIPLE_dualgpuGetInstanceProcAddr',
        'vkNegotiateLoaderLayerInterfaceVersion',
        'viple_dualgpu_capture_status',
        'viple_dualgpu_layer_state',
        'viple_dualgpu_swap_eyes',
        'viple_dualgpu_xr_quads'
    ) | Sort-Object -CaseSensitive
    $gotLayerExp = @($pe.Exports | Sort-Object -CaseSensitive)
    if (($gotLayerExp -join ',') -ne ($wantLayerExp -join ',')) {
        Fail "VkLayer_viple_dualgpu.dll 匯出不符：預期 $($wantLayerExp -join ',')，實際 $($gotLayerExp -join ',')"
    }
    $layerWhite = @('KERNEL32.dll', 'ADVAPI32.dll', 'api-ms-win-core-synch-*.dll', 'api-ms-win-crt-*.dll')
    foreach ($d in $pe.Dependents) {
        if ($d -ieq 'vulkan-1.dll') { Fail 'VkLayer_viple_dualgpu.dll 不可連結 vulkan-1.dll' }
        if (-not (Test-WhitelistMatch $d $layerWhite)) {
            Fail "VkLayer_viple_dualgpu.dll 匯入白名單外的 DLL：$d"
        }
    }
    Test-NoLocalPaths $layerDstDll 'VkLayer_viple_dualgpu.dll'
    Say "VkLayer_viple_dualgpu.dll OK (exports=$($gotLayerExp -join ',') deps=$($pe.Dependents -join ','))"
} else {
    $missing.Add('VkLayer_viple_dualgpu.dll')
}

# 4. PTX：檢查並複製 vr_bgra_to_nv12.ptx
$ptxSrc = Join-Path $BuildDir 'vr_bgra_to_nv12.ptx'
if (Test-Path -LiteralPath $ptxSrc) {
    $cuSrc = Join-Path $SunshineDir 'src\platform\linux\vr_bgra_to_nv12.cu'
    $cuHdr = Join-Path $SunshineDir 'src\platform\linux\vr_nv12_color.h'
    $cuMv = Join-Path $SunshineDir 'src\platform\linux\vr_mv_est_core.h'  # §VR-DUAL-MV
    $ptxTime = (Get-Item -LiteralPath $ptxSrc).LastWriteTimeUtc
    foreach ($s in @($cuSrc, $cuHdr, $cuMv)) {
        if ((Test-Path -LiteralPath $s) -and ((Get-Item -LiteralPath $s).LastWriteTimeUtc -gt $ptxTime)) {
            Fail "vr_bgra_to_nv12.ptx 已過期：$(Split-Path $s -Leaf) 比 PTX 新，請重跑建置"
        }
    }
    $ptxText = [System.IO.File]::ReadAllText($ptxSrc, [System.Text.Encoding]::UTF8)
    if ($ptxText -notmatch 'Generated by LLVM NVPTX Back-End') {
        Fail 'vr_bgra_to_nv12.ptx 檔頭缺少 Generated by LLVM NVPTX Back-End'
    }
    $mVer = [regex]::Match($ptxText, '(?m)^\s*\.version\s+(\d+\.\d+)\s*$')
    if (-not $mVer.Success) { Fail 'vr_bgra_to_nv12.ptx 找不到 .version' }
    if ([version]$mVer.Groups[1].Value -gt [version]$pins.ptx.max_version) {
        Fail "vr_bgra_to_nv12.ptx .version $($mVer.Groups[1].Value) 超過上限 $($pins.ptx.max_version)"
    }
    if ($ptxText -notmatch ("(?m)^\s*\.target\s+" + [regex]::Escape($pins.ptx.target) + "\s*$")) {
        Fail "vr_bgra_to_nv12.ptx .target 不是 $($pins.ptx.target)"
    }
    if ($ptxText -notmatch '(?m)^\s*\.address_size\s+64\s*$') {
        Fail 'vr_bgra_to_nv12.ptx .address_size 不是 64'
    }
    $entriesFound = @([regex]::Matches($ptxText, '(?m)^\s*\.visible\s+\.entry\s+([A-Za-z0-9_]+)\s*\(') | ForEach-Object { $_.Groups[1].Value } | Sort-Object -CaseSensitive)
    $entriesWant = @($pins.ptx.entries | Sort-Object -CaseSensitive)
    if (($entriesFound -join ',') -ne ($entriesWant -join ',')) {
        Fail "vr_bgra_to_nv12.ptx entry 不符：預期 $($entriesWant -join ',')，實際 $($entriesFound -join ',')"
    }
    # §REVIEW-1215 R034：PTX 和 DLL 一樣掃描本機路徑，避免建置機絕對路徑封裝進 zip
    Test-NoLocalPaths $ptxSrc 'vr_bgra_to_nv12.ptx'

    # 若開發機裝有 CUDA toolkit 的 ptxas，順手驗一次組合通過
    $ptxas = $null
    if ($env:CUDA_PATH -and (Test-Path -LiteralPath (Join-Path $env:CUDA_PATH 'bin\ptxas.exe'))) {
        $ptxas = Join-Path $env:CUDA_PATH 'bin\ptxas.exe'
    }
    if ($ptxas) {
        $tmpCubin = [System.IO.Path]::GetTempFileName()
        try {
            & $ptxas '-arch' $pins.ptx.target $ptxSrc '-o' $tmpCubin
            if ($LASTEXITCODE -ne 0) { Fail "ptxas 驗證 vr_bgra_to_nv12.ptx 失敗 (exit $LASTEXITCODE)" }
        } finally {
            Remove-Item -LiteralPath $tmpCubin -Force -ErrorAction SilentlyContinue
        }
    }

    Copy-Item -LiteralPath $ptxSrc -Destination (Join-Path $OutDir 'vr_bgra_to_nv12.ptx') -Force
    Say "vr_bgra_to_nv12.ptx OK (ptx=$($mVer.Groups[1].Value) target=$($pins.ptx.target) entries=$($entriesFound.Count))"
} else {
    $missing.Add('vr_bgra_to_nv12.ptx')
}

# 5. DXVK：驗 sha256 並複製（不剝、不簽）
# §VR-DXVK-SHARE：有 build.json＝自己建的（CMake 的 VIPLE_DXVK_SELF_BUILD=ON），雜湊對照 build.json、輸入對照 pins 與 patch；
# 沒有＝官方預建檔，雜湊對照 pins
$dxvkSrcDir = Join-Path $buildVrDir 'dxvk'
$dxvkDstDir = Join-Path $OutDir 'dxvk'
New-Item -ItemType Directory -Force -Path $dxvkDstDir | Out-Null
$dxvkOk = $true
$dxvkBuild = $null
$dxvkBuildJson = Join-Path $dxvkSrcDir 'build.json'
if (Test-Path -LiteralPath $dxvkBuildJson) {
    $dxvkBuild = Get-Content -LiteralPath $dxvkBuildJson -Raw -Encoding UTF8 | ConvertFrom-Json
    $dxvkPatch = Join-Path $RepoRoot ($pins.dxvk_viple.patch.Replace('/', '\'))
    if (-not (Test-Path -LiteralPath $dxvkPatch)) { Fail "找不到 patch：$dxvkPatch" }
    $dxvkPatchLf = [System.IO.File]::ReadAllText($dxvkPatch) -replace "`r`n", "`n"
    $dxvkPatchSha = Get-BytesSha256Hex ([System.Text.Encoding]::UTF8.GetBytes($dxvkPatchLf))
    if ($dxvkBuild.version -ne $pins.dxvk_viple.version -or $dxvkBuild.source -ne $pins.dxvk_viple.source.sha256 -or $dxvkBuild.patch -ne $dxvkPatchSha) {
        Fail '自建的 DXVK 和目前的 pins／dxvk.patch 對不上，請重跑建置'
    }
}
foreach ($dllName in @('d3d11.dll', 'dxgi.dll')) {
    $src = Join-Path $dxvkSrcDir $dllName
    if (-not (Test-Path -LiteralPath $src)) {
        $missing.Add("dxvk/$dllName")
        $dxvkOk = $false
        continue
    }
    $wantSha = if ($dxvkBuild) { $dxvkBuild.files.$dllName } else { $pins.dxvk.files."x64/$dllName" }
    $gotSha = Get-Sha256Hex $src
    if ($gotSha -ne $wantSha) {
        Fail "DXVK $dllName sha256 不符：預期 $wantSha，實際 $gotSha"
    }
    if ($dxvkBuild) { Test-NoLocalPaths $src "dxvk/$dllName" }
    Copy-Item -LiteralPath $src -Destination (Join-Path $dxvkDstDir $dllName) -Force
}
$dxvkShown = if ($dxvkBuild) { "$($dxvkBuild.version) (built from source)" } else { "$($pins.dxvk.version) (official release)" }
if ($dxvkOk) { Say "DXVK $dxvkShown OK (d3d11.dll, dxgi.dll)" }

# 6. OpenComposite：建置或取快取、驗 PE 與路徑、複製授權
$ocScript = Join-Path $PSScriptRoot 'opencomposite\Build-OpenComposite.ps1'
$ocArgs = @{ SunshineDir = $SunshineDir }
if ($OfflineDir) { $ocArgs['OfflineDir'] = $OfflineDir }
$ocRes = & $ocScript @ocArgs
if ($LASTEXITCODE -ne 0 -or -not $ocRes -or -not (Test-Path -LiteralPath $ocRes.Dll)) {
    Fail 'OpenComposite 建置或取得快取失敗'
}
$ocDstBin = Join-Path $OutDir 'opencomposite\bin'
New-Item -ItemType Directory -Force -Path $ocDstBin | Out-Null
$ocDstDll = Join-Path $ocDstBin 'vrclient_x64.dll'
Copy-Item -LiteralPath $ocRes.Dll -Destination $ocDstDll -Force
if ($DebugOutDir -and $ocRes.Pdb -and (Test-Path -LiteralPath $ocRes.Pdb)) {
    $ocDbgBin = Join-Path $DebugOutDir 'opencomposite\bin'
    New-Item -ItemType Directory -Force -Path $ocDbgBin | Out-Null
    Copy-Item -LiteralPath $ocRes.Pdb -Destination (Join-Path $ocDbgBin 'vrclient_x64.pdb') -Force
}

$ocPe = Get-PeInfo $ocDstDll
if (-not $ocPe.IsX64) { Fail 'vrclient_x64.dll 不是 x64' }
foreach ($reqExp in @('VRClientCoreFactory', 'HmdSystemFactory')) {
    if (-not ($ocPe.Exports -contains $reqExp)) { Fail "vrclient_x64.dll 缺少匯出：$reqExp" }
}
if ($pins.opencomposite.crt -eq 'MultiThreaded') {
    foreach ($d in $ocPe.Dependents) {
        if ($d -imatch '^(MSVCP140|VCRUNTIME140|api-ms-win-crt-)') {
            Fail "vrclient_x64.dll 不可動態匯入 CRT：$d"
        }
    }
}
Test-NoLocalPaths $ocDstDll 'vrclient_x64.dll'
Say "OpenComposite OK (OC_VERSION=$($pins.opencomposite.oc_version) cached=$($ocRes.Cached))"

# 7. 授權與 SOURCE.txt（§4.12）
$gplSrc = Join-Path $SunshineDir 'LICENSE'
if (-not (Test-Path -LiteralPath $gplSrc)) { Fail "找不到 $gplSrc" }
Copy-Item -LiteralPath $gplSrc -Destination (Join-Path $OutDir 'LICENSE') -Force

$noticesSrc = Join-Path $PSScriptRoot 'licenses\THIRD_PARTY_NOTICES.md'
if (-not (Test-Path -LiteralPath $noticesSrc)) { Fail "找不到 $noticesSrc" }
Copy-Item -LiteralPath $noticesSrc -Destination (Join-Path $OutDir 'THIRD_PARTY_NOTICES.md') -Force
$utf8NoBom = New-Object System.Text.UTF8Encoding $false
if ($dxvkBuild) {
    # zlib 授權要求改過的版本要標明；說明檔寫的是官方檔的情形，這裡換成自建的說法
    $noticesDst = Join-Path $OutDir 'THIRD_PARTY_NOTICES.md'
    $noticesText = [System.IO.File]::ReadAllText($noticesDst, [System.Text.Encoding]::UTF8)
    foreach ($pair in @(
            @('(unmodified official release binaries)', "(modified by VipleStream and built from source, version ``$($dxvkBuild.version)``; not the original DXVK)"),
            @('- **License:** zlib/libpng (`dxvk\LICENSE`)', '- **License:** zlib/libpng (`dxvk\LICENSE`); statically linked `dxbc-spirv` (`dxvk\LICENSE-dxbc-spirv`) and `libdisplay-info` (`dxvk\LICENSE-libdisplay-info`)'))) {
        if (-not $noticesText.Contains($pair[0])) { Fail "THIRD_PARTY_NOTICES.md 找不到要改寫的 DXVK 說明：$($pair[0])" }
        $noticesText = $noticesText.Replace($pair[0], $pair[1])
    }
    [System.IO.File]::WriteAllText($noticesDst, $noticesText, $utf8NoBom)
    foreach ($lf in @('LICENSE-dxbc-spirv', 'LICENSE-libdisplay-info')) {
        $src = Join-Path $dxvkSrcDir $lf
        if (-not (Test-Path -LiteralPath $src)) { Fail "自建的 DXVK 缺少授權檔：$src" }
        Copy-Item -LiteralPath $src -Destination (Join-Path $dxvkDstDir $lf) -Force
    }
}

$dxvkLicSrc = Join-Path $PSScriptRoot 'licenses\DXVK-LICENSE.txt'
if (-not (Test-Path -LiteralPath $dxvkLicSrc)) { Fail "找不到 $dxvkLicSrc" }
if ((Get-Sha256Hex $dxvkLicSrc) -ne $pins.dxvk.license_sha256) {
    Fail "DXVK-LICENSE.txt sha256 不符預期"
}
Copy-Item -LiteralPath $dxvkLicSrc -Destination (Join-Path $dxvkDstDir 'LICENSE') -Force

$dxvkSourceTxt = @"
DXVK $($pins.dxvk.version) - Direct3D 11 over Vulkan
License: zlib/libpng (full text in LICENSE)
Upstream project: https://github.com/doitsujin/dxvk
Source code for tag v$($pins.dxvk.version): https://github.com/doitsujin/dxvk/tree/v$($pins.dxvk.version) (commit $($pins.dxvk.tag_commit))
Official release archive: $($pins.dxvk.url)
sha256 of release archive: $($pins.dxvk.sha256)
Binaries (d3d11.dll, dxgi.dll) are unmodified from the official x64 release archive.
Packaged with VipleStream Server $ExpectVersion
"@
if ($dxvkBuild) {
    $dxvkSourceTxt = @"
DXVK $($dxvkBuild.version) - Direct3D 11 over Vulkan
This is an altered version of DXVK $($pins.dxvk.version), modified by VipleStream. It is not the original software; do not report problems with it to the DXVK project.
License: zlib/libpng (full text in LICENSE; statically linked components in LICENSE-dxbc-spirv and LICENSE-libdisplay-info)
Upstream project: https://github.com/doitsujin/dxvk (tag v$($pins.dxvk.version), commit $($pins.dxvk.tag_commit))
Source archive: $($pins.dxvk_viple.source.url)
sha256 of source archive: $($pins.dxvk_viple.source.sha256)
Our changes in VipleStream repo: $($pins.dxvk_viple.patch) (at tag v$ExpectVersion), sha256 $($dxvkBuild.patch)
Build script: Sunshine/tools/win_vr/dxvk/Build-Dxvk.ps1 ($($dxvkBuild.tools.gcc))
Packaged with VipleStream Server $ExpectVersion
"@
}
[System.IO.File]::WriteAllText((Join-Path $dxvkDstDir 'SOURCE.txt'), ($dxvkSourceTxt -replace "`r`n", "`n"), $utf8NoBom)

$ocDstRoot = Join-Path $OutDir 'opencomposite'
foreach ($lf in @('LICENSE.txt', 'LICENCE_BUILD_UTIL.txt', 'LICENCE_DEBUG_BREAK.txt', 'LICENSE_INIH.txt', 'LICENSE_OPENVR.txt')) {
    $src = Join-Path $ocRes.CacheEntry $lf
    if (-not (Test-Path -LiteralPath $src)) { Fail "OpenComposite 快取缺少授權檔：$src" }
    Copy-Item -LiteralPath $src -Destination (Join-Path $ocDstRoot $lf) -Force
}

$ocSourceTxt = @"
OpenComposite (OpenOVR) - OpenVR to OpenXR translation layer
License: GPL-3.0 (full text in LICENSE.txt); bundled components: see the other LICENSE files and ..\THIRD_PARTY_NOTICES.md
Upstream: https://gitlab.com/znixian/OpenOVR  (branch openxr, commit $($pins.opencomposite.commit))
Corresponding source archive (including upstream commit, submodules, our patch, and build scripts):
  VipleStream repository release tag $($pins.opencomposite.source_tag)
  https://github.com/finaltwinsen/VipleStream/releases/tag/$($pins.opencomposite.source_tag)
  Archive: $($pins.opencomposite.source_archive)
Our changes in VipleStream repo: $($pins.opencomposite.patch) (at tag v$ExpectVersion)
Extra file: $($pins.opencomposite.openvr_header.dest) = ValveSoftware/openvr v2.12.14 headers/openvr.h (sha256 $($pins.opencomposite.openvr_header.sha256))
Build script: Sunshine/tools/win_vr/opencomposite/Build-OpenComposite.ps1; OC_VERSION=$($pins.opencomposite.oc_version)
Packaged with VipleStream Server $ExpectVersion
"@
[System.IO.File]::WriteAllText((Join-Path $ocDstRoot 'SOURCE.txt'), ($ocSourceTxt -replace "`r`n", "`n"), $utf8NoBom)

# 8. 缺檔閘門
if ($missing.Count -gt 0) {
    foreach ($m in $missing) { Warn "missing $m" }
    if (-not $AllowIncomplete) {
        Fail "缺少必要 VR 隨附檔：$($missing -join ', ')（若為開發過渡期，可於 build_sunshine.cmd 加 --allow-incomplete-vr）"
    }
    Warn "以 -AllowIncomplete 繼續（seal 將寫入 $ExpectVersion-incomplete）"
} else {
    Say "stage OK -> $OutDir"
}
exit 0
