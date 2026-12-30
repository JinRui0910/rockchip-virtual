#!/usr/bin/env bash
# mklinuxdemo.sh — (re)build imgs/emmc-linux.img: the E-milestone demo image.
#
# source SPL (qidb-patched) + source unsigned FIT proper (abpack) +
# boot_a ext4 carrying the vendor 5.10.226-kdev Image, rk3588-dc-a588 dtb
# and a boot.scr that runs booti with rehearsal bootargs; rootfs_a gets the
# product's prebuilt ext4 rootfs (deploy/rootfs.img) with rw mount (the
# model implements sdhci Auto-CMD23 so rootfs writes work).  The kernel is
# the unpatched vendor tree: the model PMU status reads keep the vendor
# pm_domains driver mounting without its panic path.
#
# Model-side rehearsal artifact only.
set -eu
cd "$(dirname "$0")/.."
UBB=/home/rsl/image/mkimage_dc3588/xuanniao-image-project/tmp/work/uboot/ubootbuild
KER=/home/rsl/image/mkimage_dc3588/xuanniao-image-project/tmp/work/linux-kernel
RS=/home/rsl/image/mkimage_dc3588/xuanniao-image-project/tmp/work/dc-a588-image/deploy/rootfs.img
MKIMG=$UBB/u-boot-v2017/tools/mkimage
WD=$(mktemp -d /tmp/reh-linuxfs.XXXX)

[ -f "$KER/src/arch/arm64/boot/Image" ] || { echo "kernel Image missing (run repo kernel build)"; exit 1; }
[ -f "$KER/src/arch/arm64/boot/dts/rockchip/rk3588-dc-a588.dtb" ] || { echo "dtb missing"; exit 1; }

cat > "$WD/boot.cmd" <<'EOF'
echo "== RK3588-QEMU LINUX-DEMO: booti from ext4 boot_a =="
mmc dev 0
setenv bootargs "earlycon=uart8250,mmio32,0xfeb50000 console=ttyS0,115200 keep_bootcon cpuidle.off=1 debugfs=off irqchip.gicv3_pseudo_nmi=0 root=/dev/mmcblk0p4 rootwait rw"
ext4load mmc 0:3 0x28000000 Image
ext4load mmc 0:3 0x48000000 rk3588.dtb
booti 0x28000000 - 0x48000000
echo "== LINUX-DEMO: booti returned (failure) =="
EOF
"$MKIMG" -T script -C none -n "linux demo" -d "$WD/boot.cmd" "$WD/boot.scr"
rm "$WD/boot.cmd"
cp "$KER/src/arch/arm64/boot/Image" "$WD/Image"
python3 scripts/mkdtblean.py \
    "$KER/src/arch/arm64/boot/dts/rockchip/rk3588-dc-a588.dtb" "$WD/rk3588.dtb"
rm -f "$WD.img"
mkfs.ext4 -q -F -d "$WD" "$WD.img" 56M
rm -rf "$WD"

python3 scripts/mkemmc.py -o imgs/emmc-linux.img \
    --idb imgs/qidb-patched.bin \
    --uboot "$UBB/abpack/uboot-ab-src.img" \
    --rootfs-a "$RS" --gib 8
# boot_a first LBA = 0x8000 => byte 16 MiB (see scripts/mkemmc.py LAYOUT)
dd if="$WD.img" of=imgs/emmc-linux.img bs=1M seek=16 conv=notrunc status=none
rm -f "$WD.img"
echo "imgs/emmc-linux.img rebuilt"
echo "launch: ./qemu/build/qemu-system-aarch64 -M rk3588-reh,bootrom-idb=imgs/qidb-patched.bin,otp-file=imgs/otp.bin,bl31-warmboot=0xff100000 -cpu cortex-a55 -smp 2 -m 2688 -nodefaults -display none -serial file:/tmp/l.log -drive if=none,id=mmc,format=raw,file=imgs/emmc-linux.img"
