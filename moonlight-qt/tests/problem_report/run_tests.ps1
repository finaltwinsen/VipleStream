# 桌面版問題回報的離線測試（backend/logredactor.cpp 的 §REPORT-TOKEN、backend/issuesanitizer.cpp、backend/qrcodegen.cpp）。
#
# 用法（在任何目錄都可以）：
#   pwsh moonlight-qt\tests\problem_report\run_tests.ps1
#   pwsh moonlight-qt\tests\problem_report\run_tests.ps1 -QtDir <Qt 的 msvc 目錄> -VcVars <vcvars64.bat> -OutDir <目錄>
#
# 要連 QtCore 與 QtGui（QImage），不開視窗、不需要 GPU。產物放 -OutDir（預設在系統暫存目錄），不寫進 repo。
#
# QR 的黃金樣本失敗時（改了 qrcodegen.cpp 的做法）：不要直接改黃金值。先把同一段網址的影像存成 PNG，
# 用離線解碼器解回原文確認，例如 Python：
#   import zxingcpp, cv2; img = cv2.imread("qr.png", 0)
#   zxingcpp.read_barcodes(img)[0].text; cv2.QRCodeDetector().detectAndDecode(img)[0]
# 兩個都解得回原文再更新黃金值。

param(
    [string]$QtDir = "C:\Qt\6.10.3\msvc2022_64",
    [string]$VcVars = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
    [string]$OutDir = (Join-Path ([System.IO.Path]::GetTempPath()) "viple-problem-report-tests")
)

$ErrorActionPreference = "Stop"

$here = $PSScriptRoot
$backend = (Resolve-Path (Join-Path $here "..\..\app\backend")).Path

if (-not (Test-Path $VcVars)) {
    Write-Host "[ERROR] not found: $VcVars (see the parameters at the top of this script)"
    exit 2
}
if (-not (Test-Path "$QtDir\lib\Qt6Gui.lib")) {
    Write-Host "[ERROR] not found: $QtDir\lib\Qt6Gui.lib (see the parameters at the top of this script)"
    exit 2
}
New-Item -ItemType Directory -Force $OutDir | Out-Null

$cmdFile = Join-Path $OutDir "build.cmd"
Set-Content -Path $cmdFile -Encoding ascii -Value @(
    "@echo off",
    "call `"$VcVars`" >nul 2>&1",
    "if errorlevel 1 exit /b 90",
    "cl /nologo /std:c++17 /permissive- /Zc:__cplusplus /EHsc /MD /utf-8 /W3 /O2 /I `"$backend`" /I `"$QtDir\include`" /I `"$QtDir\include\QtCore`" /I `"$QtDir\include\QtGui`" /Fo`"$OutDir\\`" /Fe`"$OutDir\test_problem_report.exe`" `"$here\test_problem_report.cpp`" `"$backend\logredactor.cpp`" `"$backend\issuesanitizer.cpp`" `"$backend\qrcodegen.cpp`" /link /LIBPATH:`"$QtDir\lib`" Qt6Core.lib Qt6Gui.lib"
)
cmd /c "`"$cmdFile`"" | Out-Host
$rc = $LASTEXITCODE

if ($rc -eq 0) {
    $savedPath = $env:PATH
    $env:PATH = "$QtDir\bin;" + $env:PATH
    & "$OutDir\test_problem_report.exe"
    $rc = $LASTEXITCODE
    $env:PATH = $savedPath
}

Write-Host "=== summary ==="
if ($rc -eq 0) {
    Write-Host "problem-report  PASS"
    exit 0
}
Write-Host "problem-report  FAIL (rc=$rc)"
exit 1
