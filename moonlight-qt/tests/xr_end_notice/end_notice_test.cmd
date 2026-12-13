@echo off
rem VipleStream VR-GAME-STUCK-NOTIFY: build end_notice_test.exe (MSVC + Qt 6; fix QT below if needed) and run it.
rem Usage: end_notice_test.cmd [output dir]   (default <repo>\temp\xr_end_notice)
rem cmd.exe reads this file as ANSI: keep it ASCII-only with CRLF line endings.
setlocal
set QT=C:\Qt\6.10.3\msvc2022_64
set APP=%~dp0..\..\app
set CC=%~dp0..\..\moonlight-common-c
set OUT=%~1
if "%OUT%"=="" set OUT=%~dp0..\..\..\temp\xr_end_notice
if not exist "%OUT%" mkdir "%OUT%"
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%OUT%"
cl /nologo /std:c++17 /EHsc /utf-8 /permissive- /Zc:__cplusplus /MD /O2 /I"%APP%" /I"%CC%" /I"%QT%\include" /I"%QT%\include\QtCore" "%~dp0end_notice_test.cpp" /Fe:end_notice_test.exe /link /LIBPATH:"%QT%\lib" Qt6Core.lib > end_notice_test_build.log 2>&1
if errorlevel 1 (
  type end_notice_test_build.log
  exit /b 1
)
set PATH=%QT%\bin;%PATH%
"%OUT%\end_notice_test.exe" "%APP%\languages"
