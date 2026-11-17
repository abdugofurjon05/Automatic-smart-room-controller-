@echo off
REM ============================================================================
REM  Smart_Room_Controller - build, then simulate
REM
REM  ALWAYS rebuilds first, so you never simulate stale firmware.
REM ============================================================================
call "%~dp0build.bat"
if errorlevel 1 exit /b 1

echo.
echo ============================================================
echo  Simulate
echo ============================================================
echo.
echo  IN VS CODE (recommended - the Wokwi extension):
echo   1. F1 -^> "Wokwi: Select Config File" -^> pick
echo        %~dp0wokwi.toml
echo   2. F1 -^> "Wokwi: Start Simulator".  diagram.json is read
echo      from this folder: the whole room is already wired.
echo   3. Optional, the big picture, from the repository root:
echo        uv run tools/station/station.py --view smartroom
echo      (the room drawn live; click it, then s / a / b / 1-5).
echo.
echo  IN THE BROWSER (no extension):
echo   1. A Wokwi tab opens on the Nucleo-C031C6, and Notepad opens
echo      this folder's diagram.json.  Paste it into the tab's
echo      diagram.json, then F1 -^> "Upload Firmware and Start
echo      Simulation..." and pick  %~dp0Main.elf
echo.
echo  THEN: click the PIR sensor -^> "Simulate motion" (lamp on),
echo  drag the gas sensor's ppm slider (AC on/off), type  status
echo  or  clean now  in the serial monitor.
echo.
start "" notepad "%~dp0diagram.json"
start "" "https://wokwi.com/projects/new/st-nucleo-c031c6"
exit /b 0
