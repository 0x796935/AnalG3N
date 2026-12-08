@echo off
setlocal
cd /d "%~dp0"
set "PATH=%LOCALAPPDATA%\Android\Sdk\platform-tools;%~dp0platform-tools;%PATH%"

where python >nul 2>&1
if errorlevel 1 (
    echo [FEHLER] Python 3 wurde nicht gefunden. Bitte Python 3 installieren.
    pause
    exit /b 1
)

python -c "import usb.core" >nul 2>&1
if errorlevel 1 (
    if exist ".venv\Scripts\python.exe" (
        set "PY=.venv\Scripts\python.exe"
    ) else (
        echo [INFO] Installiere pyusb in lokales .venv...
        python -m venv .venv >nul 2>&1
        if exist ".venv\Scripts\pip.exe" (
            .venv\Scripts\pip.exe install --quiet pyusb >nul 2>&1
            set "PY=.venv\Scripts\python.exe"
        ) else (
            set "PY=python"
        )
    )
) else (
    set "PY=python"
)

"%PY%" installer.py %*
echo.
pause
