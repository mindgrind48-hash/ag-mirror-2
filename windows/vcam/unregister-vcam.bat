@echo off
echo Unregistering AG Mirror Virtual Camera (requires Administrator)...
regsvr32 /u "%~dp0AGMirrorVCam.dll"
pause
