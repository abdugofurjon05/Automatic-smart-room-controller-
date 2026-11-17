@echo off
REM ============================================================================
REM  Smart_Room_Controller\host - compile the pure-C half with the PC's
REM  compiler and run the tests.  Exit code 0 = every check passed.
REM
REM  The SAME app.c and health.c the board runs, plus _lib\oled.c's drawing.
REM  No stm32c031xx.h anywhere: if app.c ever includes it, this build fails -
REM  which is the point.
REM
REM  Compiler: gcc (MinGW) if it is on PATH; otherwise zig's C compiler,
REM  fetched by uv on first use (no install, nothing added to PATH).
REM ============================================================================
setlocal
cd /d "%~dp0"
set SRC=test_app.c ..\app.c ..\health.c ..\oled_diff.c ..\..\_lib\oled.c
set FLAGS=-std=c11 -O2 -Wall -Wextra -I.. -I..\..\_lib

where gcc >nul 2>nul
if not errorlevel 1 (
    gcc %FLAGS% -o test_app.exe %SRC%
) else (
    echo [no gcc on PATH - using zig cc through uv]
    uv run --no-project --with ziglang python -m ziglang cc %FLAGS% -o test_app.exe %SRC%
)
if errorlevel 1 exit /b 1
"%~dp0test_app.exe"
exit /b %errorlevel%
