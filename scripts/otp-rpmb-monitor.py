#!/usr/bin/env python3
"""otp-rpmb-monitor.py — watch/decode the two persistent files of the rehearsal.

The QEMU machine keeps two persistent host files:

  imgs/otp.bin    OTP fuse array, 4 KiB = 0x400 little-endian u32 words
                  (rockchip-otpc: one-shot OR; word[8] low byte 0xff =
                  secure-boot enable; words 0x270..0x277 = 32-byte vendor OTP_RSA_HASH (IDB head otp data)
                  pubkey fingerprint; words 0x300..0x3FF = non-secure area)
  imgs/rpmb.bin   eMMC RPMB state: 512-byte header (magic "RPMBREH1",
                  BE version/size/write-counter/key_set, 32-byte key)
                  followed by the 2 MiB RPMB data area (256-byte blocks)

Both are mmap()/read() by QEMU at startup and rewritten with
g_file_set_contents() (write a temp file, then rename) after every fuse burn
and after RPMB key programming / each authenticated RPMB write.

Usage:
  scripts/otp-rpmb-monitor.py show            decode current files
  scripts/otp-rpmb-monitor.py show --data 8   also hexdump first 8 RPMB blocks
  scripts/otp-rpmb-monitor.py watch           live monitor (inotify) with diffs
  scripts/otp-rpmb-monitor.py watch --poll    fallback: poll mtime instead

The watch command explains what it sees:
  * OPEN / ACCESS / CLOSE_NOWRITE on a file  -> somebody (QEMU) is reading it
  * directory MOVED_TO otp.bin / rpmb.bin    -> atomic replace by a save
  * MODIFY / CLOSE_WRITE                     -> in-place write (burn-fuse.py)
and prints a decoded diff of what changed (which fuse words / which RPMB
header fields / which data blocks).

MODEL-SIDE ONLY (reads host rehearsal files; never touches real hardware).
"""
import argparse
import ctypes
import ctypes.util
import mmap
import os
import struct
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OTP_WORDS = 0x400
OTP_BYTES = OTP_WORDS * 4
RPMB_HDR = 512
RPMB_MAGIC = b"RPMBREH1"
RPMB_BLOCK = 256
SEC_BOOT_WORD = 8
FP_WORD0 = 0x270
NS_WORD0 = 0x300

# fuse regions that are named anywhere in the rehearsal
OTP_WORD_NAMES = {
    SEC_BOOT_WORD: "secure-boot enable byte (low byte 0xff)",
}
for _i in range(8):
    OTP_WORD_NAMES[FP_WORD0 + _i] = "QIDB pubkey fingerprint word %d/8" % _i

# kernel nvmem cells in the non-secure area (rk3588s.dtsi otp@fecc0000):
#   cpu-code@2   reg <0x02 0x2>   -> bytes 2..3 of word 0x300
#   id@7         reg <0x07 0x10>  -> bytes 7..22  (words 0x301..0x305)
#   cpu-version  reg <0x1c 0x1>   -> byte 0x1c       (word 0x307)
OTP_NS_LABELS = {
    0x300: "NS: cpu-code (bytes 2..3)",
    0x301: "NS: chip id bytes 0..3 (nvmem id@7)",
    0x302: "NS: chip id bytes 4..7",
    0x303: "NS: chip id bytes 8..11",
    0x304: "NS: chip id bytes 12..15",
    0x305: "NS: chip id bytes 16..19",
    0x307: "NS: cpu-version (byte 3, bits 3..5)",
}


def rel(path):
    p = os.path.abspath(path)
    rp = os.path.relpath(p, ROOT)
    return p if rp.startswith("..") else rp


def hexdump(data, base=0, limit=256, prefix="    "):
    out = []
    for off in range(0, min(len(data), limit), 16):
        chunk = data[off:off + 16]
        hx = " ".join("%02x" % b for b in chunk)
        asc = "".join(chr(b) if 32 <= b < 127 else "." for b in chunk)
        out.append("%s%08x: %-47s  %s" % (prefix, base + off, hx, asc))
    if len(data) > limit:
        out.append("%s... (%d bytes total)" % (prefix, len(data)))
    return "\n".join(out)


# --------------------------------------------------------------------------
# loaders
# --------------------------------------------------------------------------
def load_otp(path):
    try:
        with open(path, "rb") as f:
            b = f.read(OTP_BYTES)
    except OSError:
        return None
    if len(b) < OTP_BYTES:
        b = b + b"\0" * (OTP_BYTES - len(b))
    return struct.unpack("<%dI" % OTP_WORDS, b)


def load_rpmb(path):
    try:
        with open(path, "rb") as f:
            b = f.read(RPMB_HDR)
            if len(b) < RPMB_HDR:
                return None
            magic = b[:8]
            version = struct.unpack_from(">I", b, 8)[0]
            size = struct.unpack_from(">I", b, 12)[0]
            counter = struct.unpack_from(">I", b, 16)[0]
            key_set = struct.unpack_from(">I", b, 20)[0]
            key = b[24:56]
            data = f.read(size)
    except OSError:
        return None
    return {
        "magic": magic,
        "version": version,
        "size": size,
        "counter": counter,
        "key_set": key_set,
        "key": key,
        "data": data,
    }


# --------------------------------------------------------------------------
# decoders
# --------------------------------------------------------------------------
def decode_otp(words, full=False):
    lines = []
    sb = words[SEC_BOOT_WORD]
    lines.append("  word[0x008] = %08x   secure-boot enable byte = 0x%02x -> %s"
                 % (sb, sb & 0xff,
                    "ENABLED (0xff)" if (sb & 0xff) == 0xff else "disabled"))
    fp = struct.pack("<8I", *words[FP_WORD0:FP_WORD0 + 8])
    lines.append("  words[0x270..0x277] fingerprint = %s" % fp.hex())
    nz = [(i, v) for i, v in enumerate(words) if v]
    lines.append("  non-zero fuse words: %d" % len(nz))
    shown = 0
    for i, v in nz:
        if full or i in OTP_WORD_NAMES or i >= NS_WORD0 or shown < 12:
            name = OTP_WORD_NAMES.get(i) or OTP_NS_LABELS.get(i)
            if not name:
                name = ("NS area" if i >= NS_WORD0 else "secure area")
            lines.append("    word[0x%03x] = %08x   %s" % (i, v, name))
            shown += 1
    return lines


def decode_rpmb(st, data_blocks=0):
    lines = []
    if st["magic"] != RPMB_MAGIC:
        lines.append("  (no magic %r: not a rehearsal RPMB state file)"
                     % RPMB_MAGIC)
    lines.append("  header : magic=%s version=%d data_size=%d bytes"
                 % (st["magic"].decode(errors="replace"), st["version"],
                    st["size"]))
    lines.append("  write counter = %d   key_set = %d"
                 % (st["counter"], st["key_set"]))
    lines.append("  key    : %s" % st["key"].hex())
    nb = len(st["data"]) // RPMB_BLOCK
    blocks = [i for i in range(nb)
              if any(st["data"][i * RPMB_BLOCK:(i + 1) * RPMB_BLOCK])]
    lines.append("  data   : %d x 256-byte blocks, non-zero blocks: %s"
                 % (nb, blocks[:16] if blocks else "none"))
    for i in range(min(data_blocks, nb)):
        blk = st["data"][i * RPMB_BLOCK:(i + 1) * RPMB_BLOCK]
        if any(blk):
            lines.append("  block %d:" % i)
            lines.append(hexdump(blk, base=i * RPMB_BLOCK, limit=64))
    return lines


# --------------------------------------------------------------------------
# diffs
# --------------------------------------------------------------------------
def diff_otp(old, new):
    out = []
    if old is None:
        return out
    for i, (a, b) in enumerate(zip(old, new)):
        if a != b:
            name = OTP_WORD_NAMES.get(i) or OTP_NS_LABELS.get(i)
            if not name:
                name = ("non-secure area" if i >= NS_WORD0 else "secure area")
            out.append("    word[0x%03x]: %08x -> %08x   %s"
                       % (i, a, b, name))
    return out


def diff_rpmb(old, new):
    out = []
    if old is None:
        return out
    for f, label in (("counter", "write counter"), ("key_set", "key_set"),
                     ("version", "header version"), ("size", "data size")):
        if old[f] != new[f]:
            out.append("    %-16s: %s -> %s" % (label, old[f], new[f]))
    if old["key"] != new["key"]:
        out.append("    %-16s: %s -> %s" % ("auth key", old["key"].hex(),
                                            new["key"].hex()))
    ob, nb = old["data"], new["data"]
    changed = []
    for i in range(0, min(len(ob), len(nb)) // RPMB_BLOCK):
        a = ob[i * RPMB_BLOCK:(i + 1) * RPMB_BLOCK]
        b = nb[i * RPMB_BLOCK:(i + 1) * RPMB_BLOCK]
        if a != b:
            changed.append(i)
    if len(nb) != len(ob):
        out.append("    data area size: %d -> %d bytes" % (len(ob), len(nb)))
    if changed:
        out.append("    %d RPMB data block(s) changed: %s"
                   % (len(changed), changed[:16]))
        for i in changed[:4]:
            a = ob[i * RPMB_BLOCK:(i + 1) * RPMB_BLOCK]
            b = nb[i * RPMB_BLOCK:(i + 1) * RPMB_BLOCK]
            off = next((k for k in range(min(len(a), len(b))) if a[k] != b[k]),
                       0)
            out.append("      block %d: first diff at +0x%02x  %02x -> %02x"
                       % (i, off, a[off], b[off]))
    if not out:
        out.append("    (bytes identical; header/data unchanged)")
    return out


# --------------------------------------------------------------------------
# show
# --------------------------------------------------------------------------
def cmd_show(args):
    otp = load_otp(args.otp)
    rpmb = load_rpmb(args.rpmb)
    print("=== OTP fuse file  %s  (%d bytes = 0x%x words) ==="
          % (rel(args.otp), OTP_BYTES, OTP_WORDS))
    if otp is None:
        print("  (missing)")
    else:
        print("\n".join(decode_otp(otp, full=args.full)))
    print()
    print("=== RPMB state file  %s ===" % rel(args.rpmb))
    if rpmb is None:
        print("  (missing — the card creates it on first key program/write)")
    else:
        print("\n".join(decode_rpmb(rpmb, data_blocks=args.data)))
    return 0


# --------------------------------------------------------------------------
# watch (inotify)
# --------------------------------------------------------------------------
IN_ACCESS = 0x0001
IN_MODIFY = 0x0002
IN_ATTRIB = 0x0004
IN_CLOSE_WRITE = 0x0008
IN_CLOSE_NOWRITE = 0x0010
IN_OPEN = 0x0020
IN_MOVED_FROM = 0x0040
IN_MOVED_TO = 0x0080
IN_CREATE = 0x0100
IN_DELETE = 0x0200
IN_DELETE_SELF = 0x0400
IN_MOVE_SELF = 0x0800
IN_ISDIR = 0x40000000
IN_Q_OVERFLOW = 0x4000
IN_IGNORED = 0x8000
IN_NONBLOCK = 0x800
IN_CLOEXEC = 0x80000

EV_NAMES = [
    (IN_ACCESS, "ACCESS"), (IN_MODIFY, "MODIFY"), (IN_ATTRIB, "ATTRIB"),
    (IN_CLOSE_WRITE, "CLOSE_WRITE"), (IN_CLOSE_NOWRITE, "CLOSE_NOWRITE"),
    (IN_OPEN, "OPEN"), (IN_MOVED_FROM, "MOVED_FROM"), (IN_MOVED_TO, "MOVED_TO"),
    (IN_CREATE, "CREATE"), (IN_DELETE, "DELETE"),
    (IN_DELETE_SELF, "DELETE_SELF"), (IN_MOVE_SELF, "MOVE_SELF"),
    (IN_IGNORED, "IGNORED"), (IN_Q_OVERFLOW, "Q_OVERFLOW"),
]


def ev_str(mask):
    return "|".join(n for bit, n in EV_NAMES if mask & bit) or "?"


def read_mmap(path):
    """Read a file without generating inotify IN_ACCESS (mmap, not read()).

    Still generates OPEN/CLOSE_NOWRITE, which the caller drains.
    """
    try:
        fd = os.open(path, os.O_RDONLY)
    except OSError:
        return None
    try:
        st = os.fstat(fd)
        if st.st_size == 0:
            return b""
        m = mmap.mmap(fd, 0, prot=mmap.PROT_READ)
        try:
            return m[:]
        finally:
            m.close()
    finally:
        os.close(fd)


class Watch:
    """inotify-based monitor with decoded diffs (plus a --poll fallback)."""

    def __init__(self, otp, rpmb, poll=False):
        self.paths = [os.path.abspath(otp), os.path.abspath(rpmb)]
        self.tags = {self.paths[0]: "OTP", self.paths[1]: "RPMB"}
        self.poll = poll
        self.fd = None
        self.libc = None
        self.wd_file = {}
        self.wd_dir = {}
        if not poll:
            self._init_inotify()
        self.last = {p: self.snap(p) for p in self.paths}

    # ---- snapshots --------------------------------------------------------
    def _suspend_file_watch(self, path):
        if self.fd is None:
            return
        for wd, p in list(self.wd_file.items()):
            if p == path:
                self.libc.inotify_rm_watch(self.fd, wd)
                del self.wd_file[wd]

    def snap(self, path):
        # our own read must not be reported as somebody reading the file:
        # detach the file watch for the duration of the snapshot
        self._suspend_file_watch(path)
        try:
            raw = read_mmap(path)
        finally:
            if self.fd is not None:
                self._arm_file(path)
        if raw is None:
            return None
        if path == self.paths[0]:
            if len(raw) < OTP_BYTES:
                raw += b"\0" * (OTP_BYTES - len(raw))
            return struct.unpack("<%dI" % OTP_WORDS, raw[:OTP_BYTES])
        if len(raw) < RPMB_HDR:
            return None
        size = struct.unpack_from(">I", raw, 12)[0]
        return {
            "magic": raw[:8],
            "version": struct.unpack_from(">I", raw, 8)[0],
            "size": size,
            "counter": struct.unpack_from(">I", raw, 16)[0],
            "key_set": struct.unpack_from(">I", raw, 20)[0],
            "key": raw[24:56],
            "data": raw[RPMB_HDR:RPMB_HDR + size],
        }

    # ---- inotify plumbing -------------------------------------------------
    def _init_inotify(self):
        libc = ctypes.CDLL(ctypes.util.find_library("c"), use_errno=True)
        self.libc = libc
        self.fd = libc.inotify_init1(IN_NONBLOCK | IN_CLOEXEC)
        if self.fd < 0:
            raise OSError(ctypes.get_errno(), "inotify_init1 failed")
        for d in sorted({os.path.dirname(p) for p in self.paths}):
            if os.path.isdir(d):
                wd = libc.inotify_add_watch(
                    self.fd, d.encode(),
                    IN_CREATE | IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_TO |
                    IN_MOVED_FROM | IN_DELETE | IN_ATTRIB)
                if wd >= 0:
                    self.wd_dir[wd] = d
        for p in self.paths:
            self._arm_file(p)

    def _arm_file(self, path):
        if not os.path.exists(path):
            return
        wd = self.libc.inotify_add_watch(
            self.fd, path.encode(),
            IN_OPEN | IN_ACCESS | IN_MODIFY | IN_CLOSE_WRITE |
            IN_CLOSE_NOWRITE | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF)
        if wd >= 0:
            self.wd_file[wd] = path

    def _read_events(self, timeout):
        import select
        r, _, _ = select.select([self.fd], [], [], timeout)
        if not r:
            return []
        data = os.read(self.fd, 65536)
        events = []
        off = 0
        while off < len(data):
            wd, mask, cookie, nlen = struct.unpack_from("iIII", data, off)
            off += 16
            name = data[off:off + nlen].split(b"\0", 1)[0].decode(
                errors="replace")
            off += nlen
            events.append((wd, mask, name))
        return events

    # ---- reporting --------------------------------------------------------
    def report_diff(self, path):
        old = self.last[path]
        new = self.snap(path)
        if old is not None and new is not None and old != new:
            if path == self.paths[0]:
                print("\n".join(diff_otp(old, new)))
            else:
                print("\n".join(diff_rpmb(old, new)))
        elif old is None and new is not None:
            if path == self.paths[0]:
                print("    (OTP fuse file appeared / first snapshot)")
            else:
                print("    (RPMB state file appeared: write counter=%d "
                      "key_set=%d key=%s)"
                      % (new["counter"], new["key_set"], new["key"].hex()))
        elif old is not None and new is None:
            print("    (%s file deleted)" % self.tags[path])
        self.last[path] = new

    def handle(self, events, dirty):
        for wd, mask, name in events:
            ts = time.strftime("%H:%M:%S")
            if wd in self.wd_dir:
                base = os.path.basename(name)
                if not any(base == os.path.basename(p) or
                           base.startswith(os.path.basename(p) + ".")
                           for p in self.paths):
                    continue        # unrelated file activity in imgs/
                dpath = os.path.join(self.wd_dir[wd], name)
                tgt = any(base == os.path.basename(p) for p in self.paths)
                tmp = any(base.startswith(os.path.basename(p) + ".")
                          for p in self.paths)
                # inotify's directory watch also reports MODIFY/CLOSE_WRITE of
                # the target itself: the file watch below prints those, so
                # keep only the rename/create/delete events here (plus the
                # temp-file activity of the atomic g_file_set_contents save)
                if tgt and not (mask & (IN_MOVED_TO | IN_MOVED_FROM |
                                        IN_CREATE | IN_DELETE)):
                    for p in self.paths:
                        if base == os.path.basename(p) and mask & IN_DELETE:
                            self.last[p] = None
                    continue
                if tmp and not (mask & (IN_CREATE | IN_MODIFY |
                                        IN_CLOSE_WRITE | IN_MOVED_FROM |
                                        IN_DELETE)):
                    continue
                kind = ("atomic-replace" if tgt and (mask & IN_MOVED_TO)
                        else ("tmp-file" if tmp else "dir"))
                print("[%s] %-14s %-40s %s"
                      % (ts, kind, rel(dpath), ev_str(mask)))
                for p in self.paths:
                    if base == os.path.basename(p) and mask & (
                            IN_MOVED_TO | IN_CREATE | IN_MODIFY |
                            IN_CLOSE_WRITE | IN_DELETE):
                        dirty.add(p)
                    elif base.startswith(os.path.basename(p) + ".") and mask & (
                            IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_TO):
                        dirty.add(p)
            elif wd in self.wd_file:
                p = self.wd_file[wd]
                tag = self.tags[p]
                if mask & (IN_IGNORED | IN_MOVE_SELF | IN_DELETE_SELF):
                    # old inode went away (g_file_set_contents rename / unlink)
                    del self.wd_file[wd]
                    dirty.add(p)
                    continue
                if mask & IN_ATTRIB:
                    # metadata-only chatter (link count on replace); the
                    # rename / modify events carry the actual content change
                    mask &= ~IN_ATTRIB
                    if not mask:
                        continue
                if mask & (IN_MODIFY | IN_CLOSE_WRITE):
                    dirty.add(p)
                print("[%s] %-4s %-28s %s" % (ts, tag, rel(p), ev_str(mask)))

    # ---- loops ------------------------------------------------------------
    def run(self):
        print("watching: OTP=%s  RPMB=%s   (Ctrl-C to stop)"
              % (rel(self.paths[0]), rel(self.paths[1])))
        print("legend: OPEN/ACCESS/CLOSE_NOWRITE = file read; "
              "MODIFY/CLOSE_WRITE = in-place write;")
        print("        dir MOVED_TO <name> = atomic replace by "
              "g_file_set_contents (<name>.XXXXXX temp then rename)")
        if self.poll:
            self._run_poll()
        else:
            self._run_inotify()

    def _run_inotify(self):
        try:
            while True:
                events = self._read_events(0.5)
                dirty = set()
                self.handle(events, dirty)
                if dirty:
                    time.sleep(0.06)   # let the write settle
                    for p in dirty:
                        self.report_diff(p)
        except KeyboardInterrupt:
            print()

    def _run_poll(self):
        prev = {}
        for p in self.paths:
            try:
                st = os.stat(p)
                prev[p] = (st.st_mtime_ns, st.st_size, st.st_ino)
            except OSError:
                prev[p] = None
        try:
            while True:
                time.sleep(0.2)
                for p in self.paths:
                    try:
                        st = os.stat(p)
                        key = (st.st_mtime_ns, st.st_size, st.st_ino)
                    except OSError:
                        key = None
                    if key != prev[p]:
                        ts = time.strftime("%H:%M:%S")
                        if key is None:
                            print("[%s] %-4s %-28s deleted"
                                  % (ts, self.tags[p], rel(p)))
                            self.last[p] = None
                        else:
                            print("[%s] %-4s %-28s changed "
                                  "(mtime=%d size=%d inode=%d)"
                                  % (ts, self.tags[p], rel(p), st.st_mtime_ns,
                                     st.st_size, st.st_ino))
                            self.report_diff(p)
                        prev[p] = key
        except KeyboardInterrupt:
            print()


def main():
    ap = argparse.ArgumentParser(
        description="decode/watch the rehearsal OTP fuse and RPMB state files")
    ap.add_argument("cmd", choices=["show", "watch"], help="what to do")
    ap.add_argument("--otp", default=os.path.join(ROOT, "imgs/otp.bin"),
                    help="OTP fuse file (default imgs/otp.bin)")
    ap.add_argument("--rpmb", default=os.path.join(ROOT, "imgs/rpmb.bin"),
                    help="RPMB state file (default imgs/rpmb.bin)")
    ap.add_argument("--data", type=int, default=0,
                    help="show: hexdump first N RPMB data blocks")
    ap.add_argument("--full", action="store_true",
                    help="show: list every non-zero fuse word")
    ap.add_argument("--poll", action="store_true",
                    help="watch: poll the files instead of using inotify")
    args = ap.parse_args()
    if args.cmd == "show":
        return cmd_show(args)
    w = Watch(args.otp, args.rpmb, poll=args.poll)
    w.run()
    return 0


if __name__ == "__main__":
    sys.exit(main())
