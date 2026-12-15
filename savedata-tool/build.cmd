@echo off
rem PS5 savedata-tool build launcher (double-click to build).
rem For custom args, run:  build.cmd -Source main.c -Output savedata-tool.elf

cd /d "%~dp0"

powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0build.ps1" %*

echo.
pause
