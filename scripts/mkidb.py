#!/usr/bin/env python3
"""mkidb.py — build the vendor Rockchip "new IDB" for the rk3588-reh BootROM.

The rk3588-reh BootROM consumes the vendor IDB (the same bytes a real
RK3588 reads from eMMC LBA64), not a home-grown container:

  boot_merger <RKBOOT ini>            -> loader   (LDR / RKNS, TPL + SPL)
  boot_merger idb -l -n -o idb.bin    -> idblock  (RKNS head + FlashData + FlashBoot)
  rk_sign_tool sb --idb idb.bin       -> "RKSS" signed head (RSASSA-PSS)   [--sign]
  OTP_RSA_HASH = sha256(head[0x200 : 0x200 + k + 48])                     [--hash-out]

That hash is the value burned into OTP words 0x270..0x277
(burn-fuse.py --fingerprint-from <file>).

Vendor tools are taken from the Firefly SDK rkbin (fireflysdk/rkbin/tools);
the SDK's setting.ini is backed up/restored around signing because the
vendor sign tool stores the key selection there.
"""
import argparse, hashlib, os, shutil, struct, subprocess, tempfile, sys

RK = "/home/rsl/image/mkimage_dc3588/fireflysdk/rkbin"
INI = "RKBOOT/RK3588MINIALL.ini"


def run(cmd, cwd=None, check=True):
    r = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if check and r.returncode != 0:
        sys.stderr.write(" ".join(cmd) + "\n" + r.stdout + r.stderr)
        raise SystemExit("mkidb: command failed: " + cmd[0])
    return r


def build_ini(tmp, spl, ddr):
    txt = open(os.path.join(RK, INI)).read().splitlines()
    out = []
    sec = None
    for line in txt:
        s = line.strip()
        if s.startswith("[") and s.endswith("]"):
            sec = s
        if s.startswith("Path1="):
            if sec == "[CODE471_OPTION]":
                line = "Path1=" + ddr
            elif sec == "[CODE472_OPTION]":
                line = "Path1=" + os.path.join(RK, "bin/rk35/rk3588_usbplug_v1.11.bin")
        elif s.startswith("FlashData="):
            line = "FlashData=" + ddr
        elif s.startswith("FlashBoot="):
            line = "FlashBoot=" + spl
        elif s.startswith("PATH="):
            line = "PATH=" + os.path.join(tmp, "loader.bin")
        out.append(line)
    p = os.path.join(tmp, "RK3588.ini")
    open(p, "w").write("\n".join(out) + "\n")
    return p


def otp_hash(idb):
    head = idb[:2048]
    flags = struct.unpack_from("<I", head, 0x0c)[0]
    k = 512 if flags & 0x20 else 256 if flags & 0x10 else 0
    if not k:
        raise SystemExit("mkidb: unsigned IDB has no RSA size; sign it first "
                         "or compute the hash before signing")
    return hashlib.sha256(head[0x200:0x200 + k + 48]).digest()


def main():
    global RK
    ap = argparse.ArgumentParser()
    ap.add_argument("--spl", required=True, help="SPL binary (FlashBoot)")
    ap.add_argument("--out", required=True, help="output idblock (vendor IDB)")
    ap.add_argument("--sign", metavar="PEM", help="RSA private key -> RKSS signed head")
    ap.add_argument("--hash-out", metavar="FILE",
                    help="write the 32-byte OTP_RSA_HASH (sha256 of the head otp data)")
    ap.add_argument("--ddr", default=os.path.join(RK, "bin/rk35/rk3588_ddr_lp4_2112MHz_lp5_2736MHz_v1.15.bin"),
                    help="FlashData / TPL blob (default: rkbin RK3588 DDR init)")
    ap.add_argument("--rkbin", default=RK, help="Firefly SDK rkbin directory")
    ap.add_argument("--keep", action="store_true", help="keep the temp dir (debug)")
    a = ap.parse_args()

    RK = os.path.abspath(a.rkbin)
    tmp = tempfile.mkdtemp(prefix="mkidb-")
    try:
        ini = build_ini(tmp, os.path.abspath(a.spl), os.path.abspath(a.ddr))
        run([os.path.join(RK, "tools/boot_merger"), ini], cwd=tmp)
        run([os.path.join(RK, "tools/boot_merger"), "idb", "-l", "-n",
             "-o", os.path.join(tmp, "idb.bin"),
             os.path.join(tmp, "loader.bin")], cwd=tmp)
        idb = os.path.join(tmp, "idb.bin")
        if a.sign:
            tools = os.path.join(RK, "tools")
            setting = os.path.join(tools, "setting.ini")
            bak = open(setting, "rb").read()
            try:
                pub = os.path.join(tmp, "pub.pem")
                run(["openssl", "rsa", "-in", os.path.abspath(a.sign),
                     "-pubout", "-out", pub])
                run([os.path.join(tools, "rk_sign_tool"), "cc", "--chip", "3588"])
                run([os.path.join(tools, "rk_sign_tool"), "lk", "--key",
                     os.path.abspath(a.sign), "--pubkey", pub])
                run([os.path.join(tools, "rk_sign_tool"), "sb", "--idb", idb])
            finally:
                open(setting, "wb").write(bak)
        data = open(idb, "rb").read()
        open(a.out, "wb").write(data)
        h = None
        if a.sign:
            h = otp_hash(data)
            if a.hash_out:
                open(a.hash_out, "wb").write(h)
        print("wrote %s (%d B, %s%s)" % (
            a.out, len(data),
            "SIGNED RKSS RSA-%d" % (512 * 8 if struct.unpack_from("<I", data, 0x0c)[0] & 0x20 else 256 * 8)
            if a.sign else "unsigned RKNS",
            ("; OTP_RSA_HASH " + h.hex()) if h else ""))
    finally:
        if not a.keep:
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
