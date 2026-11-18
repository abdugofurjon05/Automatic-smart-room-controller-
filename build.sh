#!/bin/sh
# Smart Room Controller - build (Git Bash, Linux, macOS).  Same as build.bat.
# The compiler: $ARM_GCC_PATH, else ../soc3050code/tools/arm-toolchain/bin,
# else arm-none-eabi-gcc on PATH.
cd "$(dirname "$0")" || exit 1

if [ -n "$ARM_GCC_PATH" ] && [ -x "$ARM_GCC_PATH/arm-none-eabi-gcc" -o -x "$ARM_GCC_PATH/arm-none-eabi-gcc.exe" ]; then
    P="$ARM_GCC_PATH/arm-none-eabi-"
elif [ -e ../soc3050code/tools/arm-toolchain/bin/arm-none-eabi-gcc.exe ]; then
    P="../soc3050code/tools/arm-toolchain/bin/arm-none-eabi-"
elif command -v arm-none-eabi-gcc >/dev/null 2>&1; then
    P="arm-none-eabi-"
else
    echo "ERROR: arm-none-eabi-gcc not found (set ARM_GCC_PATH, or put it on PATH)" >&2
    exit 1
fi

# link order = build.bat's: this folder (case-insensitive, as CMD lists it),
# startup, then the libraries.  Order decides addresses: keep it identical.
LIBS="retarget os uart proto i2c oled adc pad beep keys kbd mirror"
SRC="$(ls *.c | sort -f | tr '\n' ' ') startup/startup.c"
for l in $LIBS; do SRC="$SRC lib/$l.c"; done

echo "Building Smart_Room_Controller  [STM32C031C6]  with ${P}gcc"
"${P}gcc" -mcpu=cortex-m0plus -mthumb -mfloat-abi=soft -DSTM32C031xx \
    -Os -g3 -std=c11 -Wall -Wextra -ffunction-sections -fdata-sections \
    -I. -Ilib -Icmsis/Core/Include -Icmsis/Device/ST/STM32C0xx/Include \
    $SRC --specs=nano.specs -Tstartup/link.ld \
    -Wl,--gc-sections -Wl,-Map=Main.map -Wl,--print-memory-usage \
    -o Main.elf -lm || { echo "Build FAILED."; exit 1; }
"${P}objcopy" -O ihex Main.elf Main.hex || exit 1
"${P}objcopy" -O binary Main.elf Main.bin || exit 1
[ "$(head -c 1 Main.hex)" = ":" ] || { echo "ERROR: Main.hex is not Intel HEX"; exit 1; }
echo "Build OK: Main.elf, Main.hex and Main.bin"
