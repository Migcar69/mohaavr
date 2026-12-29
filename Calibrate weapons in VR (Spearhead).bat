@echo off
rem Medal of Honor: Allied Assault Spearhead VR: weapon calibration session. Start SteamVR (OpenXR) first, with the
rem headset and both controllers on. This file goes in the game folder, next to moh_spearhead.exe.
rem The mod loads the Allied Assault training map with the Spearhead single-player weapons, opens the shooting ranges
rem and puts you at the pistol range.
cd /d "%~dp0"
if not exist moh_spearhead.exe (
    echo moh_spearhead.exe not found: extract the mod into the game folder, next to MOHAA.exe and moh_spearhead.exe
    pause
    exit /b 1
)
if not exist mainta\pcvr\calib.scr (
    echo mainta\pcvr\calib.scr not found: extract the whole zip into the game folder
    pause
    exit /b 1
)
set PCVR_VR=
set PCVR_CALIB=1
start "" moh_spearhead.exe
