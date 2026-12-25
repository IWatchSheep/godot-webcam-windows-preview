@echo off
rem Starts the webcam demo. The camera stays off until you press Start in the window.
setlocal
rem Set the GODOT environment variable, or edit this line, if Godot is somewhere else.
if not defined GODOT set "GODOT=C:\Godot\Godot_v4.8-stable_win64.exe"
set "PROJECT=%~dp0godot"
if not exist "%GODOT%" (
    echo Godot was not found at "%GODOT%"
    echo Set the GODOT environment variable to its full path, or edit this file.
    pause
    exit /b 1
)
if not exist "%PROJECT%\addons\webcam_interface\bin\webcam_interface.dll" (
    echo This is the source code, which does not include the built extension.
    echo.
    echo Download the ready-built ZIP, ending in windows-x64.zip, from the Releases page:
    echo https://github.com/IWatchSheep/godot-webcam-windows-preview/releases/latest
    echo.
    echo To build it yourself instead, see README.md.
    pause
    exit /b 1
)
if not exist "%PROJECT%\.godot\global_script_class_cache.cfg" (
    echo Preparing the project for its first run...
    rem Godot 4.8 can crash if it discovers an extension during import, so list it first.
    if not exist "%PROJECT%\.godot" mkdir "%PROJECT%\.godot"
    > "%PROJECT%\.godot\extension_list.cfg" echo res://addons/webcam_interface/webcam_interface.gdextension
    "%GODOT%" --headless --path "%PROJECT%" --import
)
start "" "%GODOT%" --path "%PROJECT%"
