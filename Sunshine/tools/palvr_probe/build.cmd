@echo off
setlocal EnableExtensions EnableDelayedExpansion

:: ============================================================================
:: build.cmd
:: §PALVR-DIRECT 探針 palvr_probe.exe。獨立於 server，用 MSVC 建，不進 Sunshine 的 cmake。
::
::   1. 從 repo 根目錄的 build-config.local.cmd 讀 VCVARS（與 uevr_mv_plugin 同一份）。
::   2. vcvars 之後用 CMake。有 Ninja 就用 Ninja，否則用 NMake Makefiles。
::   3. 產出：<repo_root>\temp\palvr_probe\palvr_probe.exe
:: ============================================================================

set "PROBE_DIR=%~dp0"
if "%PROBE_DIR:~-1%"=="\" set "PROBE_DIR=%PROBE_DIR:~0,-1%"

for %%I in ("%PROBE_DIR%\..\..\..") do set "REPO_ROOT=%%~fI"
set "ABI_HEADER=%PROBE_DIR%\..\..\src\vr\palvr_abi.h"
set "CONFIG_FILE=%REPO_ROOT%\build-config.local.cmd"

if not exist "%ABI_HEADER%" (
    echo [ERROR] palvr_abi.h not found next to the probe include path.
    exit /b 1
)

if not exist "%CONFIG_FILE%" (
    echo [ERROR] build-config.local.cmd not found at the repository root.
    echo         Copy build-config.template.cmd to build-config.local.cmd and set VCVARS.
    exit /b 1
)

call "%CONFIG_FILE%"

if not defined VCVARS (
    echo [ERROR] VCVARS is not defined in build-config.local.cmd.
    exit /b 1
)

if not exist "%VCVARS%" (
    echo [ERROR] VCVARS script does not exist.
    exit /b 1
)

echo [INFO] Initializing MSVC x64 environment...
call "%VCVARS%"
if errorlevel 1 (
    echo [ERROR] Failed to initialize MSVC environment.
    exit /b 1
)

set "OUT_DIR=%REPO_ROOT%\temp\palvr_probe"
set "BUILD_DIR=%OUT_DIR%\build"

if not exist "%BUILD_DIR%" mkdir "%BUILD_DIR%"

where ninja >nul 2>nul
if %errorlevel% equ 0 (
    set "CMAKE_GEN=Ninja"
) else (
    set "CMAKE_GEN=NMake Makefiles"
)

echo [INFO] Configuring palvr_probe with generator "%CMAKE_GEN%"...
cmake -S "%PROBE_DIR%" -B "%BUILD_DIR%" -G "%CMAKE_GEN%" ^
    -DCMAKE_BUILD_TYPE=Release ^
    -DCMAKE_RUNTIME_OUTPUT_DIRECTORY="%OUT_DIR%"
if errorlevel 1 (
    echo [ERROR] CMake configuration failed.
    exit /b 1
)

echo [INFO] Building palvr_probe.exe...
cmake --build "%BUILD_DIR%" --config Release --target palvr_probe
if errorlevel 1 (
    echo [ERROR] Build failed.
    exit /b 1
)

if not exist "%OUT_DIR%\palvr_probe.exe" (
    if exist "%BUILD_DIR%\palvr_probe.exe" copy /Y "%BUILD_DIR%\palvr_probe.exe" "%OUT_DIR%\" >nul
)
if not exist "%OUT_DIR%\palvr_probe.exe" (
    echo [ERROR] palvr_probe.exe was not produced.
    exit /b 1
)

echo [INFO] palvr_probe.exe is in temp\palvr_probe
exit /b 0
