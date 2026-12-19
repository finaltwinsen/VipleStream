# §MEDIA-XVOL 媒體庫本機移動的單元測試。
#   test_media_move_policy：mediamovepolicy.h（純邏輯，不需要 Qt）
#   test_media_move_fs    ：mediamovefs.cpp（真的檔案系統；需要 Qt Core）
#
# 用法（在任何目錄都可以）：
#   pwsh moonlight-qt\tests\media_move\run_tests.ps1
#   pwsh moonlight-qt\tests\media_move\run_tests.ps1 -SecondVolumeDir E:\temp     （另一個磁碟區上的暫存資料夾：加測跨磁碟區）
#   pwsh moonlight-qt\tests\media_move\run_tests.ps1 -QtDir <Qt msvc 目錄> -VcVars <vcvars64.bat> -OutDir <目錄>
#
# 產物放 -OutDir（預設在系統暫存目錄），不寫進 repo。檔案系統測試只在系統暫存目錄與 -SecondVolumeDir 底下建立、刪除自己的檔案。

param(
    [string]$VcVars = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
    [string]$QtDir = "C:\Qt\6.10.3\msvc2022_64",
    [string]$OutDir = (Join-Path ([System.IO.Path]::GetTempPath()) "viple-media-move-tests"),
    [string]$SecondVolumeDir = ""
)

$ErrorActionPreference = "Stop"

$here = $PSScriptRoot
$app = Join-Path $here "..\..\app\backend"

if (-not (Test-Path $VcVars)) {
    Write-Host "[ERROR] not found: $VcVars (see the parameters at the top of this script)"
    exit 2
}
New-Item -ItemType Directory -Force $OutDir | Out-Null

$withQt = Test-Path (Join-Path $QtDir "lib\Qt6Core.lib")
$lines = @(
    "@echo off",
    "call `"$VcVars`" >nul 2>&1",
    "if errorlevel 1 exit /b 90",
    "cl /nologo /std:c++17 /permissive- /Zc:__cplusplus /EHsc /MD /utf-8 /W4 /O2 /Fo`"$OutDir\\`" /Fe`"$OutDir\test_media_move_policy.exe`" `"$here\test_media_move_policy.cpp`"",
    "if errorlevel 1 exit /b 1"
)
if ($withQt) {
    $lines += "cl /nologo /std:c++17 /permissive- /Zc:__cplusplus /EHsc /MD /utf-8 /W3 /O2 /I`"$QtDir\include`" /I`"$QtDir\include\QtCore`" /Fo`"$OutDir\\`" /Fe`"$OutDir\test_media_move_fs.exe`" `"$here\test_media_move_fs.cpp`" `"$app\mediamovefs.cpp`" /link `"$QtDir\lib\Qt6Core.lib`""
} else {
    Write-Host "[WARN] Qt not found at ${QtDir}: test_media_move_fs skipped"
}
$cmdFile = Join-Path $OutDir "build.cmd"
Set-Content -Path $cmdFile -Encoding ascii -Value $lines
cmd /c "`"$cmdFile`"" | Out-Host
$rc = $LASTEXITCODE

if ($rc -eq 0) {
    & "$OutDir\test_media_move_policy.exe"
    $rc = $LASTEXITCODE
}
if ($rc -eq 0 -and $withQt) {
    $env:PATH = (Join-Path $QtDir "bin") + ";" + $env:PATH
    $fsArgs = @([System.IO.Path]::GetTempPath())
    if ($SecondVolumeDir -ne "") { $fsArgs += $SecondVolumeDir }
    & "$OutDir\test_media_move_fs.exe" @fsArgs
    $rc = $LASTEXITCODE
}

Write-Host "=== summary ==="
if ($rc -eq 0) {
    Write-Host "media-move  PASS"
    exit 0
}
Write-Host "media-move  FAIL (rc=$rc)"
exit 1
