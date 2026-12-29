#!/usr/bin/env bash
# mkbootfs-demo.sh — rebuild the boot.scr demo payload: an ext4 filesystem
# placed into the boot_a GPT partition of imgs/emmc-demo.img.
# Requires imgs/emmc-demo.img (mkemmc output) already present.
#
# Model-side rehearsal artifact only — never written to real hardware.
set -eu
cd "$(dirname "$0")/.."
UBROOT=/home/rsl/image/mkimage_dc3588/xuanniao-image-project/tmp/work/uboot/ubootbuild
MKIMG=$UBROOT/u-boot-v2017/tools/mkimage
WD=$(mktemp -d /tmp/reh-bootfs.XXXX)

cat > "$WD/boot.cmd" <<'EOF'
echo "== RK3588-QEMU BOOTSCR-DEMO: script executed from ext4 on boot_a =="
mmc dev 0
mmc part
ext4ls mmc 0:3 /
ext4load mmc 0:3 0x4a000000 hello.txt
md.b 0x4a000000 30
echo "== BOOTSCR-DEMO-END =="
EOF
printf 'rk3588-qemu ext4 payload demo.\nsigned-or-unsigned chain reached shell.\nMKRKRK-DEMO-MARKER\n' > "$WD/hello.txt"

"$MKIMG" -T script -C none -n "rk3588-qemu demo" -d "$WD/boot.cmd" "$WD/boot.scr"
rm "$WD/boot.cmd"
rm -f "$WD.img"
mkfs.ext4 -q -F -d "$WD" "$WD.img" 16M

# boot_a GPT partition = LBA 0x8000 (scripts/mkemmc.py LAYOUT) => byte 16MiB
dd if="$WD.img" of=imgs/emmc-demo.img bs=1M seek=16 conv=notrunc status=none
rm -rf "$WD" "$WD.img"
echo "boot.scr demo fs written to boot_a (mmc 0:3) of imgs/emmc-demo.img"
echo "run the interactive demo with: python3 scripts/shelldemo.py"
