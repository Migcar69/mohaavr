@echo off
rem Medal of Honor: Allied Assault VR: weapon calibration session. Start SteamVR (OpenXR) first, with the headset
rem and both controllers on. This file goes in the game folder, next to MOHAA.exe.
rem The mod loads the training map with all weapons, opens the shooting ranges and puts you at the pistol range.
cd /d "%~dp0"
if not exist MOHAA.exe (
    echo MOHAA.exe not found: extract the mod into the game folder, next to MOHAA.exe
    pause
    exit /b 1
)
if not exist main\pcvr\calib.scr (
    echo main\pcvr\calib.scr not found: extract the whole zip into the game folder
    pause
    exit /b 1
)
set PCVR_VR=
set PCVR_CALIB=1
start "" MOHAA.exe
