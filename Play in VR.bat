@echo off
rem Medal of Honor: Allied Assault VR: start SteamVR (OpenXR) first, with the headset and both controllers on.
rem This file goes in the game folder, next to MOHAA.exe.
cd /d "%~dp0"
if not exist MOHAA.exe (
    echo MOHAA.exe not found: extract the mod into the game folder, next to MOHAA.exe
    pause
    exit /b 1
)
set PCVR_VR=
start "" MOHAA.exe
