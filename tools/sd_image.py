#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Make a microSD card image for the emulator: MBR + one FAT32 partition, empty or
filled from a directory.

    tools/sd_image.py OUT.img [SIZE] [--from DIR]
        SIZE: 4G default; K/M/G suffix; a power of 2 (QEMU's SD card needs one)
        DIR:  its contents become the card's root (e.g. a copy of a real card:
              DIR/KENWOOD/TH-D74/...); names, folders and modification times kept

Cards over 2 GiB are SDHC (block addressing), as a real 4-32 GB microSD card would
be. The layout follows what an SD-formatted card uses: partition at sector 8192
(4 MiB), type 0x0C (FAT32 LBA), 32 KiB clusters, two FATs, root directory in
cluster 2, FSInfo in sector 1 and a backup boot sector in sector 6. Files are
stored contiguously, with long (VFAT) names where the name is not a plain 8.3
upper-case name. The image file is sparse: only metadata and file data are written (on Windows the
file is marked sparse first, so a 4 GiB card takes a few hundred KB of disk). emu/panel/panel.py
--make-card uses make_image() for a blank card.

Use it with  emu/hmp_run.py ... -- -drive if=sd,file=OUT.img,format=raw
and list what the radio wrote with  7z l OUT.img  (7z opens the FAT partition).
"""
import os
import struct
import sys
import time
from pathlib import Path

SECTOR = 512
PART_START = 8192
RSVD = 32
NFATS = 2
EOC = 0x0FFFFFFF
SFN_CHARS = set("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&'()-@^_`{}~")


def parse_size(text):
    mult = {"K": 1 << 10, "M": 1 << 20, "G": 1 << 30}
    n = int(text[:-1]) * mult[text[-1].upper()] if text[-1].upper() in mult else int(text)
    if n & (n - 1) or n < (64 << 20):
        sys.exit(f"size {text}: must be a power of 2 and at least 64M")
    return n


def boot_sector(total, spc, fatsz, hidden):
    bs = bytearray(SECTOR)
    bs[0:3] = b"\xEB\x58\x90"
    bs[3:11] = b"MSWIN4.1"
    struct.pack_into("<HBHBHHBHHHII", bs, 11, SECTOR, spc, RSVD, NFATS, 0, 0, 0xF8, 0,
                     63, 255, hidden, total)
    struct.pack_into("<IHHIHH", bs, 36, fatsz, 0, 0, 2, 1, 6)
    bs[64] = 0x80                                  # drive number
    bs[66] = 0x29                                  # extended boot signature
    struct.pack_into("<I", bs, 67, 0x74D74D74)     # volume serial
    bs[71:82] = b"NO NAME    "
    bs[82:90] = b"FAT32   "
    bs[510:512] = b"\x55\xAA"
    return bs


def fsinfo(free, next_free):
    fs = bytearray(SECTOR)
    struct.pack_into("<I", fs, 0, 0x41615252)
    struct.pack_into("<III", fs, 484, 0x61417272, free, next_free)
    struct.pack_into("<I", fs, 508, 0xAA550000)
    return fs


def fat_time(mtime):
    t = time.localtime(mtime)
    date = max(t.tm_year - 1980, 0) << 9 | t.tm_mon << 5 | t.tm_mday
    return date, t.tm_hour << 11 | t.tm_min << 5 | t.tm_sec // 2


def plain_sfn(name):
    """The 11-byte short name if NAME is already a valid upper-case 8.3 name."""
    base, dot, ext = name.partition(".")
    if (name in (".", "..") or "." in ext or not 1 <= len(base) <= 8 or len(ext) > 3
            or not set(base + ext) <= SFN_CHARS):
        return None
    return (base.ljust(8) + ext.ljust(3)).encode()


def make_sfn(name, used):
    base, _, ext = name.rpartition(".") if "." in name[1:] else (name, "", "")
    clean = lambda s: "".join(c if c in SFN_CHARS else "_" for c in s.upper().replace(" ", ""))
    base, ext = clean(base) or "_", clean(ext)[:3]
    for n in range(1, 1000000):
        tail = f"~{n}"
        sfn = (base[:8 - len(tail)] + tail).ljust(8) + ext.ljust(3)
        if sfn not in used:
            return sfn.encode()
    sys.exit(f"no short name for {name}")


def lfn_entries(name, sfn):
    chk = 0
    for b in sfn:
        chk = (((chk & 1) << 7) + (chk >> 1) + b) & 0xFF
    units = list(name.encode("utf-16-le"))
    units = [units[i] | units[i + 1] << 8 for i in range(0, len(units), 2)]
    n = -(-len(units) // 13)
    units += [0] if len(units) % 13 else []
    units += [0xFFFF] * (n * 13 - len(units))
    out = []
    for seq in range(n, 0, -1):
        part = units[(seq - 1) * 13:seq * 13]
        e = bytearray(32)
        e[0] = seq | (0x40 if seq == n else 0)
        struct.pack_into("<5H", e, 1, *part[0:5])
        e[11], e[13] = 0x0F, chk
        struct.pack_into("<6H", e, 14, *part[5:11])
        struct.pack_into("<2H", e, 28, *part[11:13])
        out.append(bytes(e))
    return out


def short_entry(sfn, attr, cluster, size, mtime):
    date, tm = fat_time(mtime)
    e = bytearray(32)
    e[0:11] = sfn
    e[11] = attr
    struct.pack_into("<HHHHHHHI", e, 14, tm, date, date, cluster >> 16, tm, date,
                     cluster & 0xFFFF, size)
    return bytes(e)


class Card:
    def __init__(self, f, spc, data_start, nclusters):
        self.f, self.spc, self.data_start = f, spc, data_start
        self.csize = spc * SECTOR
        self.fat = {0: 0x0FFFFFF8, 1: EOC}
        self.next, self.limit = 2, nclusters + 2

    def alloc(self, nbytes):
        n = max(1, -(-nbytes // self.csize))
        first = self.next
        if first + n > self.limit:
            sys.exit("the files do not fit on the card")
        for c in range(first, first + n):
            self.fat[c] = c + 1
        self.fat[first + n - 1] = EOC
        self.next += n
        return first

    def write(self, cluster, data):
        self.f.seek(self.data_start + (cluster - 2) * self.csize)
        self.f.write(data)

    def add_dir(self, path, cluster, parent, mtime):
        """Write directory PATH, already given CLUSTER, and everything below it."""
        entries, used = [], set()
        if parent is not None:                      # not the root
            entries.append(short_entry(b".          ", 0x10, cluster, 0, mtime))
            entries.append(short_entry(b"..         ", 0x10, parent, 0, mtime))
        children = sorted(path.iterdir(), key=lambda p: (not p.is_dir(), p.name))
        plan = []
        for child in children:
            sfn = plain_sfn(child.name)
            lfn = []
            if sfn is None or sfn.decode() in used:
                sfn = make_sfn(child.name, used)
                lfn = lfn_entries(child.name, sfn)
            used.add(sfn.decode())
            plan.append((child, sfn, lfn))
        nentries = len(entries) + sum(1 + len(l) for _, _, l in plan) + 1
        if nentries * 32 > self.csize:
            sys.exit(f"{path}: too many entries for one cluster")   # enough for a radio's card
        subdirs = []
        for child, sfn, lfn in plan:
            st = child.stat()
            if child.is_dir():
                c = self.alloc(0)
                subdirs.append((child, c, st.st_mtime))
                entries += lfn + [short_entry(sfn, 0x10, c, 0, st.st_mtime)]
            else:
                data = child.read_bytes()
                c = self.alloc(len(data)) if data else 0
                if data:
                    self.write(c, data)
                entries += lfn + [short_entry(sfn, 0x20, c, len(data), st.st_mtime)]
        self.write(cluster, b"".join(entries).ljust(self.csize, b"\0"))
        for child, c, mt in subdirs:
            self.add_dir(child, c, 0 if parent is None else cluster, mt)


def set_sparse(f):
    """Windows/NTFS: mark the file sparse before it is extended, so the empty space takes no disk."""
    if os.name != "nt":
        return
    try:
        import ctypes
        import msvcrt
        from ctypes import wintypes
        k32 = ctypes.WinDLL("kernel32", use_last_error=True)
        k32.DeviceIoControl.argtypes = [wintypes.HANDLE, wintypes.DWORD, ctypes.c_void_p, wintypes.DWORD,
                                        ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD),
                                        ctypes.c_void_p]
        got = wintypes.DWORD()
        k32.DeviceIoControl(msvcrt.get_osfhandle(f.fileno()), 0x900C4, None, 0, None, 0,   # FSCTL_SET_SPARSE
                            ctypes.byref(got), None)
    except (OSError, AttributeError, ImportError):
        pass                                                    # not sparse: still a valid image


def make_image(out, size, src=None, quiet=False):
    total = size // SECTOR - PART_START
    spc = 64 if size > (2 << 30) else 8                       # 32 KiB / 4 KiB clusters
    fatsz = -(-(total - RSVD) // ((256 * spc + NFATS) // 2))
    clusters = (total - RSVD - NFATS * fatsz) // spc
    if clusters < 65525:
        sys.exit(f"{clusters} clusters is too few for FAT32; use a larger size")

    mbr = bytearray(SECTOR)
    struct.pack_into("<B3sB3sII", mbr, 446, 0x00, b"\xFE\xFF\xFF", 0x0C, b"\xFE\xFF\xFF",
                     PART_START, total)
    mbr[510:512] = b"\x55\xAA"
    p = PART_START * SECTOR
    data_start = p + (RSVD + NFATS * fatsz) * SECTOR

    with open(out, "wb") as f:
        set_sparse(f)
        f.truncate(size)
        card = Card(f, spc, data_start, clusters)
        root = card.alloc(0)                                    # cluster 2
        if src:
            card.add_dir(src, root, None, src.stat().st_mtime)
        used = card.next - 2
        bs = boot_sector(total, spc, fatsz, PART_START)
        info = fsinfo(clusters - used, card.next)
        for off, data in [(0, mbr), (p, bs), (p + SECTOR, info), (p + 6 * SECTOR, bs),
                          (p + 7 * SECTOR, info)]:
            f.seek(off)
            f.write(data)
        fat = bytearray(4 * card.next)
        for c, v in card.fat.items():
            struct.pack_into("<I", fat, 4 * c, v)
        for i in range(NFATS):
            f.seek(p + (RSVD + i * fatsz) * SECTOR)
            f.write(fat)
    if not quiet:
        print(f"{out}: {size >> 20} MiB, FAT32 at sector {PART_START}, {clusters} clusters of "
              f"{spc * SECTOR // 1024} KiB, FAT {fatsz} sectors, {used} clusters used")


def main():
    args = sys.argv[1:]
    src = None
    if "--from" in args:
        i = args.index("--from")
        src = Path(args[i + 1])
        del args[i:i + 2]
        if not src.is_dir():
            sys.exit(f"{src}: not a directory")
    if len(args) not in (1, 2):
        sys.exit(__doc__)
    make_image(Path(args[0]), parse_size(args[1] if len(args) == 2 else "4G"), src)


if __name__ == "__main__":
    main()
