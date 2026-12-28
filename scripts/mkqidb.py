#!/usr/bin/env python3
"""mkqidb.py — pack QEMU-rk3588-reh QIDB containers.

Layout (must match qidb_load_and_verify() in hw/arm/rk3588_reh.c):
  BE: 'QIDB' | ver=1 | entry_count | flags
  entries[24B]: load_addr u32 | size u32 | rsv u32 | name[12]
  pub_len=516 | sig_len=512 | n[512] | e[4] | sig[512]
  payloads concatenated (entry order)
Signature: PKCS#1 v1.5 (sha256 DigestInfo) over the whole file with the
sig[512] field zeroed.
Fingerprint (fuse OTP_RSA_HASH rehearsal value):
  sha256( n[512] || e[16] right-justified || c[32] zeros )
"""
import argparse, hashlib, struct, subprocess, sys

QIDB_MAGIC = 0x51494442
FLAG_SIGNED = 0x1
DI_PREFIX = bytes.fromhex("3031300d060960864801650304020105000420")


def rsa_pubkey(key_pem):
    out = subprocess.check_output(["openssl", "rsa", "-in", key_pem,
                                   "-noout", "-modulus", "-pubout"])
    txt = out.decode()
    mod = txt.split("Modulus=")[1].split()[0]
    n = bytes.fromhex(mod)
    while len(n) < 512:
        n = b"\x00" + n
    if len(n) != 512:
        raise SystemExit("mkqidb pins RSA-4096, got %d-byte modulus" % len(n))
    exp = subprocess.check_output(
        ["openssl", "rsa", "-in", key_pem, "-noout", "-text"],
        stderr=subprocess.STDOUT).decode()
    e = int(exp.split("Exponent:")[1].split()[0])
    if e != 65537:
        raise SystemExit("BootROM model pins e=65537")
    return n, e


def assemble(entries, flags, n=None, sig=None):
    ec = len(entries)
    hdr = struct.pack(">IIII", QIDB_MAGIC, 1, ec, flags)
    table = b""
    for name, addr, blob in entries:
        nm = name.encode()[:12].ljust(12, b"\0")
        table += struct.pack(">III", addr, len(blob), 0) + nm
    pub = struct.pack(">II", 516, 512)
    pub += (n if n else b"\0" * 512)
    pub += struct.pack(">I", 65537)
    pub += (sig if sig else b"\0" * 512)
    payloads = b"".join(b for _, _, b in entries)
    return hdr + table + pub + payloads


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-o", "--out", required=True)
    ap.add_argument("-e", "--entry", action="append", default=[],
                    metavar="NAME@ADDR:PATH",
                    help="repeatable; order is boot order (entry0 executes)")
    ap.add_argument("--sign", metavar="PEM", help="RSA-4096 private key")
    ap.add_argument("--fingerprint-out", help="write 32B fuse fingerprint")
    args = ap.parse_args()

    entries = []
    for spec in args.entry:
        name, rest = spec.split("@", 1)
        addr, path = rest.split(":", 1)
        entries.append((name, int(addr, 0), open(path, "rb").read()))
    if not entries:
        raise SystemExit("no -e entries given")

    if not args.sign:
        body = assemble(entries, 0)
        open(args.out, "wb").write(body)
        print("wrote %s (%d B, unsigned)" % (args.out, len(body)))
        return

    n, e = rsa_pubkey(args.sign)
    body0 = assemble(entries, FLAG_SIGNED, n, None)
    ec = len(entries)
    sigoff = 16 + 24 * ec + 8 + 512 + 4
    assert body0[sigoff:sigoff + 512] == b"\0" * 512
    d = hashlib.sha256(body0).digest()
    open("/tmp/qidb_di.bin", "wb").write(DI_PREFIX + d)
    sig = subprocess.check_output(
        ["openssl", "pkeyutl", "-sign", "-inkey", args.sign,
         "-in", "/tmp/qidb_di.bin", "-pkeyopt", "rsa_padding_mode:pkcs1"])
    if len(sig) != 512:
        raise SystemExit("signature not 512B?")
    body = assemble(entries, FLAG_SIGNED, n, sig)

    fp = hashlib.sha256(n + b"\0" * 12 + struct.pack(">I", e) + b"\0" * 32).digest()
    if args.fingerprint_out:
        open(args.fingerprint_out, "wb").write(fp)
        print("fingerprint(sha256 n||e||c) = %s" % fp.hex())
    open(args.out, "wb").write(body)
    print("wrote %s (%d B, SIGNED RSA-4096)" % (args.out, len(body)))
    for name, addr, blob in entries:
        print("  entry %-12s load=0x%08x size=%d" % (name, addr, len(blob)))


if __name__ == "__main__":
    main()
