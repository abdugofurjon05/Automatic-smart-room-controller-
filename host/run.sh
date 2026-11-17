#!/bin/sh
# Smart_Room_Controller/host - the host tests with the PC's gcc (or cc).
cd "$(dirname "$0")" || exit 1
CC=${CC:-gcc}
$CC -std=c11 -O2 -Wall -Wextra -I.. -I../../_lib -o test_app test_app.c ../app.c ../health.c ../oled_diff.c ../../_lib/oled.c || exit 1
./test_app
