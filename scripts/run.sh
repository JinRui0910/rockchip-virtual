#!/usr/bin/env bash
# run.sh — boot the rehearsal stack on rk3588-reh.
# The BootROM reads the vendor IDB (idblock) from the eMMC image at LBA64.
#   ./scripts/run.sh                 headless boot, serial -> logs/boot.log
#   SERIAL=stdio ./scripts/run.sh    interactive
set -euo pipefail
cd "$(dirname "$0")/.."
Q=build/qemu-system-aarch64
[ -x "$Q" ] || Q=qemu/build/qemu-system-aarch64

ARGS=(-M rk3588-reh,otp-file=imgs/otp.bin
      -cpu cortex-a55 -smp 4 -m 2048 -nodefaults -display none)
if [ "${SERIAL:-file}" = "stdio" ]; then
    ARGS+=(-serial mon:stdio)
else
    mkdir -p logs
    ARGS+=(-serial file:logs/boot.log)
fi
ARGS+=(-drive if=none,id=mmc,format=raw,file=imgs/emmc.img)

exec "$Q" "${ARGS[@]}" "$@"
