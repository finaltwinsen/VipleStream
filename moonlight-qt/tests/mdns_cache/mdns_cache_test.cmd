@echo off
rem VipleStream REVIEW-1224 S3-3: build mdns_cache_test.exe (MSVC + Qt 6; fix QT below if needed) and run it. No sockets are opened.
rem Usage: mdns_cache_test.cmd [output dir] [qmdnsengine dir]   (default <repo>\temp\mdns_cache and moonlight-qt\qmdnsengine)
rem cmd.exe reads this file as ANSI: keep it ASCII-only with CRLF line endings.
setlocal
set QT=C:\Qt\6.10.3\msvc2022_64
set OUT=%~1
if "%OUT%"=="" set OUT=%~dp0..\..\..\temp\mdns_cache
set ENGINE=%~2
if "%ENGINE%"=="" set ENGINE=%~dp0..\..\qmdnsengine
set SRC=%ENGINE%\qmdnsengine\src
if not exist "%OUT%" mkdir "%OUT%"
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%OUT%"
del /q moc_*.cpp 2>nul
for %%H in (abstractserver browser cache resolver) do "%QT%\bin\moc.exe" "%SRC%\include\qmdnsengine\%%H.h" -o moc_%%H.cpp || exit /b 1
for %%H in (browser_p cache_p resolver_p) do "%QT%\bin\moc.exe" "%SRC%\src\%%H.h" -o moc_%%H.cpp || exit /b 1
cl /nologo /std:c++17 /EHsc /utf-8 /permissive- /Zc:__cplusplus /MD /O2 /W3 /wd4996 /MP /DQT_NO_SIGNALS_SLOTS_KEYWORDS=1 /DQMDNSENGINE_STATIC ^
  /I"%SRC%\include" /I"%ENGINE%" /I"%SRC%\src" /I"%QT%\include" /I"%QT%\include\QtCore" /I"%QT%\include\QtNetwork" ^
  "%~dp0mdns_cache_test.cpp" "%SRC%\src\abstractserver.cpp" "%SRC%\src\bitmap.cpp" "%SRC%\src\browser.cpp" "%SRC%\src\cache.cpp" "%SRC%\src\dns.cpp" "%SRC%\src\mdns.cpp" ^
  "%SRC%\src\message.cpp" "%SRC%\src\query.cpp" "%SRC%\src\record.cpp" "%SRC%\src\resolver.cpp" "%SRC%\src\service.cpp" ^
  moc_abstractserver.cpp moc_browser.cpp moc_cache.cpp moc_resolver.cpp moc_browser_p.cpp moc_cache_p.cpp moc_resolver_p.cpp ^
  /Fe:mdns_cache_test.exe /link /LIBPATH:"%QT%\lib" Qt6Core.lib Qt6Network.lib > build.log 2>&1
if errorlevel 1 (
  type build.log
  exit /b 1
)
set PATH=%QT%\bin;%PATH%
"%OUT%\mdns_cache_test.exe"
