#!/usr/bin/env python3
"""rk3588-qemu fuse rehearsal tool.

*** SAFETY / SCOPE ***
This tool ONLY mutates the QEMU model's OTP backing file (imgs/otp.bin by
default).  That file is RAM-array state for the rockchip-otpc device model.
It is NOT, and can never become, a tool for real hardware: nothing here
talks to /dev, USB, maskrom, or any vendor burn utility; the real device
fuses are one-shot and out of scope for this repo BY DESIGN.

Layout (matches hw/misc/rockchip_otpc.c + bootrom verify + vendor .S):
  word[8]       : low byte 0xff => secure boot ENABLE (SPL reads this via
                  OTP address 0x20; bootrom mirror checks same byte)
  words[0x270+i]: 8 LE words = 32-byte vendor OTP_RSA_HASH = SHA-256 of the
                  signed IDB head's "otp data" (head[0x200 .. 0x200+k+48],
                  i.e. n || e || c...; fuse byte offset 0x9C0; the vendor .S
                  driver blacklists 0x9C0-0x9FF = secure region).  This is
                  exactly what `rk_sign_tool otp --loader ... --hash`
                  extracts; mkidb.py --hash-out writes the same value.
Semantics one-shot OR like silicon: every burn only sets bits (value |= old).
"""
import argparse, hashlib, struct, sys

WORDS = 0x400

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--otp", default="imgs/otp.bin")
    ap.add_argument("--enable-secure-boot", action="store_true",
                    help="burn word[8] |= 0xff (secure boot enable byte)")
    ap.add_argument("--fingerprint-from", metavar="BIN",
                    help="32-byte file (mkidb --hash-out / keys/idb-fp.bin) burned to words 0x270..0x277")
    ap.add_argument("--idb", metavar="FILE",
                    help="compute OTP_RSA_HASH from a signed vendor IDB (mkidb output)")
    ap.add_argument("--word", action="append", default=[], metavar="IDX=VAL",
                    help="burn word IDX |= VAL (one-way OR; hex/dec, repeatable). "
                         "e.g. --word 0x301=0x11223344 for non-secure-area OTP words")
    ap.add_argument("--reset", action="store_true",
                    help="MODEL reset only: zero the whole array (rehearsal restart)")
    ap.add_argument("--show", action="store_true")
    args = ap.parse_args()

    try:
        w = struct.unpack("<%dI" % WORDS, open(args.otp, "rb").read())
    except (FileNotFoundError, ValueError):
        w = (0,) * WORDS
    w = list(w)

    print("=== rk3588-qemu MODEL fuse tool (imgs/otp.bin only — never real fuses) ===")

    if args.reset:
        w = [0] * WORDS
        print("model OTP zeroed (rehearsal reset)")

    words_changed = False
    for spec in args.word:
        try:
            idx_s, val_s = spec.split("=", 1)
            idx = int(idx_s, 0)
            val = int(val_s, 0) & 0xFFFFFFFF
        except ValueError:
            sys.exit("--word expects IDX=VAL (e.g. 0x301=0x11223344)")
        if idx < 0 or idx >= WORDS:
            sys.exit("--word index 0x%x out of range (0..0x%x)" % (idx, WORDS - 1))
        old = w[idx]
        w[idx] |= val
        print("word[0x%x]: %08x -> %08x" % (idx, old, w[idx]))
        words_changed = True

    if args.enable_secure_boot:
        old = w[8]
        w[8] |= 0xff
        print("word[8]: %08x -> %08x" % (old, w[8]))

    fp = None
    if args.fingerprint_from:
        fp = open(args.fingerprint_from, "rb").read()
        if len(fp) != 32:
            sys.exit("fingerprint file must be 32 bytes")
    elif args.idb:
        b = open(args.idb, "rb").read()
        if b[:4] not in (b"RKNS", b"RKSS"):
            sys.exit("%s is not a vendor IDB (head tag %r)" % (args.idb, b[:4]))
        flags = struct.unpack_from("<I", b, 0x0c)[0]
        k = 512 if flags & 0x20 else 256 if flags & 0x10 else 0
        if not k:
            sys.exit("IDB is unsigned (no RSA size); sign it with mkidb --sign")
        fp = hashlib.sha256(b[0x200:0x200 + k + 48]).digest()
    if fp:
        dig = fp
        for i in range(8):
            idx = 0x270 + i
            old = w[idx]
            w[idx] |= struct.unpack_from("<I", dig, i * 4)[0]
            print("word[0x%x]: %08x -> %08x" % (idx, old, w[idx]))

    if args.show or args.reset or args.enable_secure_boot or fp or words_changed:
        open(args.otp, "wb").write(struct.pack("<%dI" % WORDS, *w))
        print("wrote %s" % args.otp)

    print("secure-boot enable byte: 0x%02x (%s)" %
          (w[8] & 0xff, "ENABLED" if (w[8] & 0xff) == 0xff else "disabled"))
    print("OTP_RSA_HASH region:", " ".join("%08x" % w[0x270 + i] for i in range(8)))

main()
