@echo off
rem The GTA IV render test: see README.txt.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0files\run-test.ps1" %*
echo.
pause
