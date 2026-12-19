# Windows client 自動更新的套用邏輯測試（test_apply.cpp → app/backend/updateapply_win.h，§UPDATE-SELF），
# 以及更新摘要依介面語系選段的測試（test_notes.cpp → app/backend/updatenotes.h）。
#
# 用法（在任何目錄都可以）：
#   pwsh moonlight-qt\tests\update_apply\run_tests.ps1
#   pwsh moonlight-qt\tests\update_apply\run_tests.ps1 -RealZip release\VipleStream-Client-X.Y.Z-windows-x64.zip -Explorer
#   pwsh moonlight-qt\tests\update_apply\run_tests.ps1 -NotesFile docs\releases\vX.Y.Z.md
#   pwsh moonlight-qt\tests\update_apply\run_tests.ps1 -NotesFile docs\releases\v2.1.27.md,docs\releases\v2.1.1.md
#   （-NotesFile 可以帶好幾份；除了 docs\releases 的檔，也可以帶存下來的 GitHub release 內文——client 讀到的是內文，
#     兩者的語言切換列排法不同，見 test_notes.cpp 開頭）
#
# test_apply 不連 Qt：只編這一個檔。編兩次——一次照一般設定，一次加 WIN32_LEAN_AND_MEAN（main.cpp 就是這樣
# include 的），確認 header 在兩種情況都編得過；兩個都會執行。
# 測試會在系統暫存目錄建立假的安裝目錄、啟動自己的複本當「舊程式／套用行程／新版」，跑完刪掉；不碰真的安裝。
# -RealZip：拿真的 client 安裝包解一次、再蓋一次（只解壓與比對，不執行裡面的程式）。
# -Explorer：多測「請桌面的 explorer 代為啟動」（提權更新後重開程式用的那條路）。要有登入的桌面。
# 產物放 -OutDir（預設在系統暫存目錄），不寫進 repo。不加 /WX：理由同 update_assets\run_tests.ps1。

param(
    [string]$QtDir = "C:\Qt\6.10.3\msvc2022_64",
    [string]$VcVars = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
    [string]$OutDir = (Join-Path ([System.IO.Path]::GetTempPath()) "viple-update-apply-tests"),
    [string]$RealZip = "",
    [string[]]$NotesFile = @(),
    [switch]$Explorer
)

$ErrorActionPreference = "Stop"

$here = $PSScriptRoot

if (-not (Test-Path $VcVars)) {
    Write-Host "[ERROR] not found: $VcVars (see the parameters at the top of this script)"
    exit 2
}
New-Item -ItemType Directory -Force $OutDir | Out-Null

function Invoke-Msvc([string]$commandLine) {
    $cmdFile = Join-Path $OutDir "msvc_step.cmd"
    Set-Content -Path $cmdFile -Encoding ascii -Value @(
        "@echo off",
        "call `"$VcVars`" >nul 2>&1",
        "if errorlevel 1 exit /b 90",
        $commandLine
    )
    cmd /c "`"$cmdFile`"" | Out-Host
    return $LASTEXITCODE
}

# 另一套實作（.NET）壓出來的 zip：多層資料夾、壓得動與壓不動的內容、空檔、非 ASCII 檔名
function New-Fixture {
    $src = Join-Path $OutDir "fixture_src"
    $zip = Join-Path $OutDir "fixture.zip"
    if (Test-Path $src) { Remove-Item -Recurse -Force $src }
    if (Test-Path $zip) { Remove-Item -Force $zip }
    New-Item -ItemType Directory -Force (Join-Path $src "qml\QtQuick\Controls") | Out-Null
    New-Item -ItemType Directory -Force (Join-Path $src "platforms") | Out-Null
    $rng = [System.Random]::new(20261205)
    $noise = [byte[]]::new(300000)
    $rng.NextBytes($noise)
    [IO.File]::WriteAllBytes((Join-Path $src "noise.bin"), $noise)
    $sb = [System.Text.StringBuilder]::new()
    for ($i = 0; $i -lt 60000; $i++) { [void]$sb.Append("line $($i % 977) of the repetitive file; $($rng.Next(0, 50))`n") }
    [IO.File]::WriteAllText((Join-Path $src "qml\QtQuick\Controls\big.txt"), $sb.ToString())
    # 4 萬個位元組的區塊重複多次：回頭複製的距離會到上限
    $block = [byte[]]::new(40000)
    $rng.NextBytes($block)
    $fs = [IO.File]::Create((Join-Path $src "platforms\repeat.bin"))
    for ($i = 0; $i -lt 12; $i++) { $fs.Write($block, 0, 30000 + $i * 500) }
    $fs.Close()
    [IO.File]::WriteAllBytes((Join-Path $src "empty.dat"), [byte[]]::new(0))
    [IO.File]::WriteAllText((Join-Path $src "qml\one.txt"), "x")
    [IO.File]::WriteAllText((Join-Path $src ([string][char]0x65B0 + ".txt")), "unicode name")
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    [IO.Compression.ZipFile]::CreateFromDirectory($src, $zip, [IO.Compression.CompressionLevel]::Optimal, $false)
    return @($zip, $src)
}

$failed = @()

Write-Host "=== update apply (MSVC, no Qt) ==="
$fixture = New-Fixture
$variants = @(
    @{ Name = "test_apply";      Defs = "" },
    @{ Name = "test_apply_lean"; Defs = "/DWIN32_LEAN_AND_MEAN /DNOMINMAX" }
)
foreach ($v in $variants) {
    $exe = Join-Path $OutDir "$($v.Name).exe"
    $rc = Invoke-Msvc "cl /nologo /std:c++17 /permissive- /EHsc /MT /utf-8 /W4 /O2 /DUNICODE /D_UNICODE $($v.Defs) /Fo`"$OutDir\$($v.Name).obj`" /Fe`"$exe`" `"$here\test_apply.cpp`""
    if ($rc -eq 0) {
        $testArgs = @("--fixture", $fixture[0], $fixture[1])
        # 真的安裝包與 explorer 各跑一次就夠
        if ($v.Name -eq "test_apply") {
            if ($RealZip) { $testArgs += @("--real-zip", (Resolve-Path $RealZip).Path) }
            if ($Explorer) { $testArgs += "--explorer" }
        }
        & $exe @testArgs
        $rc = $LASTEXITCODE
    }
    if ($rc -ne 0) { $failed += "$($v.Name) (rc=$rc)" }
}

Write-Host "=== update notes language (MSVC + Qt6Core) ==="
if ((Test-Path "$QtDir\include\QtCore\qstring.h") -and (Test-Path "$QtDir\lib\Qt6Core.lib")) {
    $includes = "/I `"$QtDir\include`" /I `"$QtDir\include\QtCore`""
    $rc = Invoke-Msvc "cl /nologo /std:c++17 /permissive- /Zc:__cplusplus /EHsc /MD /utf-8 /W4 /O2 $includes /Fo`"$OutDir\\`" /Fe`"$OutDir\test_notes.exe`" `"$here\test_notes.cpp`" /link /LIBPATH:`"$QtDir\lib`" Qt6Core.lib"
    if ($rc -eq 0) {
        $savedPath = $env:PATH
        $env:PATH = "$QtDir\bin;" + $env:PATH
        # 用 pwsh -File 呼叫時「a,b」會整串當成一個字串進來，自己再切一次
        $notesArgs = @($NotesFile | ForEach-Object { $_ -split ',' } | Where-Object { $_ } | ForEach-Object { (Resolve-Path $_).Path })
        & "$OutDir\test_notes.exe" @notesArgs
        $rc = $LASTEXITCODE
        $env:PATH = $savedPath
    }
    if ($rc -ne 0) { $failed += "test_notes (rc=$rc)" }
}
else {
    Write-Host "[ERROR] Qt not found under $QtDir (see the parameters at the top of this script)"
    $failed += "test_notes (Qt not found)"
}

Write-Host "=== summary ==="
if ($failed.Count -eq 0) {
    Write-Host "update-apply  PASS"
    exit 0
}
Write-Host ("update-apply  FAIL: " + ($failed -join ", "))
exit 1
