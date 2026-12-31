#!/usr/bin/env python3
"""mkemmc.py — raw eMMC rehearsal image.

GPT matches the DC-A588 rehearsal layout (names from the stage parameter;
rootfs_a/b shrunk to keep the file light), LBA64 idb slot filled with the
vendor IDB (idblock from scripts/mkidb.py — exactly what the BootROM reads
at LBA64 on real RK3588), misc partition seeded with a valid AvbABData
produced by the repo's tools/bootctrl.py so the SPL<->host contract stays
mutually pinned.
"""
import argparse, os, struct, sys, uuid, zlib

SECT = 512
REPO = "/home/rsl/image/mkimage_dc3588/xuanniao-image-project"
sys.path.insert(0, os.path.join(REPO, "tools"))
from bootctrl import pack_abc, new_state, ABC_OFF  # pinned contract

LAYOUT = [  # (name, first_lba, size_lba) ; None size = grow to backup area
    ("uboot",    0x00004000, 0x00002000),
    ("misc",     0x00006000, 0x00002000),
    ("boot_a",   0x00008000, 0x00020000),
    ("rootfs_a", 0x000b8000, 0x00400000),   # 2 GiB (shrunk vs board)
    ("rootfs_b", 0x004b8000, 0x00400000),
    ("boot_b",   0x008b8000, 0x00020000),
    ("userdata", 0x008d8000, None),
]

DATA_TYPE_GUID = bytes.fromhex("a2a0d0ebe5b9334487c068b6b72699c7")


def entry_bytes(first, last, name):
    u = uuid.uuid5(uuid.NAMESPACE_DNS, "reh:" + name)
    # GPT attributes: bit2 = legacy BIOS bootable.  Mark boot_a so the stock
    # U-Boot bootcmd chain (boot_android; boot_fit; bootrkp; run
    # distro_bootcmd) scans it: distro_bootcmd does `part list mmc 0
    # -bootable` and looks for boot.scr on the listed partitions.
    attrs = 0x4 if name == "boot_a" else 0
    e = DATA_TYPE_GUID + u.bytes_le \
        + struct.pack("<QQQ", first, last, attrs) \
        + name.encode("utf-16-le")
    return e.ljust(128, b"\0")[:128]


def header_bytes(my_lba, alt_lba, first_usable, last_usable, disk_guid,
                 ent_lba, nent, ent_crc):
    # sig(8) rev(4) size(4) crc(4) reserved(4) mylba(8) altlba(8)
    # first(8) last(8) guid(16) entlba(8) nent(4) entsize(4) entcrc(4) = 92
    core = (b"EFI PART" + struct.pack("<IIII", 0x00010000, 92, 0, 0)
            + struct.pack("<QQQQ", my_lba, alt_lba, first_usable, last_usable)
            + disk_guid
            + struct.pack("<QIII", ent_lba, nent, 128, ent_crc))
    crc = zlib.crc32(core) & 0xFFFFFFFF
    core = core[:16] + struct.pack("<I", crc) + core[20:]
    assert len(core) == 92, len(core)
    return core


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-o", "--out", required=True)
    ap.add_argument("--idb", help="vendor IDB / idblock (placed at LBA64)")
    ap.add_argument("--uboot", help="uboot partition image (deploy uboot-ab.img)")
    ap.add_argument("--rootfs-a", help="optional rootfs image bytes")
    ap.add_argument("--gib", type=int, default=8)
    args = ap.parse_args()

    total = args.gib * (1024 ** 3 // SECT)
    nent = len(LAYOUT)
    per = (nent * 128 + SECT - 1) // SECT
    backup_ent_lba = total - 1 - per
    first_usable, last_usable = 0x8000, backup_ent_lba - 1

    disk_guid = uuid.uuid5(uuid.NAMESPACE_DNS, "reh:disk").bytes_le
    entries = b""
    for name, first, size in LAYOUT:
        last = first + size - 1 if size else backup_ent_lba - 1
        entries += entry_bytes(first, last, name)
    ent_crc = zlib.crc32(entries) & 0xFFFFFFFF

    with open(args.out, "wb") as f:
        # protective MBR: one 0xEE record, starting_lba=1 (GPT primary
        # header LBA; Linux PMBR check requires it), size = total-1.
        # (Old code put 0xEE in the LBA field and wrote the size at a
        #  stray offset 16..20, so the 5.10 efi parser rejected the
        #  PMBR and no mmcblk0pN devices were created.)
        mbr = bytearray(SECT)
        part = bytearray(16)
        part[4] = 0xEE
        part[8:12] = struct.pack("<I", 1)
        part[12:16] = struct.pack("<I", total - 1)
        mbr[0x1BE:0x1CE] = part
        mbr[0x1FE:0x200] = b"\x55\xAA"
        f.seek(0); f.write(bytes(mbr))
        # primary GPT
        f.seek(1 * SECT)
        f.write(header_bytes(1, total - 1, first_usable, last_usable,
                             disk_guid, 2, nent, ent_crc))
        f.seek(2 * SECT)
        f.write(entries.ljust(per * SECT, b"\0"))
        # backup GPT
        f.seek(backup_ent_lba * SECT)
        f.write(entries.ljust(per * SECT, b"\0"))
        f.seek((total - 1) * SECT)
        f.write(header_bytes(total - 1, 1, first_usable, last_usable,
                             disk_guid, backup_ent_lba, nent, ent_crc))
        # idb at LBA64 (real BootROM slot; vendor IDB/idblock from mkidb.py)
        if args.idb:
            f.seek(64 * SECT)
            f.write(open(args.idb, "rb").read())
        if args.uboot:
            for nm, first, size in LAYOUT:
                if nm == "uboot":
                    data = open(args.uboot, "rb").read()
                    assert len(data) <= size * SECT
                    f.seek(first * SECT)
                    f.write(data)
        if args.rootfs_a:
            for nm, first, _ in LAYOUT:
                if nm == "rootfs_a":
                    f.seek(first * SECT)
                    f.write(open(args.rootfs_a, "rb").read())
        # misc: AvbABData at +ABC_OFF (SPL misc+2048 contract)
        for nm, first, _ in LAYOUT:
            if nm == "misc":
                f.seek(first * SECT + ABC_OFF)
                f.write(pack_abc(new_state(a_good=False)))
        f.truncate(total * SECT)
    print("wrote %s total=%dLB(=%dGiB sparse) backup_ent_lba=%x"
          % (args.out, total, args.gib, backup_ent_lba))


if __name__ == "__main__":
    main()
