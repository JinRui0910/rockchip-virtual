#!/usr/bin/env python3
"""linuxdemo.py — E-milestone: mainline-path Linux boot on the rehearsal machine.

Boots the full source chain with bl31-warmboot enabled and the vendor
5.10.226-kdev kernel + dtb + production rootfs.img staged on the emmc
demo layout (imgs/emmc-linux.img: qidb-patched SPL -> signed-off source
FIT(uboot) -> bl31 2.13 -> optee -> u-boot proper -> boot.scr(ext4 boot_a)
-> booti Image+dtb -> root=/dev/mmcblk0p4 (rootfs_a partition)).

Markers assert the chain reaches real Linux userspace plumbing:
kernel banner, redistributor per-core matches (mpidr 0x100 topology),
first PSCI secondary online, mmc host + block + ext4 root mount, init
handover.  Long wall budget because TCG is slow; the script polls the
serial log file instead of holding the console.

Model-side rehearsal only.  Exit 0 = all PASS.
"""
import os
import re
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
QEMU = os.path.join(ROOT, "qemu", "build", "qemu-system-aarch64")
IMG = os.path.join(ROOT, "imgs", "emmc-linux.img")
LOG = os.path.join(ROOT, "evidence", "linux-boot.log")
SER = "/tmp/reh-linux-serial.log"

CHECKS = [
    ("kernel banner",        r"Linux version 5\.10\.226"),
    ("earlycon @0xfeb50000", r"earlycon: uart8250 at MMIO32 0x00000000feb50000"),
    ("GICv3 960 SPIs",       r"GICv3: 960 SPIs implemented"),
    ("rdist core0",          r"CPU0: found redistributor 0 "),
    ("rdist core1 (mpidr100)", r"CPU1: found redistributor 100 "),
    ("PSCI online",          r"PSCIv1\.1 detected in firmware"),
    ("1st secondary up",     r"CPU1: Booted secondary processor 0x0000000100"),
    ("arch timer probed",    r"arch_timer: cp15 timer\(s\) running at 24\.00MHz"),
    ("emmc host probed",     r"sdhci-dwcmshc fe2e0000\.mmc"),
    # serial from two consoles can interleave mid-line: tolerate a few
    # stray chars where "mmc0" may be split ("mm[ c0")
    ("mmc block registered", r"mmcblk0: mm.{0,4}c0:0001"),
    # eMMC RPMB partition exposed by the card model (EXT_CSD_RPMB_MULT=0x10)
    # the CID product name carries a trailing control byte after "QEMU!"
    ("rpmb chardev",         r"mmcblk0rpmb: mmc0:0001 QEMU!.{0,2}partition 3 2\.00 MiB"),
    ("ext4 root mounted",    r"EXT4-fs \(mmcblk0p4\): mounted filesystem"),
    ("init handed over",     r"Run /sbin/init as init process"),
]


def main():
    for p in (QEMU, IMG):
        if not os.path.exists(p):
            print(f"missing {p}")
            return 1
    try:
        os.unlink(SER)
    except FileNotFoundError:
        pass
    deadline = time.time() + 1080
    proc = subprocess.Popen(
        [QEMU,
         "-M", "rk3588-reh,bootrom-idb=imgs/qidb-patched.bin,"
               "otp-file=imgs/otp.bin,bl31-warmboot=0xff100000",
         "-cpu", "cortex-a55", "-smp", "2", "-m", "2688", "-nodefaults",
         "-display", "none", "-serial", f"file:{SER}",
         "-drive", f"if=none,id=mmc,format=raw,file=imgs/emmc-linux.img"],
        cwd=ROOT, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    early_exit = None
    ok = {}
    try:
        while time.time() < deadline:
            time.sleep(5)
            if proc.poll() is not None:
                early_exit = proc.returncode
                break
            try:
                data = open(SER, "rb").read()
            except OSError:
                continue
            txt = data.decode(errors="replace")
            ok = {n: bool(re.search(p, txt)) for n, p in CHECKS}
            # stop early once init runs (kernel continues forever otherwise)
            if ok.get("init handed over"):
                break
            if re.search(r"Kernel panic|attempted to kill init", txt):
                break
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
        try:
            os.makedirs(os.path.dirname(LOG), exist_ok=True)
            with open(SER, "rb") as src, open(LOG, "wb") as dst:
                dst.write(src.read())
        except OSError:
            pass

    print("---- linux boot demo ----")
    for n, p in CHECKS:
        st = ok.get(n, False)
        print(f"{'PASS' if st else 'FAIL'}  {n}")
    if early_exit is not None:
        print(f"(qemu exited early rc={early_exit})")
    print(f"log: {os.path.relpath(LOG, ROOT)}")
    return 0 if all(ok.get(n) for n, _ in CHECKS) else 1


if __name__ == "__main__":
    sys.exit(main())
