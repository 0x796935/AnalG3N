@echo off
setlocal
cd /d "%~dp0"
title AnalG3N installer
set "PATH=%~dp0platform-tools;%LOCALAPPDATA%\Android\Sdk\platform-tools;%PATH%"

rem Single click: find Python 3 (or install it for this user), then install without questions.
rem With arguments (e.g. --uninstall, --menu) they are passed through unchanged instead.
call :find_python
if not defined PYEXE (
    echo Python 3 is not installed. Installing it for this user, one time only...
    winget install -e --id Python.Python.3.12 --scope user --silent --accept-package-agreements --accept-source-agreements >nul 2>nul
    call :find_python
)
if not defined PYEXE (
    powershell -NoProfile -ExecutionPolicy Bypass -Command "$ProgressPreference='SilentlyContinue'; Invoke-WebRequest 'https://www.python.org/ftp/python/3.12.8/python-3.12.8-amd64.exe' -OutFile \"$env:TEMP\analg3n-python.exe\"" && "%TEMP%\analg3n-python.exe" /quiet InstallAllUsers=0 PrependPath=0 Include_test=0
    call :find_python
)
if not defined PYEXE (
    echo [FAIL] Python 3 could not be installed automatically.
    echo        Install it from https://www.python.org/downloads/ and run this file again.
    pause
    exit /b 1
)

set "ARGS=%*"
if not defined ARGS set "ARGS=--yes"
%PYEXE% installer.py %ARGS%
set "RC=%ERRORLEVEL%"
echo.
pause
exit /b %RC%

rem Real Python 3 only (the Microsoft Store stub on PATH fails "-c pass"); a local .venv wins.
:find_python
set "PYEXE="
if exist ".venv\Scripts\python.exe" set "PYEXE=".venv\Scripts\python.exe""
if not defined PYEXE for /d %%d in ("%LOCALAPPDATA%\Programs\Python\Python3*") do if exist "%%d\python.exe" set "PYEXE="%%d\python.exe""
if not defined PYEXE for /d %%d in ("C:\Python3*") do if exist "%%d\python.exe" set "PYEXE="%%d\python.exe""
if not defined PYEXE for /d %%d in ("%ProgramFiles%\Python3*") do if exist "%%d\python.exe" set "PYEXE="%%d\python.exe""
if not defined PYEXE (
    python -c "pass" >nul 2>nul
    if not errorlevel 1 set "PYEXE=python"
)
if not defined PYEXE (
    py -3 -c "pass" >nul 2>nul
    if not errorlevel 1 set "PYEXE=py -3"
)
exit /b 0
