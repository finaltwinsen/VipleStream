@echo off
:: 用 Git Bash 跑 build.sh（真正的工作都在那支腳本裡）
setlocal
set "HERE=%~dp0"
set "BASH=C:\Program Files\Git\bin\bash.exe"
if not exist "%BASH%" (
  echo [build] Git Bash not found at "%BASH%"
  exit /b 1
)
"%BASH%" "%HERE%build.sh"
exit /b %ERRORLEVEL%
