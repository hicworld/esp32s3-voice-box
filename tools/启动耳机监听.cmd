@echo off
setlocal
chcp 65001 >nul
cd /d "%~dp0.."
if "%~1"=="" (
    python "%~dp0monitor_server.py"
) else (
    python "%~dp0monitor_server.py" --device "%~1"
)
pause
