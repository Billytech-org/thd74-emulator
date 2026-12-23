#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Turn YOUR OWN Kenwood TH-D74 V1.11 firmware updater into a flash image for the emulator.

    tools/thd74_import.py [options] UPDATER.exe        import (stock, or a FrankenVerter-patched updater)
    tools/thd74_import.py --list                       the images imported so far
    tools/thd74_import.py --first-boot NAME            (re)run the first boot of an imported image

Nothing from Kenwood is in this repository. This tool reads the updater you downloaded yourself, decodes the
firmware it carries, and writes the result only into your data folder (default: $THD74_DATA, else
%LOCALAPPDATA%\\thd74-emulator on Windows, ${XDG_DATA_HOME:-~/.local/share}/thd74-emulator elsewhere):

    images/<name>/assembled.bin   32 MiB NOR image as the updater writes it (no settings store yet)
    images/<name>/ready.bin       the same after its first boot (settings store initialised, model type 4);
                                  this is the image the front panel runs ("Fresh copy" goes back to it)
    images/<name>/image.json      label, mode, the updater's sha256, segment list, first-boot result

Modes (picked from the file, override the name/label with --name/--label):

* stock   the unmodified V1.11 updater, recognised by its sha256 (below). Anything else that is not a patched
          V1.11 updater is refused, and a later version is named as such.
* frank   an updater patched by FrankenVerter (its web wizard or its own build, tools/mkupdaters.sh). It must
          decode, have exactly the stock segment list and pass the updater's own check formulas, and differ
          from stock only inside FrankenVerter's patch windows (see check_patched). The stock image must be
          imported first (it is the reference). --name custom --label "..." keeps a self-built one apart;
          --manifest PATCH.json (FrankenVerter's ARM patch manifest) narrows the FIRMWARE check to that
          manifest's exact windows.

The updater format (our own description; the same one FrankenVerter's tools use):

* The firmware is a resource of whitespace-separated text lines that follows the ASCII marker
  "TH-D74 Firmware Updater", one byte, and a 32-bit little-endian length.
* Every line is obfuscated with one running key for the whole stream: c = d = 39 at the start; byte k of a line
  (k = 1, 2, ...) is stored as two hex digits of ((plain + c) & 0xFF) ^ (0xFF if k is odd), then c += d. The
  first character of a line is not data ('$' for a text line, a padding digit otherwise).
* Text lines: '#KEY=VALUE' global (#FC = final check value, #FV = version); '$ST' starts a segment, whose
  '$KEY=VALUE' fields (up to '$ED') are SA (CPU address, flash at 0x60000000), DL / CL / EL (sizes), ET
  (segment id), CB / CA (checks). The other lines that follow, up to the next '$ST', are the segment's Intel
  HEX records (type 0 data, type 4 sets the 64 KiB block, type 1 end), offsets relative to SA.
* CA = 16-bit little-endian word sum of the segment padded with 0xFF to CL (to 64 KiB for the two short final
  writes). CB = CA, except for FIRMWARE, whose CB includes the 32 bytes the updater writes last at flash
  0x200040. #FC = CB(FIRMWARE) + CA(IMAGE DATA) + CA(DSP), written little-endian at flash 0x200062.
* Flash below 0x200000 (boot program, settings) is never written by an updater; the emulator does not need the
  boot program (the machine loads the application itself), so it stays erased.

The two short final writes (the 32 bytes at 0x200040 and the check bytes at 0x200062) are decoded from your
updater like every other segment; nothing is built in.
"""
import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

# ---------------------------------------------------------------------------------------------- known facts
STOCK_SHA256 = "e49daee8e34b1fa59470c59a41b3c9e64cd043810f96b36f0992e725322e6582"   # TH-D74_V111_e.exe
SUPPORTED = "V1.11"
MARK = b"TH-D74 Firmware Updater"
FLASH_BASE = 0x60000000
FLASH_SIZE = 32 << 20
UPDATE_FIRST = 0x200000            # lowest flash offset an update writes

FW, IMG, DSP, DATA, FONT, CHK, BANNER = (0x60200000, 0x60600000, 0x60E00000, 0x61000000, 0x61500000,
                                         0x60200062, 0x60200040)
# (SA, ET, DL, CL, EL) of every segment of the V1.11 updater, in stream order
LAYOUT = [(FW, 6, 0x280000, 0x280000, 0x280000), (IMG, 1, 0x58000, 0x60000, 0x60000),
          (DSP, 3, 0x100000, 0x100000, 0x100000), (DATA, 5, 0x200000, 0x200000, 0x200000),
          (FONT, 2, 0xB8000, 0xC0000, 0xC0000), (CHK, 0, 2, 0, 0), (BANNER, 0, 0x20, 0, 0)]
NAMES = {FW: "FIRMWARE (ARM program)", IMG: "IMAGE DATA (pictures)", DSP: "DSP program", DATA: "DATA",
         FONT: "FONT DATA", CHK: "check bytes", BANNER: "final banner"}
# sha256 of the image the stock V1.11 updater assembles to (a hash, not Kenwood data): checks the decoder, and the
# stock reference a patched updater is compared with
STOCK_ASSEMBLED = "4b408da9eba6b40a376ae407604d8706fe054d39527945758d90185070115e45"

# FrankenVerter's patch windows (FrankenVerter tools/fvseg.py, tools/armpatch.py, tools/fvupdater.py)
DSP_PIECES = [(0x00000, 0x40000, 0x11800000), (0x40000, 0x20000, 0x80000000), (0x60000, 0xA0000, 0xC2000000)]
DSP_STUBS = [(0x118077E0, 0x20), (0x8000BE80, 0x20), (0x1181FB60, 0x20), (0x11815120, 0x20), (0x1181FC60, 0x20),
             (0x8000D0FC, 4), (0x8000D108, 4), (0x8000D180, 4), (0x8000D27C, 4)]
DSP_MODULE = (0xC2025AA0, 0xC209FFE0)       # unused DDR tail: zeros in stock, the Frank Mode module goes here
FW_DDR = 0xC0000000                         # FIRMWARE offset X runs at 0xC0000000 + X
FW_HEADER = 0x100                           # never patched
FW_CODE_SPACE = (0xC016E000, 0xC016E000 + 0x112000)   # erased tail of FIRMWARE: patch code, only onto 0xFF
FW_SITE_MAX = 8                             # a hook site outside the code space: a branch or a word
FW_SITES_MAX = 256
IMG_SPLASH = 592                            # the power-on picture, the one picture a patch may replace
PNG_SIG = b"\x89PNG\r\n\x1a\n"

STORE_SECTORS = range(0xA0000, 0x160000, 0x20000)   # settings store: NOR sectors 5-10
MODEL_TYPE = 4                                       # what the machine's strap byte selects (TH-D74A)


class Refused(Exception):
    pass


def refuse(msg):
    raise Refused(msg)


# ----------------------------------------------------------------------------------------------- data folder
def data_dir():
    if os.environ.get("THD74_DATA"):
        return Path(os.environ["THD74_DATA"])
    if os.name == "nt":
        return Path(os.environ.get("LOCALAPPDATA", Path.home() / "AppData/Local")) / "thd74-emulator"
    return Path(os.environ.get("XDG_DATA_HOME") or Path.home() / ".local/share") / "thd74-emulator"


def list_images(base=None):
    """[(name, label, ready image path)] for every image whose first boot is done; stock first, then frank."""
    base = Path(base) if base else data_dir()
    out = []
    for meta in sorted((base / "images").glob("*/image.json")):
        try:
            m = json.loads(meta.read_text())
        except (OSError, ValueError):
            continue
        ready = meta.parent / "ready.bin"
        if m.get("first_boot", {}).get("ok") and ready.is_file():
            out.append((meta.parent.name, m.get("label") or meta.parent.name, str(ready)))
    order = {"stock": 0, "frank": 1}
    return sorted(out, key=lambda x: (order.get(x[0], 2), x[0]))


# -------------------------------------------------------------------------------------------------- decoder
def find_resource(exe):
    i = exe.find(MARK)
    if i < 0:
        refuse("this is not a TH-D74 firmware updater (no firmware resource in it)")
    off = i + len(MARK) + 1
    if off + 4 > len(exe):
        refuse("the firmware resource is cut short")
    n, = struct.unpack_from("<I", exe, off)
    if off + 4 + n > len(exe):
        refuse("the firmware resource is cut short")
    return exe[off + 4:off + 4 + n]


def decode_lines(res):
    """[(first character, plain bytes)] of every line, with the one running key."""
    c = d = 39
    out = []
    for tok in res.split():
        t = tok.decode("ascii", "replace")
        if len(t) % 2 != 1:
            refuse("a firmware line has an odd number of hex digits")
        p = bytearray()
        for k in range(1, len(t) // 2 + 1):
            try:
                v = int(t[2 * k - 1:2 * k + 1], 16)
            except ValueError:
                refuse("a firmware line is not hexadecimal")
            p.append(((v ^ (0xFF if k & 1 else 0)) - c) & 0xFF)
            c = (c + d) & 0xFF
        out.append((t[0], bytes(p)))
    return out


def sum16(data, size):
    b = bytes(data[:size]) + b"\xff" * max(0, size - len(data))
    return sum(struct.unpack(f"<{size // 2}H", b)) & 0xFFFF


class Updater:
    """A decoded updater: global fields, and per segment its fields and flat bytes."""

    def __init__(self, exe):
        self.sha256 = hashlib.sha256(exe).hexdigest()
        self.glob, self.segs = {}, []
        cur = None
        for first, p in decode_lines(find_resource(exe)):
            if first == "$":
                s = p.decode("latin-1")
                if s.startswith("#") and "=" in s:
                    k, v = s[1:].split("=", 1)
                    self.glob.setdefault(k, v)
                elif s == "$ST":
                    cur = {"hdr": {}, "recs": []}
                    self.segs.append(cur)
                elif s.startswith("$") and "=" in s and cur is not None:
                    k, v = s[1:].split("=", 1)
                    cur["hdr"][k] = v
            elif cur is not None and p:
                cur["recs"].append(p)
        if not self.segs:
            refuse("the updater carries no firmware segments")
        self.by_sa = {}
        for s in self.segs:
            try:
                s["sa"] = int(s["hdr"]["SA"], 16)
                for k in ("DL", "CL", "EL", "CB", "CA"):
                    s[k] = int(s["hdr"].get(k, "0"), 16)
                s["ET"] = int(s["hdr"].get("ET", "-1"))
            except (KeyError, ValueError):
                refuse("a segment header is malformed")
            if s["sa"] in self.by_sa:
                refuse(f"two segments at 0x{s['sa']:08X}")
            self.by_sa[s["sa"]] = s
            s["data"], s["bad_sums"] = self._flat(s)

    @staticmethod
    def _flat(seg):
        span = max(seg["DL"], seg["CL"], seg["EL"])
        data = bytearray(b"\xff" * span)
        block, bad = 0, 0
        for p in seg["recs"]:
            if len(p) < 5 or len(p) != p[0] + 5:
                refuse(f"a record of segment 0x{seg['sa']:08X} has the wrong length")
            n, a, typ = p[0], p[1] << 8 | p[2], p[3]
            if sum(p) & 0xFF:
                bad += 1
            if typ == 4:
                block = p[4] << 8 | p[5]
            elif typ == 0:
                o = block * 0x10000 + a
                if o + n > span:
                    refuse(f"a record of segment 0x{seg['sa']:08X} lies outside its size")
                data[o:o + n] = p[4:4 + n]
            elif typ != 1:
                refuse(f"segment 0x{seg['sa']:08X} has a record of unknown type {typ}")
        return bytes(data), bad

    def version(self):
        return self.glob.get("FV", "").strip('" ')

    def check(self):
        """Structure and check formulas; true for the stock file and for any correctly patched one."""
        got = [(s["sa"], s["ET"], s["DL"], s["CL"], s["EL"]) for s in self.segs]
        if got != LAYOUT:
            refuse("the segment list is not the TH-D74 V1.11 one (another version, or a damaged file)")
        for s in self.segs:
            if s["sa"] - FLASH_BASE < UPDATE_FIRST:
                refuse(f"a segment writes below flash 0x{UPDATE_FIRST:X}")
            if s["bad_sums"] and s["sa"] not in (CHK, BANNER):
                refuse(f"segment 0x{s['sa']:08X} has {s['bad_sums']} record checksum errors")
        g = self.by_sa
        fw = g[FW]["data"]
        if any(b != 0xFF for b in fw[0x40:0x60] + fw[0x62:0x64]):
            refuse("FIRMWARE carries bytes where the final writes go")
        for sa in (IMG, DSP, DATA, FONT):
            s = g[sa]
            if sum16(s["data"], s["CL"]) != s["CA"] or s["CA"] != s["CB"]:
                refuse(f"{NAMES[sa]}: its check value is not its word sum")
        banner = g[BANNER]["data"][:0x20]
        full = bytearray(fw)
        full[0x40:0x60] = banner
        if sum16(fw, 0x280000) != g[FW]["CA"] or sum16(full, 0x280000) != g[FW]["CB"]:
            refuse("FIRMWARE: its check values are not its word sums")
        try:
            fc = int(self.glob["FC"], 16)
        except (KeyError, ValueError):
            refuse("no final check value (#FC)")
        if (g[FW]["CB"] + g[IMG]["CA"] + g[DSP]["CA"]) & 0xFFFF != fc:
            refuse("the final check value is not CB(FIRMWARE) + CA(IMAGE DATA) + CA(DSP)")
        if g[CHK]["data"][:2] != struct.pack("<H", fc):
            refuse("the check-byte segment does not carry the final check value")
        for sa in (CHK, BANNER):
            s = g[sa]
            if sum16(s["data"], 0x10000) != s["CA"]:
                refuse(f"{NAMES[sa]}: its check value is not its word sum")

    def assemble(self):
        flash = bytearray(b"\xff" * FLASH_SIZE)
        for s in self.segs:                  # stream order: the two final writes land on FIRMWARE's 0xFF bytes
            off = s["sa"] - FLASH_BASE
            d = s["data"]
            if off + len(d) > FLASH_SIZE:
                refuse(f"segment 0x{s['sa']:08X} does not fit the flash")
            if s["sa"] in (CHK, BANNER) and any(b != 0xFF for b in flash[off:off + len(d)]):
                refuse(f"{NAMES[s['sa']]} would overwrite written flash")
            flash[off:off + len(d)] = d
        return bytes(flash)


# ------------------------------------------------------------------------------------- patched updaters
def runs(a, b):
    out, i, n = [], 0, min(len(a), len(b))
    while i < n:
        if a[i] != b[i]:
            j = i
            while j < n and a[j] != b[j]:
                j += 1
            out.append((i, j - i))
            i = j
        else:
            i += 1
    return out


def dsp_cpu(off):
    for poff, size, base in DSP_PIECES:
        if poff <= off < poff + size:
            return base + off - poff, poff + size
    return None, None


def check_dsp(stock, new):
    n = 0
    for off, ln in runs(stock, new):
        addr, piece_end = dsp_cpu(off)
        if addr is None or off + ln > piece_end:
            refuse(f"DSP program changed at segment offset 0x{off:05X}, outside the pieces the radio loads")
        stub = any(a <= addr and addr + ln <= a + k for a, k in DSP_STUBS)
        if not stub and not (DSP_MODULE[0] <= addr and addr + ln <= DSP_MODULE[1]):
            refuse(f"DSP program changed at 0x{addr:08X}+0x{ln:X}: neither a FrankenVerter stub nor its module "
                   f"window 0x{DSP_MODULE[0]:08X}-0x{DSP_MODULE[1]:08X}")
        if not stub and any(stock[off:off + ln]):
            refuse(f"DSP program changed at 0x{addr:08X}: the module window was not empty there")
        n += ln
    return n


def manifest_windows(path):
    """Site spans and code-space windows of a FrankenVerter ARM patch manifest (addresses only)."""
    try:
        m = json.loads(Path(path).read_text())
        wins = [(int(s["addr"], 0) if isinstance(s["addr"], str) else s["addr"], len(bytes.fromhex(s["stock"])))
                for s in m.get("sites", [])]
        code = [(int(a, 0) if isinstance(a, str) else a, int(n, 0) if isinstance(n, str) else n)
                for a, n in m.get("code_space", [])]
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as e:
        refuse(f"cannot read the manifest {path}: {e}")
    return wins, code


def check_fw(stock, new, manifest=None):
    if manifest is None:
        sites, code = [], [(FW_CODE_SPACE[0], FW_CODE_SPACE[1] - FW_CODE_SPACE[0])]
    else:
        sites, code = manifest_windows(manifest)
    code_r = [(a - FW_DDR, a - FW_DDR + n) for a, n in code]
    site_r = [(a - FW_DDR, a - FW_DDR + n) for a, n in sites]
    nsites = nbytes = 0
    for off, ln in runs(stock, new):
        addr = FW_DDR + off
        if off < FW_HEADER:
            refuse(f"FIRMWARE changed at 0x{addr:08X}, inside its header")
        if any(a <= off and off + ln <= b for a, b in code_r):
            if any(x != 0xFF for x in stock[off:off + ln]):
                refuse(f"FIRMWARE changed at 0x{addr:08X} in the code space, over bytes that were not erased")
        elif manifest is not None:
            if not any(a <= off and off + ln <= b for a, b in site_r):
                refuse(f"FIRMWARE changed at 0x{addr:08X}+0x{ln:X}, outside the manifest's sites and code space")
            nsites += 1
        else:
            if ln > FW_SITE_MAX:
                refuse(f"FIRMWARE changed at 0x{addr:08X}: {ln} bytes in a row outside the code space "
                       f"0x{FW_CODE_SPACE[0]:08X}-0x{FW_CODE_SPACE[1]:08X} (a hook site is at most {FW_SITE_MAX})")
            nsites += 1
        nbytes += ln
    if nsites > FW_SITES_MAX:
        refuse(f"FIRMWARE changed at {nsites} places outside the code space (more than {FW_SITES_MAX})")
    return nsites, nbytes


def check_img(stock, new):
    if new == stock:
        return 0
    t = 0x30 + 4 * IMG_SPLASH
    lo, hi = struct.unpack_from("<II", stock, t)
    if not (0x30 < lo < hi <= len(stock)):
        refuse("the stock picture table does not have the power-on picture where expected")
    d = runs(stock, new)
    if d[0][0] < lo or d[-1][0] + d[-1][1] > hi:
        refuse(f"IMAGE DATA changed outside picture {IMG_SPLASH} (the power-on picture)")
    if new[lo:lo + 8] != PNG_SIG:
        refuse(f"the new picture {IMG_SPLASH} is not a PNG")
    if new[lo + 16:lo + 24] != stock[lo + 16:lo + 24]:
        refuse(f"the new picture {IMG_SPLASH} does not have the stock width and height")
    return sum(n for _, n in d)


def segments_of(flash):
    """{segment address: bytes} of an assembled image, cut as the V1.11 updater lays it out."""
    out = {}
    for sa, _, dl, cl, el in LAYOUT:
        off = sa - FLASH_BASE
        out[sa] = bytearray(flash[off:off + max(dl, cl, el)])
    out[FW][0x40:0x60] = b"\xff" * 0x20         # FIRMWARE as the updater carries it: final writes still erased
    out[FW][0x62:0x64] = b"\xff" * 2
    return {sa: bytes(v) for sa, v in out.items()}


def check_patched(s, n, manifest=None):
    """s, n: {segment address: bytes} of the stock and the patched image. Returns a summary; refuses anything
    outside FrankenVerter's windows."""
    for sa in (DATA, FONT, BANNER):
        if s[sa] != n[sa]:
            refuse(f"{NAMES[sa]} differs from stock: FrankenVerter never changes it")
    out = {"dsp_bytes": check_dsp(s[DSP], n[DSP])}
    out["fw_sites"], out["fw_bytes"] = check_fw(s[FW], n[FW], manifest)
    out["img_bytes"] = check_img(s[IMG], n[IMG])
    if not any(out.values()):
        refuse("this updater is identical in content to stock; import it as stock")
    return out


# -------------------------------------------------------------------------------------------- first boot
def store_state(flash):
    """(model type byte, sectors in use) of the settings store, or (None, n) if it has no chunk 0."""
    used, hits = 0, []
    for sec in STORE_SECTORS:
        if flash[sec] & 0x80 and flash[sec + 1] == 0x3F:
            used += 1
            if flash[sec] & 0x7F == 0:
                for k in range((0x400 - 8) // 2):
                    if flash[sec + 8 + 2 * k] == 0x3F and flash[sec + 9 + 2 * k] == 0:
                        hits.append(flash[sec + 0x400 + k * 0x100])
    return (hits[0] if len(hits) == 1 else None), used


def find_qemu(given=None):
    for q in (given, os.environ.get("THD74_QEMU"), ROOT / "qemu-machine/qemu-src/build/qemu-system-arm",
              ROOT / "qemu-machine/qemu-src/build/qemu-system-arm.exe", ROOT / "qemu/qemu-system-arm.exe"):
        if q and Path(q).is_file():
            return str(q)
    return None


def first_boot(src, dst, qemu, timeout=300, settle=15, min_secs=30, log=print):
    """Boot a copy of src headless until its settings store holds model type 4 and has not changed for
    `settle` seconds (at least min_secs in all), then quit QEMU and save it as dst. Only the QEMU process started
    here is ever stopped (by its own handle)."""
    work = dst.with_name(dst.name + ".boot")
    shutil.copyfile(src, work)
    cmd = [qemu, "-M", "thd74", "-drive", f"if=pflash,format=raw,file={work}", "-display", "none",
           "-serial", "null", "-monitor", "stdio", "-no-reboot"]
    # CREATE_NO_WINDOW: no console window when run from the Windows panel (pythonw)
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                         creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    t0 = time.monotonic()
    last, since, result = None, t0, {"ok": False}
    try:
        while True:
            time.sleep(2)
            now = time.monotonic()
            if p.poll() is not None:
                result["exit"] = p.returncode
                break
            d = work.read_bytes()
            h = hashlib.sha256(d[0xA0000:0x160000]).digest()
            if h != last:
                last, since = h, now
            typ, used = store_state(d)
            if typ == MODEL_TYPE and now - since >= settle and now - t0 >= min_secs:
                break
            if now - t0 > timeout:
                result["error"] = f"timed out after {timeout} s (model type {typ}, {used} store sectors)"
                break
    finally:
        if p.poll() is None:
            try:
                p.stdin.write(b"quit\n")
                p.stdin.flush()
                p.wait(15)
            except (OSError, subprocess.TimeoutExpired):
                p.kill()
                p.wait()
    d = work.read_bytes()
    typ, used = store_state(d)
    result.update(secs=round(time.monotonic() - t0), model_type=typ, store_sectors=used)
    if "error" not in result and typ != MODEL_TYPE:
        result["error"] = f"the settings store has model type {typ}, expected {MODEL_TYPE}"
    if "error" in result:
        work.unlink()
        return result
    os.replace(work, dst)
    result.update(ok=True, sha256=hashlib.sha256(d).hexdigest())
    log(f"first boot: settings store written (model type {typ}, {used} sectors) in {result['secs']} s")
    return result


# --------------------------------------------------------------------------------------------------- main
def write_atomic(path, data):
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_bytes(data)
    os.replace(tmp, path)


def import_updater(a, log=print):
    exe_path = Path(a.updater)
    try:
        exe = exe_path.read_bytes()
    except OSError as e:
        refuse(f"cannot read {exe_path}: {e}")
    base = Path(a.data) if a.data else data_dir()
    u = Updater(exe)
    ver = u.version()
    if not ver.startswith(SUPPORTED):
        refuse(f"this is the updater for firmware {ver or '(unknown version)'}; only {SUPPORTED} is supported. "
               f"Download the {SUPPORTED} updater (TH-D74_V111_e.exe) from Kenwood.")
    u.check()
    flash = u.assemble()
    if u.sha256 == STOCK_SHA256:
        mode, name, label, summary = "stock", "stock", f"Stock firmware ({SUPPORTED})", {}
        if STOCK_ASSEMBLED and hashlib.sha256(flash).hexdigest() != STOCK_ASSEMBLED:
            refuse("internal error: the stock updater decoded to an unexpected image")
    else:
        if a.stock:
            sx = Path(a.stock).read_bytes()
            if hashlib.sha256(sx).hexdigest() != STOCK_SHA256:
                refuse(f"--stock {a.stock} is not the stock V1.11 updater")
            ref = Updater(sx).assemble()
        else:
            p = base / "images/stock/assembled.bin"
            ref = p.read_bytes() if p.is_file() else b""
            if hashlib.sha256(ref).hexdigest() != STOCK_ASSEMBLED:
                refuse("this is not the stock V1.11 updater (sha256 differs). If it is a FrankenVerter-patched one, "
                       "import the stock updater first (it is the reference), or pass --stock STOCK.exe")
        summary = check_patched(segments_of(ref), segments_of(flash), a.manifest)
        mode = "frank" if a.name in (None, "frank") else "custom"
        name = a.name or "frank"
        label = "Frank Mode" if mode == "frank" else f"Custom build ({name})"
        log(f"patched updater accepted: DSP {summary['dsp_bytes']} bytes, FIRMWARE {summary['fw_sites']} sites / "
            f"{summary['fw_bytes']} bytes, IMAGE DATA {summary['img_bytes']} bytes, all inside FrankenVerter's "
            f"windows{' (manifest)' if a.manifest else ''}")
    name = a.name or name
    label = a.label or label
    if not name.replace("-", "").replace("_", "").isalnum():
        refuse("--name: letters, digits, - and _ only")
    d = base / "images" / name
    d.mkdir(parents=True, exist_ok=True)
    for f in ("ready.bin", "image.json"):
        (d / f).unlink(missing_ok=True)
    write_atomic(d / "assembled.bin", flash)
    meta = {"name": name, "label": label, "mode": mode, "version": ver,
            "updater": {"file": exe_path.name, "sha256": u.sha256},
            "segments": [{"addr": f"0x{s['sa']:08X}", "what": NAMES[s["sa"]], "bytes": len(s["data"]),
                          "sha256": hashlib.sha256(s["data"]).hexdigest()} for s in u.segs],
            "assembled_sha256": hashlib.sha256(flash).hexdigest(), "patch": summary, "first_boot": {"ok": False}}
    log(f"{name}: decoded {len(u.segs)} segments of {exe_path.name} ({ver}), wrote {d / 'assembled.bin'}")
    write_atomic(d / "image.json", (json.dumps(meta, indent=1) + "\n").encode())
    if a.no_boot:
        log("first boot skipped (--no-boot); run: tools/thd74_import.py --first-boot " + name)
        return d
    run_first_boot(d, a, log)
    return d


def run_first_boot(d, a, log=print):
    meta = json.loads((d / "image.json").read_text())
    qemu = find_qemu(a.qemu)
    if not qemu:
        log("first boot not run: no qemu-system-arm with the thd74 machine (build it: qemu-machine/setup.sh, or "
            "set THD74_QEMU); then run: tools/thd74_import.py --first-boot " + d.name)
        return False
    log(f"first boot of {d.name} (headless, up to {a.timeout} s) ...")
    r = first_boot(d / "assembled.bin", d / "ready.bin", qemu, timeout=a.timeout, log=log)
    meta["first_boot"] = r
    write_atomic(d / "image.json", (json.dumps(meta, indent=1) + "\n").encode())
    if not r["ok"]:
        refuse(f"first boot failed: {r.get('error')}")
    log(f"ready: {d / 'ready.bin'} ({meta['label']}). A front panel that ran an earlier {d.name} image keeps its "
        f"working copy until you press Fresh copy.")
    return True


def parser():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("updater", nargs="?", help="your own TH-D74 V1.11 updater .exe (stock or FrankenVerter-patched)")
    ap.add_argument("--data", help="data folder (default: $THD74_DATA or the platform default)")
    ap.add_argument("--name", help="image name (default: stock / frank)")
    ap.add_argument("--label", help="label shown in the front panel")
    ap.add_argument("--stock", help="the stock V1.11 updater, as the reference for a patched one (default: the "
                                    "one imported as stock)")
    ap.add_argument("--manifest", help="FrankenVerter ARM patch manifest (patch.json): check FIRMWARE changes "
                                       "against its exact sites and code space")
    ap.add_argument("--qemu", help="qemu-system-arm with the thd74 machine (default: $THD74_QEMU or the build)")
    ap.add_argument("--no-boot", action="store_true", help="assemble only, do not run the first boot")
    ap.add_argument("--first-boot", metavar="NAME", help="run the first boot of an imported image again")
    ap.add_argument("--timeout", type=int, default=300, help="first-boot limit in seconds (default 300)")
    ap.add_argument("--list", action="store_true", help="list the ready images")
    return ap


def main_args(argv):
    """The options for import_updater(), as the command line would give them (the front panel's import page)."""
    return parser().parse_args(argv)


def main(argv=None):
    ap = parser()
    a = ap.parse_args(argv)
    try:
        if a.list:
            for n, label, path in list_images(a.data):
                print(f"{n:10} {label:32} {path}")
            return 0
        if a.first_boot:
            d = (Path(a.data) if a.data else data_dir()) / "images" / a.first_boot
            if not (d / "image.json").is_file():
                refuse(f"no imported image {a.first_boot!r} in {d.parent}")
            run_first_boot(d, a)
            return 0
        if not a.updater:
            ap.error("give the updater .exe (or --list / --first-boot NAME)")
        import_updater(a)
        return 0
    except Refused as e:
        print(f"thd74_import: REFUSED: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
