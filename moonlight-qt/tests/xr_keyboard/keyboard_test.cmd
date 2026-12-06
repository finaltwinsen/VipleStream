@echo off
rem VipleStream KBD-CAPS / KBD-NUMPAD: build keyboard_test.exe (MSVC + Qt 6; fix QT below if needed) and run it.
rem Usage: keyboard_test.cmd [output dir]   (default <repo>\temp\xr_keyboard; the six key faces are saved there as PNG)
rem cmd.exe reads this file as ANSI: keep it ASCII-only with CRLF line endings.
setlocal
set QT=C:\Qt\6.10.3\msvc2022_64
set APP=%~dp0..\..\app
set OUT=%~1
if "%OUT%"=="" set OUT=%~dp0..\..\..\temp\xr_keyboard
if not exist "%OUT%" mkdir "%OUT%"
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%OUT%"
cl /nologo /std:c++17 /EHsc /utf-8 /permissive- /Zc:__cplusplus /MD /I"%APP%" /I"%QT%\include" /I"%QT%\include\QtCore" /I"%QT%\include\QtGui" "%~dp0keyboard_test.cpp" "%APP%\streaming\xr\xrkeyboard.cpp" /Fe:keyboard_test.exe /link /LIBPATH:"%QT%\lib" Qt6Core.lib Qt6Gui.lib > keyboard_test_build.log 2>&1
if errorlevel 1 (
  type keyboard_test_build.log
  exit /b 1
)
set PATH=%QT%\bin;%PATH%
set QT_QPA_PLATFORM=offscreen
set QT_QPA_FONTDIR=%WINDIR%\Fonts
"%OUT%\keyboard_test.exe" "%OUT%"
