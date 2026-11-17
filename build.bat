@echo off
REM ============================================================================
REM  Smart_Room_Controller - build
REM
REM  Every *.c in this folder is compiled: Main.c, shell.c (platform), app.c
REM  (the room's rules), room_io.c (PIR, relays, vacuum), tm1637.c (clock),
REM  health.c, wdog.c, prof.c.  From _lib\:
REM    retarget  the C library stubs (its weak polled _write is replaced by uart's)
REM    os        the kernel          uart + proto   interrupt UART, $frames
REM    i2c oled  the display         adc pad        buttons + the air sensor ADC
REM    beep      the buzzer, TIM3
REM    keys kbd  the station's keys ($KEY)          mirror  the OLED as $FB
REM ============================================================================
set TARGET=c031c6
set LIBS=retarget os uart proto i2c oled adc pad beep keys kbd mirror
call "%~dp0..\_build\build-lesson.bat"
