@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem Builds the port from your own disc image: drag the .iso or .rvz onto this file,
rem or put it in this folder and double-click this file. For Maniac and the Japanese
rem voices, do the same with the USA and the Japanese disc image together.
rem Uses Windows' own Linux support (WSL) with a separate system named "FEPoR".
rem To remove that system later:  wsl --unregister FEPoR
setlocal DisableDelayedExpansion
title FEPoR-Switch
set "FEPOR_ISO=%~f1"
set "FEPOR_ISO2=%~f2"
set "SHOW_ROOT=%~dp0"
set "WSLENV=FEPOR_ISO/p:FEPOR_ISO2/p:SHOW_ROOT"
set "WSL_UTF8=1"

wsl --version >nul 2>&1
if errorlevel 1 goto needwsl

wsl -d FEPoR -u root -- true >nul 2>&1
if not errorlevel 1 goto build
echo Setting up a small Linux system for the build (first time only) ...
wsl --install -d Ubuntu-24.04 --name FEPoR --no-launch
wsl -d FEPoR -u root -- true >nul 2>&1
if errorlevel 1 goto wslfailed

:build
wsl --cd "%~dp0." -d FEPoR -u root -- bash tools/wsl_build.sh
if errorlevel 1 goto failed
explorer "%~dp0sd-card"
echo.
pause
exit /b 0

:needwsl
echo Windows' Linux support (WSL) is missing or too old.
echo.
echo  1. Right-click the Start button and open "Terminal (Admin)".
echo  2. Type:  wsl --install --no-distribution
echo     If it is already installed, type:  wsl --update
echo  3. Restart the PC, then start this file again.
goto end

:wslfailed
echo.
echo Could not set up the Linux system. Open a Terminal, type  wsl --update
echo and restart the PC, then start this file again.
goto end

:failed
echo.
echo The build did not finish. The messages above say why.

:end
echo.
pause
exit /b 1
