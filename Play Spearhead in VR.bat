@echo off
rem Medal of Honor: Allied Assault Spearhead VR: start SteamVR (OpenXR) first, with the headset and both controllers on.
rem This file goes in the game folder, next to moh_spearhead.exe.
cd /d "%~dp0"
if not exist moh_spearhead.exe (
    echo moh_spearhead.exe not found: extract the mod into the game folder, next to MOHAA.exe and moh_spearhead.exe
    pause
    exit /b 1
)
set PCVR_VR=
start "" moh_spearhead.exe
