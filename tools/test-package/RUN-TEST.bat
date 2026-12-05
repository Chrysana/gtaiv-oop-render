@echo off
rem The GTA IV render test: see README.txt.
rem As administrator, so the memory watcher can read the game's memory even
rem when the game runs as administrator (Steam or a launcher can make it so).
rem If Windows' prompt is declined, the test runs anyway, maybe without the
rem memory readings. "elevated" marks the copy started as administrator, so
rem it never asks twice.
if /i "%~1"=="elevated" goto run
fltmc >nul 2>&1
if not errorlevel 1 goto run
powershell -NoProfile -Command "try { Start-Process -FilePath \"%~f0\" -ArgumentList 'elevated' -Verb RunAs -ErrorAction Stop; exit 0 } catch { exit 1 }"
if not errorlevel 1 exit /b
echo Not running as administrator: the memory readings may be missing.
:run
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0files\run-test.ps1"
echo.
pause
