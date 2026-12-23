@echo off
rem VipleStream REVIEW-1224 S3-5, S3-9: build xfer_download_test.exe (MSVC + Qt 6; fix QT below if needed) and run it.
rem Usage: xfer_download_test.cmd [output dir]   (default <repo>\temp\xfer_download).
rem cmd.exe reads this file as ANSI: keep it ASCII-only with CRLF line endings.
setlocal
set QT=C:\Qt\6.10.3\msvc2022_64
set APP=%~dp0..\..\app
set OUT=%~1
if "%OUT%"=="" set OUT=%~dp0..\..\..\temp\xfer_download
if not exist "%OUT%" mkdir "%OUT%"
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%OUT%"
cl /nologo /std:c++17 /EHsc /utf-8 /permissive- /Zc:__cplusplus /MD /O2 /W3 /I"%APP%" /I"%QT%\include" /I"%QT%\include\QtCore" "%~dp0xfer_download_test.cpp" /Fe:xfer_download_test.exe /link /LIBPATH:"%QT%\lib" Qt6Core.lib > build.log 2>&1
if errorlevel 1 (
  type build.log
  exit /b 1
)
set PATH=%QT%\bin;%PATH%
"%OUT%\xfer_download_test.exe"
