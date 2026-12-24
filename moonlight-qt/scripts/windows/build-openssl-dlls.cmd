@echo off
setlocal
rem Rebuild the OpenSSL DLLs shipped with the Windows client (libcrypto-3-x64.dll, libssl-3-x64.dll) with MSVC.
rem   build-openssl-dlls.cmd <openssl source dir> <out dir>
rem Run it in a shell where vcvars64.bat has been called, with a native Windows perl (not the MSYS2 one),
rem nasm and jom on PATH. The source must be the official release archive below; check its SHA256 first:
rem   openssl-3.5.10.tar.gz  809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
rem Copy bin\*.dll and lib\*.lib from <out dir> to moonlight-qt\libs\windows\lib\x64 and include\openssl to
rem moonlight-qt\libs\windows\include\x64\openssl, then update docs\third_party\inventory.json (win-client-openssl).
rem 3.5 is the LTS series (supported until 2030-04-08) and keeps the same DLL names as 3.6.
if "%~2"=="" (echo usage: %~nx0 ^<openssl source dir^> ^<out dir^> & exit /b 1)
cd /d "%~1" || exit /b 1
rem The configuration, engine and module directories are compiled in. Point all of them below Program Files (not user
rem writable), never at the build machine, and do not load a configuration file or provider modules on our own. That is
rem why nothing is "installed": the files are copied out below.
perl Configure VC-WIN64A shared "--prefix=C:\Program Files\VipleStream\ssl" "--openssldir=C:\Program Files\VipleStream\ssl" no-autoload-config no-module no-apps no-tests no-docs || exit /b 2
rem /FS: parallel cl.exe processes share one .pdb. /d1trimfile and /PDBALTPATH keep local paths out of the DLLs.
set "CL=/FS /d1trimfile:%CD%\ %CL%"
set "LINK=/PDBALTPATH:%%_PDB%% %LINK%"
jom /NOLOGO -j6 build_libs || exit /b 3
mkdir "%~2\bin" "%~2\lib" "%~2\include" 2>nul
copy /y libcrypto-3-x64.dll "%~2\bin" >nul && copy /y libssl-3-x64.dll "%~2\bin" >nul || exit /b 4
copy /y libcrypto.lib "%~2\lib" >nul && copy /y libssl.lib "%~2\lib" >nul || exit /b 4
xcopy /e /i /y /q include\openssl "%~2\include\openssl" >nul || exit /b 4
copy /y ms\applink.c "%~2\include\openssl" >nul || exit /b 4
del /q "%~2\include\openssl\*.in" 2>nul
exit /b 0
