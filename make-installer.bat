@echo off
rem Kdenlive (MCP) installer builder. Double-click to run. Options: packaging\windows\make-installer.ps1
rem Per-PC settings (KDENLIVE_CRAFT_ROOT etc.): make-installer.local.bat
if exist "%~dp0make-installer.local.bat" call "%~dp0make-installer.local.bat"
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0packaging\windows\make-installer.ps1" %*
set "RESULT=%ERRORLEVEL%"
if not defined KDENLIVE_INSTALLER_NOPAUSE pause
exit /b %RESULT%
