#!/usr/bin/env bash
# rk3588-qemu secure-boot gate demo (MODEL FUSES ONLY — never real hardware).
# BootROM input = the VENDOR IDB (idblock): imgs/idb.bin (unsigned RKNS),
# imgs/idb-signed.bin (RKSS, signed by `rk_sign_tool sb --idb`), keys/idb-fp.bin
# (vendor OTP_RSA_HASH = sha256 of the head "otp data"), imgs/emmc.img.
set -u
Q="qemu/build/qemu-system-aarch64"
M="-cpu cortex-a55 -smp 4 -m 2048 -nodefaults -display none"
DR="-drive if=none,id=mmc,format=raw,file=imgs/emmc.img"
run() { timeout 25 $Q -M rk3588-reh,bootrom-idb=$1,otp-file=imgs/otp.bin $M -serial file:/tmp/sbd.log $DR 2>&1 >/dev/null | grep -oE "REFUSED loader \(.*\)"; }
echo "== A) fuse OFF, unsigned vendor IDB: normal rehearsal chain =="
python3 scripts/burn-fuse.py --reset >/dev/null
timeout 120 $Q -M rk3588-reh,bootrom-idb=imgs/idb.bin,otp-file=imgs/otp.bin $M -serial file:/tmp/sbdA.log $DR >/dev/null 2>&1
grep -m1 "Verified-boot" /tmp/sbdA.log; grep -m1 "U-Boot 2017.09-kdev" /tmp/sbdA.log && echo "   -> boots (expected)"
echo; echo "== B) fuse ON (enable byte via burn-fuse), unsigned vendor IDB =="
python3 scripts/burn-fuse.py --enable-secure-boot >/dev/null
echo "   bootrom says: $(run imgs/idb.bin)"
echo; echo "== C) fuse ON + vendor OTP_RSA_HASH burned, but unsigned vendor IDB =="
python3 scripts/burn-fuse.py --fingerprint-from keys/idb-fp.bin >/dev/null
echo "   bootrom says: $(run imgs/idb.bin)"
echo; echo "== D) fuse ON + OTP_RSA_HASH + signed vendor IDB: bootrom PASSES =="
echo "   bootrom says: $(run imgs/idb-signed.bin || true)"
grep -m1 "Verified-boot" /tmp/sbd.log && echo "   SPL honors fuse; unsigned FIT refused by policy (see G for the signed chain)"
echo; echo "== E) same signed IDB, OTP_RSA_HASH deliberately wrong =="
python3 scripts/burn-fuse.py --reset >/dev/null
python3 scripts/burn-fuse.py --enable-secure-boot --fingerprint-from /dev/null 2>/dev/null || head -c 32 /dev/zero > /tmp/zeros32.bin; python3 scripts/burn-fuse.py --enable-secure-boot --fingerprint-from /tmp/zeros32.bin >/dev/null
echo "   bootrom says: $(run imgs/idb-signed.bin)"
echo; echo "== F) payload tampered (one bit in the hashed SPL span), right key =="
python3 scripts/burn-fuse.py --reset >/dev/null; python3 scripts/burn-fuse.py --enable-secure-boot --fingerprint-from keys/idb-fp.bin >/dev/null
python3 - <<'PY'
b=bytearray(open('imgs/idb-signed.bin','rb').read()); b[-3000]^=1; open('/tmp/idb-t.bin','wb').write(bytes(b))
PY
echo "   bootrom says: $(run /tmp/idb-t.bin)"

echo; echo "== G) CROWN: fuse ON + signed vendor IDB + signed FIT: full verified chain =="
timeout 200 $Q -M rk3588-reh,bootrom-idb=imgs/idb-crown.bin,otp-file=imgs/otp.bin $M -serial file:/tmp/sbdG.log -drive if=none,id=mmc,format=raw,file=imgs/emmc-crown.img >/dev/null 2>&1
grep -m1 "Verified-boot: 1" /tmp/sbdG.log; grep -m1 "rsa2048" /tmp/sbdG.log; echo "   images verified: $(grep -c "OK$" /tmp/sbdG.log)/6"; grep -m1 "U-Boot 2017.09-kdev" /tmp/sbdG.log && echo "   -> full trusted chain reached U-Boot proper (expect)"

echo; echo "== H) CROWN payload tampered one byte (inside hash span): FIT rejects =="
timeout 120 $Q -M rk3588-reh,bootrom-idb=imgs/idb-crown.bin,otp-file=imgs/otp.bin $M -serial file:/tmp/sbdH.log -drive if=none,id=mmc,format=raw,file=imgs/emmc-crown-tamper.img >/dev/null 2>&1
grep -m1 "Bad hash" /tmp/sbdH.log && grep -c "Please RESET" /tmp/sbdH.log | xargs -I{} echo "   reset-loop entries: {} (boot refused)"
grep -m1 "U-Boot 2017.09-kdev" /tmp/sbdH.log && echo "   !!! TAMPER NOT DETECTED !!!" || echo "   -> U-Boot never ran (expected)"

python3 scripts/burn-fuse.py --reset >/dev/null; rm -f /tmp/idb-t.bin
echo; echo "model fuses restored to reset state; chain A reproducible."
