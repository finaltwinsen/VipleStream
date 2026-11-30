@echo off
rem VipleStream XR-HOTKEYS: build panel_render.exe (MSVC + Qt 6; fix QT below if needed) and render the five hotkey panels.
rem Usage: panel_render.cmd [language .qm]. Output: <repo>\temp\xr_hotkeys\
rem cmd.exe reads this file as ANSI: keep it ASCII-only with CRLF line endings.
setlocal
set QT=C:\Qt\6.10.3\msvc2022_64
set APP=%~dp0..\..\app
set OUT=%~dp0..\..\..\temp\xr_hotkeys
if not exist "%OUT%" mkdir "%OUT%"
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%OUT%"
cl /nologo /std:c++17 /EHsc /utf-8 /permissive- /Zc:__cplusplus /MD /I"%APP%" /I"%QT%\include" /I"%QT%\include\QtCore" /I"%QT%\include\QtGui" "%~dp0panel_render.cpp" "%APP%\streaming\xr\xrhotkeys.cpp" /Fe:panel_render.exe /link /LIBPATH:"%QT%\lib" Qt6Core.lib Qt6Gui.lib > panel_render_build.log 2>&1
if errorlevel 1 (
  type panel_render_build.log
  exit /b 1
)
set PATH=%QT%\bin;%PATH%
set QT_QPA_PLATFORM=offscreen
set QT_QPA_FONTDIR=%WINDIR%\Fonts
"%OUT%\panel_render.exe" "%OUT%" %1
