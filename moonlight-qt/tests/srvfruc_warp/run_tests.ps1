# 主機協力補幀的 D3D11 後端（srvfruc.cpp＋d3d11_srvfruc_warp.fxc）在有黑邊的畫面上的測試（test_srvfruc_warp.cpp）。
#
# 用法（在任何目錄都可以）：
#   pwsh moonlight-qt\tests\srvfruc_warp\run_tests.ps1
#   pwsh moonlight-qt\tests\srvfruc_warp\run_tests.ps1 -VcVars <vcvars64.bat> -OutDir <目錄> -ShaderDir <放 .fxc 的目錄>
#
# 用 WARP（軟體）裝置，不需要 GPU、Qt、SDL，也不開視窗。測的是 shaders 目錄裡已編好的 .fxc：改了 .hlsl 要先重編。
# 產物放 -OutDir（預設在系統暫存目錄），不寫進 repo。

param(
    [string]$VcVars = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
    [string]$OutDir = (Join-Path ([System.IO.Path]::GetTempPath()) "viple-srvfruc-warp-tests"),
    [string]$ShaderDir = (Join-Path $PSScriptRoot "..\..\app\shaders")
)

$ErrorActionPreference = "Stop"

$here = $PSScriptRoot
$app = (Resolve-Path (Join-Path $here "..\..\app")).Path   # srvfruc.cpp 會 include "streaming/frucsrvtriple.h"
$renderers = (Resolve-Path (Join-Path $here "..\..\app\streaming\video\ffmpeg-renderers")).Path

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
    "cl /nologo /std:c++17 /permissive- /Zc:__cplusplus /EHsc /MD /utf-8 /W4 /O2 /I`"$here\stub`" /I`"$renderers`" /I`"$app`" /Fo`"$OutDir\\`" /Fe`"$OutDir\test_srvfruc_warp.exe`" `"$here\test_srvfruc_warp.cpp`" `"$renderers\srvfruc.cpp`" d3d11.lib d3dcompiler.lib"
)
cmd /c "`"$cmdFile`"" | Out-Host
$rc = $LASTEXITCODE

if ($rc -eq 0) {
    & "$OutDir\test_srvfruc_warp.exe" (Resolve-Path $ShaderDir).Path
    $rc = $LASTEXITCODE
}

Write-Host "=== summary ==="
if ($rc -eq 0) {
    Write-Host "srvfruc-warp  PASS"
    exit 0
}
Write-Host "srvfruc-warp  FAIL (rc=$rc)"
exit 1
