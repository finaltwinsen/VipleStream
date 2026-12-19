# 12-13 client 修正的單元測試（startupsummary.h、launcherrorpolicy.h、frucfpspolicy.h、vr/vrdevsession.h）。
#
# 用法（在任何目錄都可以）：
#   pwsh moonlight-qt\tests\client_policies_1213\run_tests.ps1
#   pwsh moonlight-qt\tests\client_policies_1213\run_tests.ps1 -VcVars <vcvars64.bat> -OutDir <目錄>
#
# 只編這一個檔，不需要 Qt、SDL 或 GPU：header 是純邏輯。
# 產物放 -OutDir（預設在系統暫存目錄），不寫進 repo。

param(
    [string]$VcVars = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
    [string]$OutDir = (Join-Path ([System.IO.Path]::GetTempPath()) "viple-client-policies-1213-tests")
)

$ErrorActionPreference = "Stop"

$here = $PSScriptRoot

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
    "cl /nologo /std:c++17 /permissive- /Zc:__cplusplus /EHsc /MD /utf-8 /W4 /O2 /Fo`"$OutDir\\`" /Fe`"$OutDir\test_client_policies_1213.exe`" `"$here\test_client_policies_1213.cpp`""
)
cmd /c "`"$cmdFile`"" | Out-Host
$rc = $LASTEXITCODE

if ($rc -eq 0) {
    & "$OutDir\test_client_policies_1213.exe"
    $rc = $LASTEXITCODE
}

Write-Host "=== summary ==="
if ($rc -eq 0) {
    Write-Host "client-policies-1213  PASS"
    exit 0
}
Write-Host "client-policies-1213  FAIL (rc=$rc)"
exit 1
