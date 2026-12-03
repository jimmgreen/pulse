@echo off
setlocal
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%~dp0Start-PhoneLinkReview.ps1" %*
exit /b %ERRORLEVEL%
