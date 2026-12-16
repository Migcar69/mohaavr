@echo off
rem Medal of Honor: Allied Assault on the monitor, without VR (keyboard and mouse as usual)
cd /d "%~dp0"
if not exist MOHAA.exe (
    echo MOHAA.exe not found: extract the mod into the game folder, next to MOHAA.exe
    pause
    exit /b 1
)
set PCVR_VR=off
start "" MOHAA.exe
