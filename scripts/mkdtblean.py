#!/usr/bin/env python3
"""mkdtblean.py — derive the rehearsal "lean 2cpu" dtb from the board dtb.

Usage: mkdtblean.py <full.dtb> <out-lean.dtb>

The QEMU rehearsal machine has 2 cores, and no modelled GPU/USB/PCIe/SATA/
TSADC/VOP/RGA/... blocks.  Derive the dtb the E-stage boot_a uses:
  * drop the cpu@200..cpu@700 nodes (boots cleanly with -smp 2; the
    full dtb logs "/cpus/cpu-map/cluster0/core3: Can't get CPU for leaf core");
  * mark the peripherals that cannot probe (or only add timeout noise)
    status = "disabled";
  * drop /chosen/bootargs: the vendor U-Boot booti concatenates the dtb
    bootargs after the env bootargs, so the board's "console=ttyFIQ0 ...
    root=PARTUUID=..." re-enabled a second console (duplicated and
    interleaved serial log -> flaky evidence markers) and re-added a
    conflicting root=PARTUUID=... argument.
Everything is a pure text transform of `dtc -I dtb -O dts`, so the result
is deterministic for a given dtc and input dtb.
"""
import re
import subprocess
import sys

DROP = {
    "cpus/cpu@200", "cpus/cpu@300", "cpus/cpu@400",
    "cpus/cpu@500", "cpus/cpu@600", "cpus/cpu@700",
}

DISABLE = [
    "dfi@fe060000", "gpu@fb000000", "hdmiphy@fed60000", "hdmiphy@fed70000",
    "i2s@fddf0000", "i2s@fddf4000", "i2s@fddf8000", "i2s@fe470000",
    "iep@fdbb0000", "jpegd@fdb90000", "pcie@fe170000", "pcie@fe180000",
    "rga@fdb60000", "rga@fdb70000", "rga@fdb80000",
    "sata@fe210000",
    "syscon@fd5d0000/usb2-phy@0",
    "syscon@fd5d4000/usb2-phy@4000",
    "syscon@fd5d8000/usb2-phy@8000",
    "syscon@fd5dc000/usb2-phy@c000",
    "tsadc@fec00000",
    "usb@fc800000", "usb@fc840000", "usb@fc880000", "usb@fc8c0000",
    "usbdrd3_0/usb@fc000000", "usbdrd3_1/usb@fc400000",
    "usbhost3_0/usb@fcd00000",
    "vdpu@fdb50400", "vop@fdd90000",
]

NODE_OPEN = re.compile(r"^(\s*)([A-Za-z0-9,._@+\-]+) \{$")
STATUS = re.compile(r'^\s*status = ".*";\s*$')


def blocks(lines):
    """Return list of (path, start, end) for every node in a dtc dts."""
    out, stack = [], []
    for i, ln in enumerate(lines):
        m = NODE_OPEN.match(ln)
        if m:
            stack.append((m.group(2), i))
            continue
        if ln.strip() in ("};", "}") and stack:
            name, start = stack.pop()
            path = "/".join(n for n, _ in stack + [(name, start)])
            out.append((path, start, i))
    return out


def match(path, pat):
    return path == pat or path.endswith("/" + pat)


def main():
    src, dst = sys.argv[1], sys.argv[2]
    dts = subprocess.run(["dtc", "-I", "dtb", "-O", "dts", src],
                         check=True, capture_output=True, text=True).stdout
    lines = dts.splitlines(keepends=True)
    bl = blocks(lines)
    delete = set()
    edits = {}          # line index -> replacement line
    insert = {}         # line index -> text to insert after it
    for path, s, e in bl:
        if any(match(path, p) for p in DROP):
            delete.update(range(s, e + 1))
            continue
        if match(path, "chosen"):
            for j in range(s, e + 1):
                if re.match(r'^\s*bootargs\s*=', lines[j]):
                    delete.add(j)
            continue
        if any(match(path, p) for p in DISABLE):
            st = None
            for j in range(s, e + 1):
                if STATUS.match(lines[j]):
                    st = j
                    break
            if st is not None:
                edits[st] = re.sub(r'"[^"]*"', '"disabled"', lines[st])
            else:
                indent = re.match(r"^\s*", lines[s]).group(0) + "\t"
                insert[s] = indent + 'status = "disabled";\n'
        # The rehearsal's source-built TF-A BL31 (TF-A 2.13, built from
        # source) runs 0x40000..0xdc000 (BSS + xlat tables past the 0xa0000
        # end of the 0x40000..0xa0000 ATF reservation the product preloader
        # announces).  The kernel otherwise gets a RAM bank at
        # 0xa0000..0x100000, overwrites BL31's BSS/xlat tables and the next
        # SMC faults on the EL3 vector fetch (translation fault, vCPU parks
        # on the vector -> RCU stall).  Reserve the tail as no-map.
        if match(path, "reserved-memory") and e - 1 not in insert:
            insert[e - 1] = ("\n\t\tbl31-tail@a0000 {\n"
                         "\t\t\treg = <0x0 0xa0000 0x0 0x60000>;\n"
                         "\t\t\tno-map;\n"
                         "\t\t};\n")
    out = []
    for i, ln in enumerate(lines):
        if i in delete:
            continue
        out.append(edits.get(i, ln))
        if i in insert:
            out.append(insert[i])
    lean = "".join(out)
    tmp = dst + ".dts.tmp"
    open(tmp, "w").write(lean)
    subprocess.run(["dtc", "-I", "dts", "-O", "dtb", "-o", dst, tmp],
                   check=True, capture_output=True, text=True)
    import os
    os.unlink(tmp)


if __name__ == "__main__":
    main()
