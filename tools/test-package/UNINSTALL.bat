@echo off
rem Puts the game folder back the way it was, if a test run was interrupted.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0files\run-test.ps1" -Uninstall %*
echo.
pause
