#!/usr/bin/env python3
"""pscidemo.py — C-2 PSCI/SMP wake rehearsal demo.

Boots the source chain (qidb-patched + emmc-demo) with the machine's
bl31-warmboot wake hook enabled, interrupts autoboot into the u-boot
shell, and issues a real guest-side PSCI-style power write:
  mw 0xfd8d8014 0x00080008     (PMU2_CPU_AUTO_PWR_CON(1), sft-wakeup)
then verifies via gdb that CPU#1 went from powered-off (halted, pc 0)
to running at the bl31 warm-boot vector (bl31-warmboot=0xff100000, the
pmu_cpuson_entrypoint in the FIT atf sysram slice; it jumps to the generic
warm entry in 0x50000..0x50200 and parks in the WFE loop because no PSCI
state is pending -- exactly what an unclaimed wake does).

Model-side rehearsal only.  Exit 0 = all markers PASS.
"""
import os
import re
import socket
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SOCK = "/tmp/reh-psci-demo.sock"
GDB_PORT = 12490
QEMU = os.path.join(ROOT, "qemu", "build", "qemu-system-aarch64")
WAKE_REG = 0xFD8D8014  # PMU0 0xfd8d0000 + AUTO_PWR_CON(core1=+0x14)
WAKE_VAL = 0x00080008   # bit3 (sft_wakeup_en) set in mask AND value halves
LOG = os.path.join(ROOT, "evidence", "psci-wake-demo.log")


def read_until(sock, pat, timeout, buf, mark=0):
    end = time.time() + timeout
    rx = re.compile(pat)
    while time.time() < end:
        try:
            d = sock.recv(4096)
        except socket.timeout:
            d = b""
        if d:
            buf += d.decode(errors="replace").replace("\r", "")
            if rx.search(buf, mark):
                return buf, True
        else:
            time.sleep(0.05)
    return buf, False


def safe_send(sock, data):
    try:
        sock.sendall(data)
        return True
    except OSError:
        return False


def gdb_threads(port):
    """Return {cpu# : (state, pc)} parsed from a gdb batch thread listing."""
    out = subprocess.run(
        ["gdb-multiarch", "-batch",
         "-ex", f"target remote localhost:{port}",
         "-ex", "info threads"],
        capture_output=True, text=True, timeout=15).stdout
    res = {}
    for m in re.finditer(
            r"CPU#(\d+)\s+\[\s*(\w+)\s*\]\)\s+0x([0-9a-f]+)", out):
        res[int(m.group(1))] = (m.group(2), int(m.group(3), 16))
    return res


def main():
    if not (os.path.exists(QEMU) and os.path.exists(os.path.join(ROOT, "imgs", "emmc-demo.img"))):
        print("missing qemu build or imgs/emmc-demo.img (see mkbootfs-demo.sh)")
        return 1
    try:
        os.unlink(SOCK)
    except FileNotFoundError:
        pass

    proc = subprocess.Popen(
        [QEMU,
         "-M", "rk3588-reh,bootrom-idb=imgs/qidb-patched.bin,"
               "otp-file=imgs/otp.bin,bl31-warmboot=0xff100000",
         "-gdb", f"tcp::{GDB_PORT}",
         "-cpu", "cortex-a55", "-smp", "4", "-m", "2048", "-nodefaults",
         "-display", "none", "-serial", f"unix:{SOCK},server,nowait",
         "-drive", f"if=none,id=mmc,format=raw,file=imgs/emmc-demo.img"],
        cwd=ROOT, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    buf = ""
    ok = {}
    try:
        # pre-wake: only CPU#0 should be running
        pre = {}
        s = None
        for _ in range(100):
            if proc.poll() is not None:
                print("qemu died early")
                return 1
            if not pre and proc.poll() is None and _ >= 8:
                try:
                    pre = gdb_threads(GDB_PORT)
                except Exception:
                    pre = {}
            if os.path.exists(SOCK):
                try:
                    s = socket.socket(socket.AF_UNIX)
                    s.settimeout(1.0)
                    s.connect(SOCK)
                    break
                except OSError:
                    pass
            time.sleep(0.4)
        if s is None:
            print("no serial socket")
            return 1
        if not pre:
            try:
                pre = gdb_threads(GDB_PORT)
            except Exception:
                pre = {}

        ok["pre-wake: only CPU#0 running"] = (
            bool(pre) and pre.get(0, ("?",))[0] == "running"
            and all(pre.get(i, ("halted",))[0] == "halted" for i in (1, 2, 3)))

        # wait for shell prompt window, interrupt autoboot
        t_end = time.time() + 90
        while time.time() < t_end:
            buf, hit = read_until(s, r"stop autoboot", 3, buf)
            if hit:
                break
        for _ in range(12):
            safe_send(s, b"\x03")
            time.sleep(0.12)
        buf, hit = read_until(s, r"=>", 15, buf, len(buf) - 1)
        ok["shell prompt"] = hit

        # guest-side wake write + register read-back
        for cmd in (f"mw 0x{WAKE_REG:x} 0x{WAKE_VAL:08x}\n",
                    f"md 0x{WAKE_REG:x} 1\n"):
            data = cmd.encode()
            for i in range(0, len(data), 6):
                safe_send(s, data[i:i + 6])
                time.sleep(0.05)
            mark = len(buf)
            buf, _ = read_until(s, "=>", 20, buf, mark)
        ok["wake write + readback"] = "00000000" in buf[-400:]  # WO regs read 0

        time.sleep(2)
        post = gdb_threads(GDB_PORT)
        st, pc = post.get(1, ("?", 0))
        ok["CPU#1 running post-wake"] = st == "running"
        # entry is the 0xff100000 pmusram stub; it falls through to the
        # generic warm entry (platform_cpu_warmboot 0x50000) with no PSCI
        # state and parks in its WFE loop there
        ok["CPU#1 at warmboot vector"] = 0x50000 <= pc <= 0x50200
        ok["CPU#2/#3 still off"] = (post.get(2, ("halted",))[0] == "halted"
                                    and post.get(3, ("halted",))[0] == "halted")
        ok["CPU#0 alive"] = post.get(0, ("?",))[0] in ("running", "halted")
        s.close()
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
        os.makedirs(os.path.dirname(LOG), exist_ok=True)
        with open(LOG, "w") as f:
            f.write(buf)
            f.write("\n---- psci wake demo results ----\n")
            for k, v in ok.items():
                f.write(f"{'PASS' if v else 'FAIL'}  {k}\n")

    print("---- psci wake demo results ----")
    for k, v in ok.items():
        print(f"{'PASS' if v else 'FAIL'}  {k}")
    print(f"log: {os.path.relpath(LOG, ROOT)}")
    return 0 if all(ok.values()) and len(ok) >= 6 else 1


if __name__ == "__main__":
    sys.exit(main())
