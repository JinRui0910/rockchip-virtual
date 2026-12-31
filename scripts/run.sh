#!/usr/bin/env bash
# run.sh — boot the rehearsal stack on rk3588-reh.
# The BootROM reads the vendor IDB (idblock) from the eMMC image at LBA64.
#   ./scripts/run.sh                 headless boot, serial -> logs/boot.log
#   SERIAL=stdio ./scripts/run.sh    interactive (serial + QEMU monitor)
#   IMG=imgs/emmc-linux.img MEM=2688 \
#   MACHINE=rk3588-reh,otp-file=imgs/otp.bin,bl31-warmboot=0xff100000 \
#   SERIAL=stdio ./scripts/run.sh    boot another image (all chain options)
set -euo pipefail
cd "$(dirname "$0")/.."
Q=build/qemu-system-aarch64
[ -x "$Q" ] || Q=qemu/build/qemu-system-aarch64

MACHINE=${MACHINE:-rk3588-reh,otp-file=imgs/otp.bin}
IMG=${IMG:-imgs/emmc.img}
MEM=${MEM:-2048}
SMP=${SMP:-4}

ARGS=(-M "$MACHINE"
      -cpu cortex-a55 -smp "$SMP" -m "$MEM" -nodefaults -display none)
if [ "${SERIAL:-file}" = "stdio" ]; then
    ARGS+=(-serial mon:stdio)
else
    mkdir -p logs
    ARGS+=(-serial file:logs/boot.log)
fi
ARGS+=(-drive if=none,id=mmc,format=raw,file="$IMG")

exec "$Q" "${ARGS[@]}" "$@"
