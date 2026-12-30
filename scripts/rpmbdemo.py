#!/usr/bin/env python3
"""rpmbdemo.py — eMMC RPMB protocol demo (JEDEC JESD84-B51) over U-Boot.

Boots the source-mode chain (imgs/emmc-demo.img) with the serial console on
a unix socket, interrupts autoboot, and drives U-Boot's `mmc rpmb` commands
against the sd-card-mmc model's RPMB partition:

  key <addr>      program the authentication key (model: one-time, persisted)
  counter         get write counter (0x0200 frame)
  write           authenticated write (CMD23 rel + CMD25 request frame, then
                  result read)  -> model verifies HMAC-SHA256 over the frames
  read            authenticated read  -> model returns data frames with MAC in
                  the last frame; U-Boot verifies the MAC
  wrong-key write -> must be rejected with RPMB result 0x02 (Authentication
                     failure) and leave the write counter unchanged
  wrong-key read  -> U-Boot's MAC check must fail

U-Boot quirk handled by the model: its read request leaves block_count = 0 and
supplies the count via CMD23/CMD18 (the model defers the response until the
read starts).  U-Boot's `mw` count is hex (0x40 words = 256 bytes), so the
data message must stay below the key address 0x4000100.

MODEL-SIDE ONLY: never touches real hardware.
"""
import argparse, os, re, socket, struct, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def connect(path, deadline):
    while time.time() < deadline:
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.settimeout(2.0)
            s.connect(path)
            s.settimeout(1.0)
            return s
        except OSError:
            time.sleep(0.3)
    raise SystemExit("unix serial never came up")


class Term:
    def __init__(self, sock):
        self.s = sock
        self.buf = ""

    def rd(self, pat, timeout, mark=0):
        rx = re.compile(pat)
        end = time.time() + timeout
        while True:
            if rx.search(self.buf, mark):
                return True
            if time.time() > end:
                return False
            try:
                d = self.s.recv(4096)
            except socket.timeout:
                d = b""
            if d:
                self.buf += d.decode(errors="replace").replace("\r", "")
            else:
                time.sleep(0.05)

    def send(self, b):
        try:
            self.s.sendall(b)
            return True
        except (OSError, socket.timeout):
            return False

    def sendcmd(self, text):
        # pace input: the 16550 model's 16-byte rx fifo overruns on bursts
        data = (text + "\n").encode()
        for i in range(0, len(data), 6):
            if not self.send(data[i:i + 6]):
                time.sleep(0.2)
            time.sleep(0.06)

    def cmd(self, text, wait=40):
        mark = len(self.buf)
        self.sendcmd(text)
        self.rd(r"=>", wait, mark)
        return self.buf[mark:]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--idb", default="imgs/qidb-patched.bin")
    ap.add_argument("--emmc", default="imgs/emmc-demo.img")
    ap.add_argument("--otp", default="imgs/otp.bin")
    ap.add_argument("--rpmb", default="/tmp/reh-rpmb-demo.bin")
    ap.add_argument("--sock", default="/tmp/reh-rpmb-demo.sock")
    ap.add_argument("--log", default="evidence/rpmb-demo.log")
    args = ap.parse_args()

    try:
        os.unlink(args.rpmb)
    except OSError:
        pass
    try:
        os.unlink(args.sock)
    except OSError:
        pass

    qemu = [
        os.path.join(ROOT, "qemu/build/qemu-system-aarch64"),
        "-M", "rk3588-reh,bootrom-idb=" + args.idb + ",otp-file=" + args.otp
              + ",rpmb-file=" + args.rpmb,
        "-cpu", "cortex-a55", "-smp", "4", "-m", "2048", "-nodefaults",
        "-display", "none",
        "-serial", "unix:" + args.sock + ",server,nowait",
        "-drive", "if=none,id=mmc,format=raw,file=" + args.emmc,
    ]
    proc = subprocess.Popen(qemu, cwd=ROOT, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    ok = {}
    try:
        s = connect(args.sock, time.time() + 25)
        t = Term(s)
        t.rd(r"stop autoboot", 120)
        ok["banner(U-Boot 2017.09)"] = bool(re.search(r"U-Boot 2017\.09", t.buf))
        hit = False
        deadline = time.time() + 240
        while time.time() < deadline and not hit:
            for _ in range(6):
                t.send(b"\x03")
                time.sleep(0.1)
            t.send(b"\n")
            hit = t.rd(r"=>", 12)
        ok["shell prompt =>"] = hit
        t.cmd("mmc dev 0", 30)

        # eMMC RPMB: 32-byte auth key at 0x4000100, 256-byte data at 0x4000000
        # (NOTE: U-Boot `mw` counts are hex; 0x40 words == 256 bytes so the
        #  data message ends at 0x40000FF and leaves the key at 0x4000100).
        t.cmd("mw 0x4000100 0x11111111 8", 20)
        t.cmd("mw 0x4000000 0xa1b2c3d4 40", 20)
        t.cmd("md 0x4000100 2", 20)
        ok["key in RAM"] = "11111111 11111111" in t.buf

        # program the authentication key (U-Boot asks for confirmation; its
        # confirm_yesno() only accepts a CR-terminated "y")
        mark = len(t.buf)
        t.sendcmd("mmc rpmb key 0x4000100")
        saw = t.rd(r"Really perform", 30, mark)
        t.sendcmd("y\r")
        t.rd(r"=>", 60, mark)
        ok["key programming prompt"] = saw
        ok["key programmed"] = saw and "aborted" not in t.buf[mark:]

        out = t.cmd("mmc rpmb counter", 40)
        ok["counter starts at 0"] = "RPMB Write counter= 0" in out

        out = t.cmd("mmc rpmb write 0x4000000 0 1 0x4000100", 60)
        ok["authenticated write accepted"] = "1 RPMB blocks written: OK" in out

        out = t.cmd("mmc rpmb counter", 40)
        ok["write counter incremented"] = "RPMB Write counter= 1" in out

        out = t.cmd("mmc rpmb read 0x4001000 0 1 0x4000100", 60)
        ok["authenticated read + MAC verify"] = \
            "1 RPMB blocks read: OK" in out

        out = t.cmd("md 0x4001000 4", 20)
        ok["read-back data matches write"] = "a1b2c3d4 a1b2c3d4" in out

        # wrong key: model must reject the write MAC (result 0x02)
        t.cmd("mw 0x4000200 0x55555555 8", 20)
        out = t.cmd("mmc rpmb write 0x4000000 2 1 0x4000200", 60)
        ok["wrong-key write -> authentication failure"] = \
            "Authentication failure" in out
        out = t.cmd("mmc rpmb counter", 40)
        ok["counter unchanged after rejection"] = \
            "RPMB Write counter= 1" in out

        # wrong key on read: U-Boot's own MAC check must fail
        out = t.cmd("mmc rpmb read 0x4001000 0 1 0x4000200", 60)
        ok["wrong-key read -> MAC mismatch detected"] = "MAC error" in out

        time.sleep(1.0)
        s.close()
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()

    # host-side: the model persisted key/counter/data in the rpmb file
    try:
        b = open(os.path.join(ROOT, args.rpmb) if not
                 os.path.isabs(args.rpmb) else args.rpmb, "rb").read()
        ok["rpmb state file persisted"] = b[:8] == b"RPMBREH1"
        ok["persisted counter = 1"] = struct.unpack_from(">I", b, 16)[0] == 1
        ok["persisted key set"] = struct.unpack_from(">I", b, 20)[0] == 1
        ok["persisted data block 0"] = \
            b[512:516] == bytes.fromhex("d4c3b2a1")
    except OSError:
        ok["rpmb state file persisted"] = False

    os.makedirs(os.path.dirname(os.path.join(ROOT, args.log)), exist_ok=True)
    with open(os.path.join(ROOT, args.log), "w") as f:
        f.write(t.buf)
    print("---- rpmb demo results ----")
    allok = True
    for k, v in ok.items():
        print(("PASS  " if v else "FAIL  ") + k)
        allok &= v
    print("log:", args.log)
    sys.exit(0 if allok else 1)


if __name__ == "__main__":
    main()
