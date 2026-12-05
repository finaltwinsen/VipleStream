# §TS-RELAY：開場檢查接上假的打洞函式的測試（test_preflight_punch.cpp）——Windows 開發機用。
#
# 用法（在任何目錄都可以）：
#   pwsh moonlight-qt\tests\ts_relay\run_qt_test.ps1
#   pwsh moonlight-qt\tests\ts_relay\run_qt_test.ps1 -QtDir <Qt 的 msvc 目錄> -VcVars <vcvars64.bat> -OutDir <目錄>
#
# 只編 test_preflight_punch.cpp 與 app\backend\vrpreflightcheck.cpp（自己跑 moc），SDL_compat.h 用
# ..\vr_preflight\stubs 的替身。產物放 -OutDir（預設在系統暫存目錄），不寫進 repo；跟專案的 build script 無關。
# 純邏輯的那一組（重試排程、頻率閘門、畫面狀態）在同目錄的 run_tests.sh，只需要 g++。

param(
    [string]$QtDir = "C:\Qt\6.10.3\msvc2022_64",
    [string]$VcVars = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
    [string]$OutDir = (Join-Path ([System.IO.Path]::GetTempPath()) "viple-ts-relay-tests")
)

$ErrorActionPreference = "Stop"

$here = $PSScriptRoot
$qtRoot = (Resolve-Path (Join-Path $here "..\..")).Path          # moonlight-qt
$backend = Join-Path $qtRoot "app\backend"
$stubs = Join-Path $qtRoot "tests\vr_preflight\stubs"

foreach ($need in @("$QtDir\bin\moc.exe", $VcVars)) {
    if (-not (Test-Path $need)) {
        Write-Host "[ERROR] not found: $need (see the parameters at the top of this script)"
        exit 2
    }
}
New-Item -ItemType Directory -Force $OutDir | Out-Null

& "$QtDir\bin\moc.exe" "$backend\vrpreflightcheck.h" -o "$OutDir\moc_vrpreflightcheck.cpp"
if ($LASTEXITCODE -ne 0) {
    exit 1
}

$includes = "/I `"$stubs`" /I `"$qtRoot\app`" /I `"$backend`" /I `"$QtDir\include`" /I `"$QtDir\include\QtCore`" /I `"$QtDir\include\QtNetwork`""
$sources = "`"$here\test_preflight_punch.cpp`" `"$backend\vrpreflightcheck.cpp`" `"$OutDir\moc_vrpreflightcheck.cpp`""
$cmdFile = Join-Path $OutDir "msvc_step.cmd"
Set-Content -Path $cmdFile -Encoding ascii -Value @(
    "@echo off",
    "call `"$VcVars`" >nul 2>&1",
    "if errorlevel 1 exit /b 90",
    "cl /nologo /std:c++17 /permissive- /Zc:__cplusplus /EHsc /MD /utf-8 /W4 /O2 $includes /Fo`"$OutDir\\`" /Fe`"$OutDir\test_preflight_punch.exe`" $sources /link /LIBPATH:`"$QtDir\lib`" Qt6Core.lib Qt6Network.lib"
)
cmd /c "`"$cmdFile`"" | Out-Host
if ($LASTEXITCODE -ne 0) {
    Write-Host "preflight punch: FAIL (build)"
    exit 1
}

$savedPath = $env:PATH
$env:PATH = "$QtDir\bin;" + $env:PATH
& "$OutDir\test_preflight_punch.exe"
$rc = $LASTEXITCODE
$env:PATH = $savedPath
Write-Host ("preflight punch: " + $(if ($rc -eq 0) { "PASS" } else { "FAIL (rc=$rc)" }))
exit $rc
