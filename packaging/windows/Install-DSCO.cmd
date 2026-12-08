@echo off
rem Set execution policy for this installer process only.
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" -OfferWslSetup %*
if errorlevel 1 (
    echo DSCO setup did not finish.
    pause
    exit /b 1
)
pause
