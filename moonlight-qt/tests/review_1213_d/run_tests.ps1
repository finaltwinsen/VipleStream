# §REVIEW-1213 批次 D 的單元測試（backend/relaywsframe.h、streaming/xr/xrposeguard.h、backend/logredactor.cpp）。
#
# 用法（在任何目錄都可以）：
#   pwsh moonlight-qt\tests\review_1213_d\run_tests.ps1
#   pwsh moonlight-qt\tests\review_1213_d\run_tests.ps1 -VcVars <vcvars64.bat> -OutDir <目錄>
#
# test_review_1213_d.cpp 不需要 Qt、SDL 或 GPU（header 是純邏輯）；test_logredactor.cpp 要連 QtCore（-QtDir）。
# 產物放 -OutDir（預設在系統暫存目錄），不寫進 repo。

param(
    [string]$QtDir = "C:\Qt\6.10.3\msvc2022_64",
    [string]$VcVars = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
    [string]$OutDir = (Join-Path ([System.IO.Path]::GetTempPath()) "viple-review-1213-d-tests")
)

$ErrorActionPreference = "Stop"

$here = $PSScriptRoot
$backend = (Resolve-Path (Join-Path $here "..\..\app\backend")).Path

if (-not (Test-Path $VcVars)) {
    Write-Host "[ERROR] not found: $VcVars (see the parameters at the top of this script)"
    exit 2
}
New-Item -ItemType Directory -Force $OutDir | Out-Null

$cmdFile = Join-Path $OutDir "build.cmd"
Set-Content -Path $cmdFile -Encoding ascii -Value @(
    "@echo off",
    "call `"$VcVars`" >nul 2>&1",
    "if errorlevel 1 exit /b 90",
    "cl /nologo /std:c++17 /permissive- /Zc:__cplusplus /EHsc /MD /utf-8 /W4 /O2 /Fo`"$OutDir\\`" /Fe`"$OutDir\test_review_1213_d.exe`" `"$here\test_review_1213_d.cpp`"",
    "if errorlevel 1 exit /b 1",
    "cl /nologo /std:c++17 /permissive- /Zc:__cplusplus /EHsc /MD /utf-8 /W3 /O2 /I `"$backend`" /I `"$QtDir\include`" /I `"$QtDir\include\QtCore`" /Fo`"$OutDir\\`" /Fe`"$OutDir\test_logredactor.exe`" `"$here\test_logredactor.cpp`" `"$backend\logredactor.cpp`" /link /LIBPATH:`"$QtDir\lib`" Qt6Core.lib"
)
cmd /c "`"$cmdFile`"" | Out-Host
$rc = $LASTEXITCODE

if ($rc -eq 0) {
    & "$OutDir\test_review_1213_d.exe"
    $rc = $LASTEXITCODE
}
if ($rc -eq 0) {
    $savedPath = $env:PATH
    $env:PATH = "$QtDir\bin;" + $env:PATH
    & "$OutDir\test_logredactor.exe"
    $rc = $LASTEXITCODE
    $env:PATH = $savedPath
}

Write-Host "=== summary ==="
if ($rc -eq 0) {
    Write-Host "review-1213-d  PASS"
    exit 0
}
Write-Host "review-1213-d  FAIL (rc=$rc)"
exit 1
