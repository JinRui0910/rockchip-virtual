#!/usr/bin/env bash
# rk3588-qemu secure-boot gate demo (MODEL FUSES ONLY — never real hardware).
# Requires: imgs/qidb.bin (unsigned), imgs/qidb-signed.bin (mkqidb --sign),
# keys/qidb-fp.bin, imgs/otp.bin, imgs/emmc.img.
set -u
Q="qemu/build/qemu-system-aarch64"
M="-cpu cortex-a55 -smp 4 -m 2048 -nodefaults -display none"
DR="-drive if=none,id=mmc,format=raw,file=imgs/emmc.img"
run() { timeout 25 $Q -M rk3588-reh,bootrom-idb=$1,otp-file=imgs/otp.bin $M -serial file:/tmp/sbd.log $DR 2>&1 >/dev/null | grep -oE "REFUSED loader \(.*\)"; }
echo "== A) fuse OFF, unsigned container: normal rehearsal chain =="
python3 scripts/burn-fuse.py --reset >/dev/null
timeout 120 $Q -M rk3588-reh,bootrom-idb=imgs/qidb.bin,otp-file=imgs/otp.bin $M -serial file:/tmp/sbdA.log $DR >/dev/null 2>&1
grep -m1 "Verified-boot" /tmp/sbdA.log; grep -m1 "U-Boot 2017.09-kdev" /tmp/sbdA.log && echo "   -> boots (expected)"
echo; echo "== B) fuse ON (enable byte via burn-fuse), unsigned container =="
python3 scripts/burn-fuse.py --enable-secure-boot >/dev/null
echo "   bootrom says: $(run imgs/qidb.bin)"
echo; echo "== C) fuse ON + fingerprint burned, but unsigned container =="
python3 scripts/burn-fuse.py --fingerprint-from keys/qidb-fp.bin >/dev/null
echo "   bootrom says: $(run imgs/qidb.bin)"
echo; echo "== D) fuse ON + fingerprint + signed container: bootrom PASSES =="
echo "   bootrom says: $(run imgs/qidb-signed.bin || true)"
grep -m1 "Verified-boot" /tmp/sbd.log && echo "   SPL honors fuse; unsigned FIT then refused (signed-FIT build is the open repo item)"
echo; echo "== E) same signed container, fingerprint deliberately wrong =="
python3 scripts/burn-fuse.py --reset >/dev/null
python3 scripts/burn-fuse.py --enable-secure-boot --fingerprint-from /dev/null 2>/dev/null || head -c 32 /dev/zero > /tmp/zeros32.bin; python3 scripts/burn-fuse.py --enable-secure-boot --fingerprint-from /tmp/zeros32.bin >/dev/null
echo "   bootrom says: $(run imgs/qidb-signed.bin)"
echo; echo "== F) payload tampered (one bit in hashed span), right key =="
python3 scripts/burn-fuse.py --reset >/dev/null; python3 scripts/burn-fuse.py --enable-secure-boot --fingerprint-from keys/qidb-fp.bin >/dev/null
python3 - <<'PY'
b=bytearray(open('imgs/qidb-signed.bin','rb').read()); b[-3000]^=1; open('/tmp/qidb-t.bin','wb').write(bytes(b))
PY
echo "   bootrom says: $(run /tmp/qidb-t.bin)"
python3 scripts/burn-fuse.py --reset >/dev/null; rm -f /tmp/qidb-t.bin
echo; echo "model fuses restored to reset state; chain A reproducible."
