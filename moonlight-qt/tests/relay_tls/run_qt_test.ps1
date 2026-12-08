# §RELAY-TLS：Qt client 連 relay 的憑證驗證測試（test_relay_tls.cpp）——Windows 開發機用。
#
# 用法（在任何目錄都可以）：
#   pwsh moonlight-qt\tests\relay_tls\run_qt_test.ps1
#   pwsh moonlight-qt\tests\relay_tls\run_qt_test.ps1 -QtDir <Qt 的 msvc 目錄> -VcVars <vcvars64.bat> -OpenSsl <openssl.exe> -OutDir <目錄>
#   pwsh moonlight-qt\tests\relay_tls\run_qt_test.ps1 -TlsBackend schannel  # 預設 openssl（§TLS-OPENSSL，跟出貨的 client 一樣）
#
# 只編 test_relay_tls.cpp 與 app\backend\relaytls.cpp（沒有 Q_OBJECT，不必跑 moc），SDL_log.h 用 stubs\ 的替身。
# 假 relay 是 `openssl s_server`（測試自己開、自己關），憑證也是測試用 openssl 產生的，所以需要一個 openssl.exe。
# 產物放 -OutDir（預設在系統暫存目錄），不寫進 repo；跟專案的 build script 無關。

param(
    [string]$QtDir = "C:\Qt\6.10.3\msvc2022_64",
    [string]$VcVars = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
    [string]$OpenSsl = "C:\msys64\ucrt64\bin\openssl.exe",
    [string]$OutDir = (Join-Path ([System.IO.Path]::GetTempPath()) "viple-relay-tls-tests"),
    [string]$TlsBackend = "openssl"
)

$ErrorActionPreference = "Stop"

$here = $PSScriptRoot
$qtRoot = (Resolve-Path (Join-Path $here "..\..")).Path          # moonlight-qt
$backend = Join-Path $qtRoot "app\backend"
$stubs = Join-Path $here "stubs"

foreach ($need in @("$QtDir\bin\Qt6Network.dll", $VcVars, $OpenSsl)) {
    if (-not (Test-Path $need)) {
        Write-Host "[ERROR] not found: $need (see the parameters at the top of this script)"
        exit 2
    }
}
$work = Join-Path $OutDir "work"
if (Test-Path $work) {
    Remove-Item -Recurse -Force $work
}
New-Item -ItemType Directory -Force $work | Out-Null

$includes = "/I `"$stubs`" /I `"$backend`" /I `"$QtDir\include`" /I `"$QtDir\include\QtCore`" /I `"$QtDir\include\QtNetwork`""
$sources = "`"$here\test_relay_tls.cpp`" `"$backend\relaytls.cpp`""
$cmdFile = Join-Path $OutDir "msvc_step.cmd"
Set-Content -Path $cmdFile -Encoding ascii -Value @(
    "@echo off",
    "call `"$VcVars`" >nul 2>&1",
    "if errorlevel 1 exit /b 90",
    "cl /nologo /std:c++17 /permissive- /Zc:__cplusplus /EHsc /MD /utf-8 /W4 /O2 $includes /Fo`"$OutDir\\`" /Fe`"$OutDir\test_relay_tls.exe`" $sources /link /LIBPATH:`"$QtDir\lib`" Qt6Core.lib Qt6Network.lib"
)
cmd /c "`"$cmdFile`"" | Out-Host
if ($LASTEXITCODE -ne 0) {
    Write-Host "relay tls: FAIL (build)"
    exit 1
}

$savedPath = $env:PATH
# OpenSSL 後端要找得到 libssl-3-x64.dll／libcrypto-3-x64.dll：用 client 出貨的那一份（libs\windows\lib\x64）
$env:PATH = "$QtDir\bin;" + (Join-Path $qtRoot "libs\windows\lib\x64") + ";" + $env:PATH
& "$OutDir\test_relay_tls.exe" $work $OpenSsl $TlsBackend
$rc = $LASTEXITCODE
$env:PATH = $savedPath
Write-Host ("relay tls: " + $(if ($rc -eq 0) { "PASS" } else { "FAIL (rc=$rc)" }))
exit $rc
