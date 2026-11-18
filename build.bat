@echo off
REM ============================================================================
REM  Smart Room Controller - build
REM
REM  Every *.c in this folder is compiled: Main.c, shell.c (platform), app.c
REM  (the room's rules), room_io.c (PIR, relays, vacuum), tm1637.c (clock),
REM  health.c, wdog.c, prof.c.  From lib\:
REM    retarget  the C library stubs (its weak polled _write is replaced by uart's)
REM    os        the kernel          uart + proto   interrupt UART, $frames
REM    i2c oled  the display         adc pad        buttons + the air sensor ADC
REM    beep      the buzzer, TIM3
REM    keys kbd  the station's keys ($KEY)          mirror  the OLED as $FB
REM  and startup\startup.c + startup\link.ld for the STM32C031C6 (Cortex-M0+).
REM  Writes Main.elf (Wokwi and GDB), Main.hex and Main.bin.
REM
REM  The compiler is the only thing not in this folder (it is ~230 MB).
REM  It is looked for, in this order:
REM    1. %ARM_GCC_PATH%            a folder holding arm-none-eabi-gcc.exe
REM    2. ..\soc3050code\tools\arm-toolchain\bin   the course repository,
REM                                 cloned next to this folder
REM    3. arm-none-eabi-gcc on PATH (the xPack or Arm GNU Toolchain)
REM ============================================================================
setlocal enabledelayedexpansion
cd /d "%~dp0"

set "ARMBIN="
if defined ARM_GCC_PATH if exist "%ARM_GCC_PATH%\arm-none-eabi-gcc.exe" set "ARMBIN=%ARM_GCC_PATH%"
if not defined ARMBIN if exist "..\soc3050code\tools\arm-toolchain\bin\arm-none-eabi-gcc.exe" set "ARMBIN=..\soc3050code\tools\arm-toolchain\bin"
if not defined ARMBIN for %%G in (arm-none-eabi-gcc.exe) do if not "%%~$PATH:G"=="" set "ARMBIN=%%~dp$PATH:G."
if not defined ARMBIN (
    echo ERROR: arm-none-eabi-gcc not found.
    echo   Set ARM_GCC_PATH to the folder that holds arm-none-eabi-gcc.exe, or
    echo   clone the course repository next to this folder, or install
    echo   https://github.com/xpack-dev-tools/arm-none-eabi-gcc-xpack and put its bin on PATH.
    exit /b 1
)
set "GCC=%ARMBIN%\arm-none-eabi-gcc.exe"
set "OBJCOPY=%ARMBIN%\arm-none-eabi-objcopy.exe"
set "SIZE=%ARMBIN%\arm-none-eabi-size.exe"

REM  Each name quoted: a stray "Main copy.c" must not become two files.
REM  The order is the link order (it decides where things land in memory):
REM  this folder, then startup, then the libraries as the course engine does.
set "LIBS=retarget os uart proto i2c oled adc pad beep keys kbd mirror"
set "SOURCES="
for %%F in (*.c) do set "SOURCES=!SOURCES! "%%F""
set "SOURCES=!SOURCES! "startup\startup.c""
for %%L in (%LIBS%) do (
    if not exist "lib\%%L.c" ( echo ERROR: lib\%%L.c is missing. & exit /b 1 )
    set "SOURCES=!SOURCES! "lib\%%L.c""
)

echo Building Smart_Room_Controller  [STM32C031C6]  with %ARMBIN%
"%GCC%" ^
    -mcpu=cortex-m0plus -mthumb -mfloat-abi=soft ^
    -DSTM32C031xx ^
    -Os -g3 -std=c11 ^
    -Wall -Wextra ^
    -ffunction-sections -fdata-sections ^
    -I. -Ilib -Icmsis\Core\Include -Icmsis\Device\ST\STM32C0xx\Include ^
    !SOURCES! ^
    --specs=nano.specs ^
    -Tstartup\link.ld ^
    -Wl,--gc-sections ^
    -Wl,-Map=Main.map ^
    -Wl,--print-memory-usage ^
    -o Main.elf ^
    -lm
if errorlevel 1 ( echo. & echo Build FAILED. & exit /b 1 )

"%OBJCOPY%" -O ihex Main.elf Main.hex
if errorlevel 1 ( echo HEX generation FAILED. & exit /b 1 )
"%OBJCOPY%" -O binary Main.elf Main.bin
if errorlevel 1 ( echo BIN generation FAILED. & exit /b 1 )

REM  Never trust an exit code alone: a hex file must start with a record.
set "FIRST="
set /p FIRST=<Main.hex
if not "!FIRST:~0,1!"==":" ( echo ERROR: Main.hex is not Intel HEX. & exit /b 1 )

echo.
echo Build OK: Main.elf, Main.hex and Main.bin
echo Simulate: VS Code, F1 -^> "Wokwi: Start Simulator"  (or run simulate.bat)
exit /b 0
