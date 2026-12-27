# HostActionFlow test: MSVC + Qt Core/Network, no window. Builds outside the repo.
param(
    [string]$QtDir = "C:\Qt\6.10.3\msvc2022_64",
    [string]$VcVars = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
    [string]$OutDir = (Join-Path ([System.IO.Path]::GetTempPath()) "viple-host-action-flow")
)
$ErrorActionPreference = "Stop"
$app = (Resolve-Path (Join-Path $PSScriptRoot "..\..\app")).Path
$stubs = (Resolve-Path (Join-Path $PSScriptRoot "..\vr_preflight\stubs")).Path
New-Item -ItemType Directory -Force $OutDir | Out-Null
& "$QtDir\bin\moc.exe" "$app\backend\hostactionflow.h" -o "$OutDir\moc_hostactionflow.cpp"
if ($LASTEXITCODE -ne 0) { exit 2 }
Set-Content "$OutDir\build.cmd" -Encoding ascii -Value @(
    "@echo off", "call `"$VcVars`" >nul 2>&1",
    "cl /nologo /std:c++17 /permissive- /Zc:__cplusplus /EHsc /MD /utf-8 /W4 /O2 /I `"$stubs`" /I `"$app`" /I `"$app\backend`" /I `"$QtDir\include`" /I `"$QtDir\include\QtCore`" /I `"$QtDir\include\QtNetwork`" /Fo`"$OutDir\\`" /Fe`"$OutDir\flow.exe`" `"$PSScriptRoot\test_flow.cpp`" `"$app\backend\hostactionflow.cpp`" `"$app\backend\nvaddress.cpp`" `"$OutDir\moc_hostactionflow.cpp`" /link /LIBPATH:`"$QtDir\lib`" Qt6Core.lib Qt6Network.lib")
cmd /c "`"$OutDir\build.cmd`"" | Out-Host
if ($LASTEXITCODE -ne 0) { exit 2 }
$env:PATH = "$QtDir\bin;" + $env:PATH
& "$OutDir\flow.exe"
exit $LASTEXITCODE
