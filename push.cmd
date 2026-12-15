@echo off
rem Push this repo to GitHub through the local proxy (127.0.0.1:5780).
rem Usage: double-click, or  push.cmd  [extra git push args]

cd /d "%~dp0"

set "http_proxy=http://127.0.0.1:5780"
set "https_proxy=http://127.0.0.1:5780"

git push %*

echo.
pause
