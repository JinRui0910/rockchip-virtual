#!/usr/bin/env python3
"""optee-rpmb-key.py — provision the eMMC RPMB auth key expected by OP-TEE.

OP-TEE (CFG_RPMB_FS=y, CFG_RPMB_TESTKEY=n) derives the RPMB key from the
platform HUK and the eMMC CID:

    key = HMAC-SHA256(key=HUK, msg=CID with CID byte 9 (PRV) and byte 15 (CRC)
                      zeroed)

For this product build the OP-TEE config has CFG_INSECURE=y and
CFG_CORE_HUK_SUBKEY_COMPAT=y, so:
  * tee_otp_get_hw_unique_key() returns 16 zero bytes (the weak stub), and
  * the HUK_SUBKEY_RPMB compat path does not mix in the usage word.
=> key = HMAC-SHA256(b"\\0"*16, CID_masked).

The eMMC RPMB key is one-time programmable; this tool is the model's
"factory provisioning" step: it writes the key (and optionally resets the
data area / write counter) into the rehearsal's RPMB state file
(imgs/rpmb.bin), which is what the sd-card-mmc model treats as the card's
non-volatile RPMB state (header: magic RPMBREH1, size, write counter,
key_set, 32-byte key + data).

MODEL-SIDE ONLY: never touches real hardware (real RPMB keys are written
once by a factory tool, not by this script).
"""
import argparse
import hashlib
import hmac
import os
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RPMB_HDR = 512
RPMB_MAGIC = b"RPMBREH1"
# sd-card-mmc model's CID (qemu/hw/sd/sd.c: MID 0xaa, OID "XY", PNM "QEMU!",
# PRV 0x01, PSN deadbeef, MDT 2006/2, CRC7).  The Linux mmc core reports these
# raw bytes (same order) to tee-supplicant via sysfs.
MODEL_CID = bytes.fromhex("aa585951454d552101deadbeef00620d")
# OP-TEE's built-in test key (CFG_RPMB_TESTKEY=y), for reference only
OPTE_TESTKEY = bytes([
    0xD3, 0xEB, 0x3E, 0xC3, 0x6E, 0x33, 0x4C, 0x9F,
    0x98, 0x8C, 0xE2, 0xC0, 0xB8, 0x59, 0x54, 0x61,
    0x0D, 0x2B, 0xCF, 0x86, 0x64, 0x84, 0x4D, 0xF2,
    0xAB, 0x56, 0xE6, 0xC6, 0x1B, 0xB7, 0x01, 0xE4,
])


def derive_key(huk: bytes, cid: bytes) -> bytes:
    if len(huk) not in (16, 32):
        sys.exit("HUK must be 16 or 32 bytes")
    if len(cid) != 16:
        sys.exit("CID must be 16 bytes")
    msg = bytearray(cid)
    msg[9] = 0     # RPMB_CID_PRV_OFFSET
    msg[15] = 0    # RPMB_CID_CRC_OFFSET
    return hmac.new(huk, bytes(msg), hashlib.sha256).digest()


def load_state(path):
    try:
        b = open(path, "rb").read()
    except OSError:
        return None
    if len(b) < RPMB_HDR + 1:
        return None
    return {
        "magic": b[:8],
        "version": struct.unpack_from(">I", b, 8)[0],
        "size": struct.unpack_from(">I", b, 12)[0],
        "counter": struct.unpack_from(">I", b, 16)[0],
        "key_set": struct.unpack_from(">I", b, 20)[0],
        "key": b[24:56],
        "data": bytearray(b[RPMB_HDR:]),
    }


def main():
    ap = argparse.ArgumentParser(description="provision the eMMC RPMB key for OP-TEE")
    ap.add_argument("--rpmb", default=os.path.join(ROOT, "imgs/rpmb.bin"))
    ap.add_argument("--cid", default=MODEL_CID.hex(),
                    help="eMMC CID hex (default: the rehearsal card's CID)")
    ap.add_argument("--huk", default="00" * 16,
                    help="platform HUK hex (default: 16 zero bytes, CFG_INSECURE=y)")
    ap.add_argument("--testkey", action="store_true",
                    help="use OP-TEE's CFG_RPMB_TESTKEY instead of the HUK derivation")
    ap.add_argument("--keep-data", action="store_true",
                    help="keep existing write counter/data (only replace the key "
                         "in the header; model-only 're-key')")
    ap.add_argument("--show", action="store_true")
    args = ap.parse_args()

    cid = bytes.fromhex(args.cid)
    if args.testkey:
        key = OPTE_TESTKEY
        src = "OP-TEE CFG_RPMB_TESTKEY"
    else:
        key = derive_key(bytes.fromhex(args.huk), cid)
        src = "HUK-derived (HMAC-SHA256(HUK, CID[9]=CID[15]=0))"

    if args.show:
        print("OP-TEE RPMB key (%s)" % src)
        print("  CID  : %s" % cid.hex())
        print("  key  : %s" % key.hex())
        st = load_state(args.rpmb)
        if st is not None and st["magic"] == RPMB_MAGIC:
            print("  state: key_set=%d counter=%d, header key matches: %s"
                  % (st["key_set"], st["counter"], st["key"] == key))
        else:
            print("  state: %s missing / not a rehearsal RPMB file" % args.rpmb)
        return 0

    st = load_state(args.rpmb)
    if st is None or (st["magic"] != RPMB_MAGIC and not args.keep_data):
        st = {
            "magic": RPMB_MAGIC, "version": 1, "size": 2 * 1024 * 1024,
            "counter": 0, "key_set": 0, "key": b"\\0" * 32,
            "data": bytearray(2 * 1024 * 1024),
        }
    if st["magic"] != RPMB_MAGIC:
        sys.exit("%s is not a rehearsal RPMB state file" % args.rpmb)
    if st["key_set"] and st["key"] == key and not args.keep_data:
        print("note: key already equals the OP-TEE-derived key; re-provisioning "
              "the model state (counter/data reset)")
    elif st["key_set"] and not args.keep_data and st["key"] != key:
        print("note: replacing the model's already-programmed key "
              "(real eMMC key is write-once; this is the model's factory reset)")

    st["key"] = key
    st["key_set"] = 1
    if not args.keep_data:
        st["counter"] = 0
        st["data"] = bytearray(st["size"])

    out = bytearray(RPMB_HDR + st["size"])
    out[0:8] = RPMB_MAGIC
    struct.pack_into(">I", out, 8, st["version"])
    struct.pack_into(">I", out, 12, st["size"])
    struct.pack_into(">I", out, 16, st["counter"])
    struct.pack_into(">I", out, 20, st["key_set"])
    out[24:56] = st["key"]
    out[RPMB_HDR:] = st["data"]
    open(args.rpmb, "wb").write(out)
    print("RPMB state: %s" % args.rpmb)
    print("  CID      : %s" % cid.hex())
    print("  key      : %s" % key.hex())
    print("  source   : %s" % src)
    print("  counter=%d key_set=%d size=%d" % (st["counter"], st["key_set"],
                                                st["size"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
