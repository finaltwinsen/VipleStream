# ============================================================================
# Build-Dxvk.ps1（§VR-DXVK-SHARE）
# 從固定來源（主專案＋子模組＋meson，全部驗 sha256）套 docs/third_party/patches/dxvk.patch，以 MSYS2 ucrt64 的 GCC
# 建置 d3d11.dll 與 dxgi.dll，依輸入雜湊快取於 CacheDir，並檢查匯出、相依 DLL、版本字串與本機路徑。
#
# 兩個 DLL 一定要同一次建出來：d3d11.dll 會直接使用 dxgi.dll 的 C++ 物件，不可以和官方檔混用。
# 預設的 server 套件仍用官方檔；CMake 選項 VIPLE_DXVK_SELF_BUILD=ON 才會呼叫本檔。
#
# 注意：本檔必須存成 UTF-8 含 BOM（PowerShell 5.1 會以 cp950 讀無 BOM 的檔）。
# ============================================================================
param(
    [string]$SunshineDir = '',
    [string]$CacheDir = '',
    [string]$OutDir = '',
    # 預先下載好的壓縮檔目錄（檔名照 pins 的 file）；指定時缺檔直接失敗，不連網
    [string]$OfflineDir = '',
    [string]$MingwBin = 'C:\msys64\ucrt64\bin',
    # 每個編譯工作約吃 1 GB 以內；開發機記憶體有限，預設 4
    [int]$Jobs = 4,
    [switch]$Force
)

$ErrorActionPreference = 'Stop'

function Fail([string]$msg) {
    Write-Host ''
    Write-Host "[DXVK-BUILD] [ERROR] $msg" -ForegroundColor Red
    exit 1
}

function Say([string]$msg) {
    Write-Host "[DXVK-BUILD] $msg"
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

# 外部工具會把進度寫到 stderr；PowerShell 5.1 在 Stop 之下會把它當成例外，所以統一在這裡放寬、改看結束碼
function Invoke-Tool([string]$what, [string]$exe, [string[]]$toolArgs) {
    $old = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & $exe @toolArgs 2>&1 | ForEach-Object { "$_" } | Out-Host
        $rc = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $old
    }
    if ($rc -ne 0) { Fail "$what 失敗 (exit $rc)" }
}

function Read-Tool([string]$exe, [string[]]$toolArgs) {
    $old = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $out = @(& $exe @toolArgs 2>&1 | ForEach-Object { "$_" })
        $rc = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $old
    }
    if ($rc -ne 0) { Fail "$(Split-Path $exe -Leaf) $($toolArgs -join ' ') 失敗 (exit $rc)" }
    return $out
}

function Find-Python3 {
    $candidates = @()
    foreach ($name in @('python', 'python3')) {
        foreach ($c in @(Get-Command $name -All -ErrorAction SilentlyContinue)) {
            # WindowsApps 是商店的空殼；MSYS2／Git 的 python 建出來的 venv 佈局不同（bin 而不是 Scripts）
            if ($c.Source -and ($c.Source -notlike '*\WindowsApps\*') -and ($c.Source -notlike '*msys64*')) { $candidates += $c.Source }
        }
    }
    # build_sunshine.cmd 經 MSYS2 的 login shell 進來，那裡的 PATH 沒有 Windows 的 Python，只有這裡找得到
    $localApp = [Environment]::GetFolderPath('LocalApplicationData')
    foreach ($p in @(Get-ChildItem -Path "$localApp\Programs\Python\Python3*\python.exe" -ErrorAction SilentlyContinue | Sort-Object FullName -Descending)) {
        $candidates += $p.FullName
    }
    foreach ($exe in ($candidates | Select-Object -Unique)) {
        try {
            & $exe -c "import sys, venv, ensurepip; sys.exit(0 if sys.version_info >= (3, 8) and sys.platform == 'win32' else 1)" 2>$null
            if ($LASTEXITCODE -eq 0) { return $exe }
        } catch {}
    }
    Fail '找不到 Windows 版的 Python 3.8+（meson 需要）'
}

function Get-PinnedFile($pin, [string]$dlDir) {
    $dest = Join-Path $dlDir $pin.file
    if ((Test-Path -LiteralPath $dest) -and ((Get-Sha256Hex $dest) -eq $pin.sha256)) { return $dest }
    if ($OfflineDir) {
        $src = Join-Path $OfflineDir $pin.file
        if (-not (Test-Path -LiteralPath $src)) { Fail "離線模式缺少所需檔案：$src" }
        if ((Get-Sha256Hex $src) -ne $pin.sha256) { Fail "離線檔案 sha256 不符：$src" }
        Copy-Item -LiteralPath $src -Destination $dest -Force
        return $dest
    }
    Say "下載 $($pin.url)"
    $curl = Join-Path $env:SystemRoot 'System32\curl.exe'
    Invoke-Tool "下載 $($pin.url)" $curl @('-fsSL', '--retry', '3', '-o', $dest, $pin.url)
    $got = Get-Sha256Hex $dest
    if ($got -ne $pin.sha256) {
        Remove-Item -LiteralPath $dest -Force -ErrorAction SilentlyContinue
        Fail "sha256 不符（$($pin.url)）：預期 $($pin.sha256)，實際 $got"
    }
    return $dest
}

function Expand-SourceArchive([string]$tarball, [string]$destDir) {
    New-Item -ItemType Directory -Force -Path $destDir | Out-Null
    Invoke-Tool "解壓 $(Split-Path $tarball -Leaf)" (Join-Path $env:SystemRoot 'System32\tar.exe') @('-xzf', $tarball, '-C', $destDir, '--strip-components=1')
}

$ExpectedExports = @{
    'd3d11.dll' = @('D3D11CoreCreateDevice', 'D3D11CreateDevice', 'D3D11CreateDeviceAndSwapChain', 'D3D11On12CreateDevice')
    'dxgi.dll'  = @('CreateDXGIFactory', 'CreateDXGIFactory1', 'CreateDXGIFactory2', 'DXGIDeclareAdapterRemovalSupport', 'DXGIGetDebugInterface1')
}
# 官方 3.1.1 的兩個檔也只依賴這些。出現別的（尤其 libstdc++、libgcc、libwinpthread）代表沒有靜態連結，遊戲資料夾裡不會有那些檔
$AllowedDeps = '^(ADVAPI32|GDI32|KERNEL32|SETUPAPI|USER32|VERSION|dxgi|api-ms-win-crt-[a-z0-9-]+)\.dll$'

function Test-DxvkBinary([string]$dllPath, [string]$version) {
    $name = Split-Path $dllPath -Leaf
    if (-not (Test-Path -LiteralPath $dllPath)) { Fail "找不到產物：$dllPath" }
    $dump = Read-Tool (Join-Path $MingwBin 'objdump.exe') @('-p', $dllPath)
    if (-not ($dump | Select-String -SimpleMatch 'file format pei-x86-64')) { Fail "$name 不是 x64" }

    $deps = @($dump | ForEach-Object { if ($_ -match '^\s*DLL Name:\s*(\S+)') { $matches[1] } })
    if ($deps.Count -eq 0) { Fail "$name 讀不到相依 DLL" }
    foreach ($d in $deps) {
        if ($d -notmatch $AllowedDeps) { Fail "$name 有非預期的相依 DLL：$d" }
    }

    $exports = New-Object System.Collections.Generic.List[string]
    $inTable = $false
    foreach ($l in $dump) {
        if ($l -match '^\[Ordinal/Name Pointer\] Table') { $inTable = $true; continue }
        if ($inTable) {
            if ($l -match '^\s*\[\s*\d+\]\s+(?:\+base\[\s*\d+\]\s+[0-9a-f]+\s+)?(\S+)\s*$') { $exports.Add($matches[1]) }
            elseif ($exports.Count -gt 0) { break }
        }
    }
    foreach ($req in $ExpectedExports[$name]) {
        if (-not ($exports -contains $req)) { Fail "$name 缺少匯出：$req（實際：$($exports -join ', ')）" }
    }

    $raw = [System.IO.File]::ReadAllBytes($dllPath)
    $ascii = [System.Text.Encoding]::GetEncoding(28591).GetString($raw)
    $utf16 = [System.Text.Encoding]::Unicode.GetString($raw)
    # 版本字串同時證明：patch 真的套上了、也沒有被 git describe 換成外層 repo 的 tag
    if ($ascii.IndexOf("v$version", [System.StringComparison]::Ordinal) -lt 0) { Fail "$name 內沒有版本字串 v$version" }
    if ($utf16.IndexOf("DXVK $version, modified by VipleStream", [System.StringComparison]::Ordinal) -lt 0) { Fail "$name 的版本資源沒有標明改過" }
    if ($name -eq 'd3d11.dll' -and $ascii.IndexOf('Opened shared texture in-process', [System.StringComparison]::Ordinal) -lt 0) {
        Fail 'd3d11.dll 沒有行程內共用的程式（patch 沒有生效）'
    }
    foreach ($pattern in @('D:\', 'C:\Users', 'C:/Users', '\Mission\', '/Mission/', 'VipleStream\Sunshine', 'VipleStream/Sunshine', 'C:\msys64', 'C:/msys64')) {
        if ($ascii.IndexOf($pattern, [System.StringComparison]::OrdinalIgnoreCase) -ge 0 -or
            $utf16.IndexOf($pattern, [System.StringComparison]::OrdinalIgnoreCase) -ge 0) {
            Fail "$name 內含本機路徑字串：$pattern"
        }
    }
    foreach ($txt in @($ascii, $utf16)) {
        # MSYS2 預編 CRT 的原始碼路徑放行（同 Stage-VipleVrRuntime.ps1）
        if ($txt -match '(?i)D:/(?!W/B/src/mingw-w64/)') { Fail "$name 內含本機路徑字串：$($matches[0])" }
    }
    Say "檢查通過：$name exports=$($exports.Count) deps=$($deps.Count)"
}

function Publish-Entry([string]$entryDir, [string]$dest) {
    if (-not $dest) { return }
    New-Item -ItemType Directory -Force -Path $dest | Out-Null
    foreach ($f in @('d3d11.dll', 'dxgi.dll', 'LICENSE', 'LICENSE-dxbc-spirv', 'LICENSE-libdisplay-info', 'build.json')) {
        Copy-Item -LiteralPath (Join-Path $entryDir $f) -Destination (Join-Path $dest $f) -Force
        # 複製會保留快取的舊時間，ninja 會以為產物比 patch 舊、每次都重跑
        (Get-Item -LiteralPath (Join-Path $dest $f)).LastWriteTimeUtc = [DateTime]::UtcNow
    }
}

# ── 主流程 ──────────────────────────────────────────────────────────────────
if ([string]::IsNullOrWhiteSpace($SunshineDir)) { $SunshineDir = Join-Path $PSScriptRoot '..\..\..' }
$SunshineDir = (Resolve-Path -LiteralPath $SunshineDir).Path
$RepoRoot = (Resolve-Path (Join-Path $SunshineDir '..')).Path
if ([string]::IsNullOrWhiteSpace($CacheDir)) { $CacheDir = Join-Path $SunshineDir 'build_mingw\_deps\dxvk-viple' }
New-Item -ItemType Directory -Force -Path $CacheDir | Out-Null
$CacheDir = (Resolve-Path -LiteralPath $CacheDir).Path
if ($Jobs -lt 1) { Fail "Jobs 不合法：$Jobs" }

$pins = Get-Content -LiteralPath (Join-Path $SunshineDir 'tools\win_vr\vr_pkg_pins.json') -Raw -Encoding UTF8 | ConvertFrom-Json
$dx = $pins.dxvk_viple
if (-not $dx) { Fail 'vr_pkg_pins.json 沒有 dxvk_viple' }
$patchPath = Join-Path $RepoRoot ($dx.patch.Replace('/', '\'))
if (-not (Test-Path -LiteralPath $patchPath)) { Fail "找不到 patch：$patchPath" }

foreach ($t in @('gcc.exe', 'g++.exe', 'ar.exe', 'strip.exe', 'windres.exe', 'objdump.exe', 'ninja.exe', 'glslang.exe')) {
    if (-not (Test-Path -LiteralPath (Join-Path $MingwBin $t))) { Fail "缺少建置工具：$(Join-Path $MingwBin $t)" }
}

$savedPath = $env:PATH
$savedGitDir = $env:GIT_DIR
try {
    # cc1plus 等要從 PATH 找 ucrt64 的執行元件；Git 自帶的 mingw64 不可以排在前面
    $gitExe = (Get-Command git.exe -ErrorAction SilentlyContinue | Select-Object -First 1).Source
    if (-not $gitExe) { Fail '找不到 git.exe' }
    $pythonExe = Find-Python3
    $env:PATH = "$MingwBin;$env:SystemRoot\System32;$env:SystemRoot"
    $env:GIT_DIR = $null

    # 工具鏈版本算進 key：MSYS2 是滾動更新，換了編譯器就要重建。版本第一行即可
    $tools = [ordered]@{
        gcc      = (Read-Tool (Join-Path $MingwBin 'g++.exe') @('--version'))[0]
        binutils = (Read-Tool (Join-Path $MingwBin 'objdump.exe') @('--version'))[0]
        glslang  = (Read-Tool (Join-Path $MingwBin 'glslang.exe') @('--version'))[0]
    }
    $fullKey = Get-StringSha256Hex (@(
            ($dx | ConvertTo-Json -Depth 10 -Compress),
            (Get-StringSha256Hex ([System.IO.File]::ReadAllText($patchPath) -replace "`r`n", "`n")),
            (Get-StringSha256Hex ([System.IO.File]::ReadAllText($PSCommandPath) -replace "`r`n", "`n")),
            $tools.gcc, $tools.binutils, $tools.glslang
        ) -join '|')
    $shortKey = $fullKey.Substring(0, 16)
    $entryDir = Join-Path $CacheDir $shortKey
    $buildJson = Join-Path $entryDir 'build.json'

    if (-not $Force -and (Test-Path -LiteralPath $buildJson)) {
        $ok = $false
        try {
            $meta = Get-Content -LiteralPath $buildJson -Raw -Encoding UTF8 | ConvertFrom-Json
            $ok = ($meta.key -eq $fullKey) -and
                ((Get-Sha256Hex (Join-Path $entryDir 'd3d11.dll')) -eq $meta.files.'d3d11.dll') -and
                ((Get-Sha256Hex (Join-Path $entryDir 'dxgi.dll')) -eq $meta.files.'dxgi.dll')
        } catch { $ok = $false }
        if ($ok) {
            foreach ($f in @('d3d11.dll', 'dxgi.dll')) { Test-DxvkBinary (Join-Path $entryDir $f) $dx.version }
            Publish-Entry $entryDir $OutDir
            Say "命中快取 ($shortKey)"
            exit 0
        }
        Say "快取不完整或雜湊不符，重建 ($shortKey)"
    }

    $dlDir = Join-Path $CacheDir 'downloads'
    New-Item -ItemType Directory -Force -Path $dlDir | Out-Null
    $workDir = Join-Path $CacheDir "w_$($shortKey.Substring(0, 8))"
    if (Test-Path -LiteralPath $workDir) { Remove-Item -LiteralPath $workDir -Recurse -Force }
    $srcDir = Join-Path $workDir 'src'
    $bldDir = Join-Path $workDir 'b'

    Expand-SourceArchive (Get-PinnedFile $dx.source $dlDir) $srcDir
    # 照 pins 的順序：dxbc-spirv 自己還有一個子模組，要在它之後解
    foreach ($prop in $dx.submodules.PSObject.Properties) {
        Expand-SourceArchive (Get-PinnedFile $prop.Value $dlDir) (Join-Path $srcDir ($prop.Name.Replace('/', '\')))
    }

    # 先 git init：工作目錄預設在本 repo 裡，git apply 在別的 repo 的子目錄執行時會把整份 patch 靜靜略過、還回 0
    Say "套用 patch：$($dx.patch)"
    Invoke-Tool 'git init' $gitExe @('-C', $srcDir, '-c', 'init.defaultBranch=main', 'init', '-q')
    Invoke-Tool 'dxvk.patch 套用' $gitExe @('-C', $srcDir, '-c', 'core.autocrlf=false', 'apply', '--whitespace=nowarn', $patchPath)
    if (-not (Test-Path -LiteralPath (Join-Path $srcDir 'src\util\util_local_share.cpp'))) { Fail 'patch 沒有套上（缺 util_local_share.cpp）' }
    if ([System.IO.File]::ReadAllText((Join-Path $srcDir 'meson.build')).IndexOf("version : '$($dx.version)'", [System.StringComparison]::Ordinal) -lt 0) {
        Fail "patch 後的版本不是 $($dx.version)"
    }

    $venv = Join-Path $workDir 'venv'
    Invoke-Tool '建立 venv' $pythonExe @('-m', 'venv', $venv)
    Invoke-Tool '安裝 meson' (Join-Path $venv 'Scripts\python.exe') @('-m', 'pip', 'install', '-q', '--disable-pip-version-check', '--no-index', '--no-deps', (Get-PinnedFile $dx.meson $dlDir))

    $utf8NoBom = New-Object System.Text.UTF8Encoding $false
    $mb = $MingwBin.Replace('\', '/').TrimEnd('/')
    $srcFwd = $srcDir.Replace('\', '/')
    $map = "'-ffile-prefix-map=$srcFwd=dxvk', '-ffile-prefix-map=$($srcDir.Replace('\', '\\'))=dxvk', '-ffile-prefix-map=../src=dxvk'"
    $ini = @"
[binaries]
c = '$mb/gcc.exe'
cpp = '$mb/g++.exe'
ar = '$mb/ar.exe'
strip = '$mb/strip.exe'
windres = '$mb/windres.exe'
glslang = '$mb/glslang.exe'
ninja = '$mb/ninja.exe'

[built-in options]
c_args = [$map]
cpp_args = [$map]
c_link_args = ['-Wl,--no-insert-timestamp']
cpp_link_args = ['-Wl,--no-insert-timestamp']
"@
    $iniPath = Join-Path $workDir 'native.ini'
    [System.IO.File]::WriteAllText($iniPath, $ini, $utf8NoBom)

    # 選項與上游 package-release.sh 相同，只是不建 d3d8／d3d9／d3d10
    Invoke-Tool 'meson setup' (Join-Path $venv 'Scripts\meson.exe') @('setup', '--native-file', $iniPath, '--buildtype', 'release', '-Db_ndebug=if-release',
        '-Denable_d3d8=false', '-Denable_d3d9=false', '-Denable_d3d10=false', $bldDir, $srcDir)
    Say "編譯（-j $Jobs）..."
    Invoke-Tool 'ninja' (Join-Path $MingwBin 'ninja.exe') @('--quiet', '-j', "$Jobs", '-C', $bldDir)

    $stage = "$entryDir.staging"
    if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
    New-Item -ItemType Directory -Force -Path (Join-Path $stage 'debug') | Out-Null
    foreach ($n in @('d3d11', 'dxgi')) {
        $built = Join-Path $bldDir "src\$n\$n.dll"
        if (-not (Test-Path -LiteralPath $built)) { Fail "找不到產物：$built" }
        Copy-Item -LiteralPath $built -Destination (Join-Path $stage "debug\$n.dll") -Force
        Copy-Item -LiteralPath $built -Destination (Join-Path $stage "$n.dll") -Force
        # -p：不然 strip 會把現在時間寫進 PE 標頭，同樣的輸入每次建出來雜湊都不同
        Invoke-Tool "strip $n.dll" (Join-Path $MingwBin 'strip.exe') @('-p', (Join-Path $stage "$n.dll"))
        Test-DxvkBinary (Join-Path $stage "$n.dll") $dx.version
    }
    Copy-Item -LiteralPath (Join-Path $srcDir 'LICENSE') -Destination (Join-Path $stage 'LICENSE') -Force
    Copy-Item -LiteralPath (Join-Path $srcDir 'subprojects\dxbc-spirv\LICENSE') -Destination (Join-Path $stage 'LICENSE-dxbc-spirv') -Force
    Copy-Item -LiteralPath (Join-Path $srcDir 'subprojects\libdisplay-info\LICENSE') -Destination (Join-Path $stage 'LICENSE-libdisplay-info') -Force

    $metaObj = [ordered]@{
        key       = $fullKey
        version   = $dx.version
        source    = $dx.source.sha256
        patch     = (Get-StringSha256Hex ([System.IO.File]::ReadAllText($patchPath) -replace "`r`n", "`n"))
        tools     = $tools
        files     = [ordered]@{
            'd3d11.dll' = (Get-Sha256Hex (Join-Path $stage 'd3d11.dll'))
            'dxgi.dll'  = (Get-Sha256Hex (Join-Path $stage 'dxgi.dll'))
        }
        built_utc = [DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ')
    }
    [System.IO.File]::WriteAllText((Join-Path $stage 'build.json'), ($metaObj | ConvertTo-Json -Depth 5), $utf8NoBom)

    if (Test-Path -LiteralPath $entryDir) { Remove-Item -LiteralPath $entryDir -Recurse -Force }
    Move-Item -LiteralPath $stage -Destination $entryDir
    Remove-Item -LiteralPath $workDir -Recurse -Force -ErrorAction SilentlyContinue
    Publish-Entry $entryDir $OutDir
    Say "完成並快取於 $entryDir"
    exit 0
} finally {
    $env:PATH = $savedPath
    $env:GIT_DIR = $savedGitDir
}
