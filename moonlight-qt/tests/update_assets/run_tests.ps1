# 桌面 client 發行檔名選檔測試（test_rules.cpp，updateassetrules.h）。
#
# 用法（在任何目錄都可以）：
#   pwsh moonlight-qt\tests\update_assets\run_tests.ps1
#   pwsh moonlight-qt\tests\update_assets\run_tests.ps1 -QtDir <Qt 的 msvc 目錄> -VcVars <vcvars64.bat> -OutDir <目錄>
#
# 只編這一個檔，連結 Qt6Core。產物放 -OutDir（預設在系統暫存目錄），不寫進 repo。
# 不用 g++：這台機器的 Qt6Core 是 MSVC 套件，跟頭盔上的 GCC 不是同一套。
# 判斷邏輯在 header 裡，頭盔的 client 建置會把同一份 header 編進去。
# 不加 /WX：Qt 標頭自己的警告不該讓測試編不過。

param(
    [string]$QtDir = "C:\Qt\6.10.3\msvc2022_64",
    [string]$VcVars = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
    [string]$OutDir = (Join-Path ([System.IO.Path]::GetTempPath()) "viple-update-asset-tests")
)

$ErrorActionPreference = "Stop"

$here = $PSScriptRoot

foreach ($need in @("$QtDir\include\QtCore\qstring.h", "$QtDir\lib\Qt6Core.lib", $VcVars)) {
    if (-not (Test-Path $need)) {
        Write-Host "[ERROR] not found: $need (see the parameters at the top of this script)"
        exit 2
    }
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

Write-Host "=== update asset rules (MSVC + Qt6Core) ==="
$includes = "/I `"$QtDir\include`" /I `"$QtDir\include\QtCore`""
$rc = Invoke-Msvc "cl /nologo /std:c++17 /permissive- /Zc:__cplusplus /EHsc /MD /utf-8 /W4 /O2 $includes /Fo`"$OutDir\\`" /Fe`"$OutDir\test_rules.exe`" `"$here\test_rules.cpp`" /link /LIBPATH:`"$QtDir\lib`" Qt6Core.lib"
if ($rc -eq 0) {
    $savedPath = $env:PATH
    $env:PATH = "$QtDir\bin;" + $env:PATH
    & "$OutDir\test_rules.exe"
    $rc = $LASTEXITCODE
    $env:PATH = $savedPath
}

Write-Host "=== summary ==="
if ($rc -eq 0) {
    Write-Host "update-assets  PASS"
    exit 0
}
Write-Host "update-assets  FAIL (rc=$rc)"
exit 1
