@echo off
rem Medal of Honor: Allied Assault Spearhead on the monitor, without VR (keyboard and mouse as usual)
cd /d "%~dp0"
if not exist moh_spearhead.exe (
    echo moh_spearhead.exe not found: extract the mod into the game folder, next to MOHAA.exe and moh_spearhead.exe
    pause
    exit /b 1
)
set PCVR_VR=off
start "" moh_spearhead.exe
