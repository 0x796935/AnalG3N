@echo off
cd /d "%~dp0"
if "%~1"=="" (
    call install.bat --menu
) else (
    call install.bat %*
)
