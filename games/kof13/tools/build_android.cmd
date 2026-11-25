@echo off
rem Android build of The King of Fighters XIII Global Match (libkof13.so + libkof13import.so + private\kof13\apk_nce\kof13.apk).
rem Usage: build_android.cmd [-Nce] [-Install] [-Release]
setlocal
cd /d "%~dp0..\..\.."
if exist "%CD%\private\venv\Scripts" set "PATH=%CD%\private\venv\Scripts;%PATH%"
if exist "%CD%\private\third_party\Vulkan-Headers-1.4.357" set "VULKAN_SDK=%CD%\private\third_party\Vulkan-Headers-1.4.357"
powershell -NoProfile -ExecutionPolicy Bypass -File android\build_apk.ps1 -Game kof13 %*
