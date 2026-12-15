# 主迴圈停頓看門狗判定的單元測試（test_input_stall_policy.cpp，inputstallpolicy.h；§LOGFIX-1215 LD-040）。
#
# 用法（在任何目錄都可以）：
#   pwsh moonlight-qt\tests\input_stall_policy\run_tests.ps1
#   pwsh moonlight-qt\tests\input_stall_policy\run_tests.ps1 -VcVars <vcvars64.bat> -OutDir <目錄>
#
# 只編這一個檔，不需要 Qt、SDL 或 GPU：header 是純邏輯。
# 產物放 -OutDir（預設在系統暫存目錄），不寫進 repo。

param(
    [string]$VcVars = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
    [string]$OutDir = (Join-Path ([System.IO.Path]::GetTempPath()) "viple-input-stall-policy-tests")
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
    "cl /nologo /std:c++17 /permissive- /Zc:__cplusplus /EHsc /MD /utf-8 /W4 /O2 /Fo`"$OutDir\\`" /Fe`"$OutDir\test_input_stall_policy.exe`" `"$here\test_input_stall_policy.cpp`""
)
cmd /c "`"$cmdFile`"" | Out-Host
$rc = $LASTEXITCODE

if ($rc -eq 0) {
    & "$OutDir\test_input_stall_policy.exe"
    $rc = $LASTEXITCODE
}

Write-Host "=== summary ==="
if ($rc -eq 0) {
    Write-Host "input-stall-policy  PASS"
    exit 0
}
Write-Host "input-stall-policy  FAIL (rc=$rc)"
exit 1
