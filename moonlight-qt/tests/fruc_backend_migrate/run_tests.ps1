# 補幀設定搬移、預設碼率與補幀命令列參數的測試。
#   test_fruc_backend_migrate  純邏輯（settings/frucbackendmigrate.h、settings/defaultbitrate.h），不需要 Qt
#   prefs_cli_test             真的 StreamingPreferences＋StreamCommandLineParser：載入舊設定、存檔、再載入，以及舊參數都收得下
#
# 用法（在任何目錄都可以）：
#   pwsh moonlight-qt\tests\fruc_backend_migrate\run_tests.ps1
#   pwsh moonlight-qt\tests\fruc_backend_migrate\run_tests.ps1 -VcVars <vcvars64.bat> -QtDir <Qt> -OutDir <目錄>
#   -CommonDir：moonlight-common-c 的 src（預設這個工作樹的；工作樹沒抓子模組時指到別處）
#
# 不需要 SDL 或 GPU。prefs_cli_test 的設定用 INI 放在暫存目錄，不碰登錄檔。
# 產物放 -OutDir（預設在系統暫存目錄），不寫進 repo。

param(
    [string]$VcVars = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
    [string]$QtDir = "C:\Qt\6.10.3\msvc2022_64",
    [string]$CommonDir = (Join-Path $PSScriptRoot "..\..\moonlight-common-c\moonlight-common-c\src"),
    [string]$OutDir = (Join-Path ([System.IO.Path]::GetTempPath()) "viple-fruc-backend-migrate-tests")
)

$ErrorActionPreference = "Stop"

$here = $PSScriptRoot
$app = (Resolve-Path (Join-Path $here "..\..\app")).Path

if (-not (Test-Path $VcVars)) {
    Write-Host "[ERROR] not found: $VcVars (see the parameters at the top of this script)"
    exit 2
}
New-Item -ItemType Directory -Force $OutDir | Out-Null

function Invoke-Msvc([string[]]$commandLines) {
    $cmdFile = Join-Path $OutDir "build.cmd"
    Set-Content -Path $cmdFile -Encoding ascii -Value (@(
        "@echo off",
        "call `"$VcVars`" >nul 2>&1",
        "if errorlevel 1 exit /b 90"
    ) + ($commandLines | ForEach-Object { $_; "if errorlevel 1 exit /b 1" }))
    cmd /c "`"$cmdFile`"" | Out-Host
    return $LASTEXITCODE
}

$failed = @()

Write-Host "=== migration rules and default bitrate (MSVC, no Qt) ==="
$rc = Invoke-Msvc "cl /nologo /std:c++17 /permissive- /Zc:__cplusplus /EHsc /MD /utf-8 /W4 /O2 /Fo`"$OutDir\\`" /Fe`"$OutDir\test_fruc_backend_migrate.exe`" `"$here\test_fruc_backend_migrate.cpp`""
if ($rc -eq 0) {
    & "$OutDir\test_fruc_backend_migrate.exe"
    $rc = $LASTEXITCODE
}
if ($rc -ne 0) { $failed += "test_fruc_backend_migrate (rc=$rc)" }

Write-Host "=== preferences and command line (MSVC + Qt6) ==="
$common = Resolve-Path $CommonDir -ErrorAction SilentlyContinue
if (-not (Test-Path "$QtDir\lib\Qt6Qml.lib") -or -not $common -or -not (Test-Path "$common\Limelight.h")) {
    Write-Host "[ERROR] Qt or moonlight-common-c not found (see the parameters at the top of this script)"
    $failed += "prefs_cli_test (missing dependency)"
}
else {
    $inc = "/I `"$app`" /I `"$common`" /I `"$app\..\libs\windows\include`" /I `"$app\..\libs\windows\include\x64\SDL2`" /I `"$QtDir\include`""
    foreach ($m in "QtCore", "QtGui", "QtQml", "QtQmlIntegration", "QtNetwork") { $inc += " /I `"$QtDir\include\$m`"" }
    $moc = "$OutDir\moc_streamingpreferences.cpp"
    $rc = Invoke-Msvc @(
        "`"$QtDir\bin\moc.exe`" -I `"$app`" -I `"$QtDir\include`" -I `"$QtDir\include\QtCore`" -I `"$QtDir\include\QtQml`" `"$app\settings\streamingpreferences.h`" -o `"$moc`"",
        ("cl /nologo /MP2 /std:c++17 /permissive- /Zc:__cplusplus /EHsc /MD /utf-8 /W3 /O2 /DUNICODE /D_UNICODE /DNDEBUG $inc /Fo`"$OutDir\\`" /Fe`"$OutDir\prefs_cli_test.exe`" " +
         "`"$here\prefs_cli_test.cpp`" `"$app\settings\streamingpreferences.cpp`" `"$app\cli\commandlineparser.cpp`" `"$moc`" " +
         "/link /LIBPATH:`"$QtDir\lib`" Qt6Core.lib Qt6Gui.lib Qt6Qml.lib Qt6Network.lib")
    )
    if ($rc -eq 0) {
        $savedPath = $env:PATH
        $env:PATH = "$QtDir\bin;" + $env:PATH
        & "$OutDir\prefs_cli_test.exe"
        $rc = $LASTEXITCODE
        $env:PATH = $savedPath
    }
    if ($rc -ne 0) { $failed += "prefs_cli_test (rc=$rc)" }
}

Write-Host "=== summary ==="
if ($failed.Count -eq 0) {
    Write-Host "fruc-backend-migrate  PASS"
    exit 0
}
Write-Host ("fruc-backend-migrate  FAIL: " + ($failed -join ", "))
exit 1
