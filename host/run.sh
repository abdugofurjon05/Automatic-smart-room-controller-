#!/bin/sh
# Smart_Room_Controller/host - the host tests with the PC's gcc (or $CC);
# without one, zig's C compiler through uv, as run.bat does.
cd "$(dirname "$0")" || exit 1
if [ -z "$CC" ]; then
    if command -v gcc >/dev/null 2>&1; then CC=gcc
    else echo "[no gcc on PATH - using zig cc through uv]"; CC="uv run --no-project --with ziglang python -m ziglang cc"
    fi
fi
$CC -std=c11 -O2 -Wall -Wextra -I.. -I../lib -o test_app test_app.c ../app.c ../health.c ../oled_diff.c ../lib/oled.c || exit 1
./test_app
