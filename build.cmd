@echo off
rem PS5 payload build launcher (double-click to build).
rem For custom args, run:  build.cmd -Source main.c -Output hello.elf

cd /d "%~dp0"

powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0build.ps1" %*

echo.
pause
