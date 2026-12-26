#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Turn YOUR OWN Kenwood TH-D74 V1.11 firmware updater into a flash image for the emulator.

    tools/thd74_import.py [options] UPDATER.exe        import (stock, or a FrankenVerter-patched updater)
    tools/thd74_import.py --list                       the images imported so far
    tools/thd74_import.py --first-boot NAME            (re)run the first boot of an imported image
    tools/thd74_import.py --delete NAME                delete an imported image

Nothing from Kenwood is in this repository. This tool reads the updater you downloaded yourself, decodes the
firmware it carries, and writes the result only into your data folder (default: $THD74_DATA, else
%LOCALAPPDATA%\\thd74-emulator on Windows, ${XDG_DATA_HOME:-~/.local/share}/thd74-emulator elsewhere):

    images/<name>/assembled.bin   32 MiB NOR image as the updater writes it (no settings store yet)
    images/<name>/ready.bin       the same after its first boot (settings store initialised, model type 4);
                                  this is the image the front panel runs ("Fresh copy" goes back to it)
    images/<name>/image.json      label, mode, the updater's sha256, segment list, first-boot result

Any V1.11 updater imports directly, in any order (no stock import needed first). Every file must decode as a
TH-D74 V1.11 updater with exactly the V1.11 segment list and pass the updater's own check values (record
sums, CA/CB word sums, #FC and the check bytes); anything else is refused with the reason, and a later version
is named as such. It is then classified (the image name is "stock", else the updater's file name; override
with --name/--label):

* stock   the unmodified V1.11 updater, recognised by its sha256 (below), or a file whose every segment has
          the stock hash.
* frank   patched by FrankenVerter (its web wizard, tools/mkupdaters.sh, or your own build of it): DATA, FONT
          DATA and the final banner have the stock hash, and FIRMWARE, DSP and IMAGE DATA differ from stock
          only inside FrankenVerter's patch windows. Without stock bytes this is checked against the hashes in
          STOCK_REF (below: hashes of the stock segments, not their bytes): FIRMWARE's header by hash, its code
          area by 4 KiB block hashes (at most FW_SITES_MAX changed blocks; the code space at its end is erased
          in stock, so anything may be written there), DSP and IMAGE DATA by hashes taken with FrankenVerter's
          windows masked out (the DSP stubs and module window; the power-on picture, which must stay a PNG of
          the stock size). If a stock image is imported too (or --stock is given), the exact byte-for-byte
          window check (check_patched) runs as well. --manifest PATCH.json (FrankenVerter's ARM patch
          manifest) narrows the FIRMWARE check to that manifest's exact windows (needs the stock reference;
          a file outside them is refused).
* custom  any other structurally valid V1.11 updater (changes outside FrankenVerter's windows): imported
          and labelled as an unknown modification, with what differs listed in image.json.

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
import re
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

# TH-D75 V1.03 (the same container, check formulas and settings store; segment 0x61600000 VOICE DATA instead of
# DATA). use_d75() switches the module to it; an updater says which radio it is for by its firmware marker.
VOICE = 0x61600000
NAMES[VOICE] = "VOICE DATA"
RADIO, MACHINE, MODEL = "d74", "thd74", "TH-D74"
D75_MARK = b"TH-D75 Firmware Updater"
D75 = {"SUPPORTED": "V1.03", "MARK": D75_MARK, "STOCK_SHA256": None,
       "STOCK_ASSEMBLED": "18ab160a927c17da88fb6744c0640d2b5dec02c8ab5433f546ca739da296db19",   # E and J updaters alike
       "LAYOUT": [(FW, 6, 0x280000, 0x280000, 0x280000), (IMG, 1, 0x58000, 0x60000, 0x60000),
                  (DSP, 3, 0x100000, 0x100000, 0x100000), (VOICE, 22, 0xA00000, 0xA00000, 0xA00000),
                  (FONT, 2, 0xB8000, 0xC0000, 0xC0000), (CHK, 0, 2, 0, 0), (BANNER, 0, 0x20, 0, 0)]}
# hashes of the stock V1.03 segments (web/tests/importer_ref.mjs; the same in web/importer/thd7x_import.js)
D75_REF = {"seg": {VOICE: "861082d1cfd24ac048b1c576d7421da06c8c6df55feaa48959d7fa7bc05928a9",
                   FONT: "9c77c21333b8f69b4aa934734faaa56728bf0c6df4e226806e3cbeabd770e072"},
           "banner_voice": "a187e0549c00e41ab0e9608f5486e60e0eb8763292bc5ab00a2b995e5317870b",
           "fw_header": "93fc24233f2a1dea50edcf55ce196dd7b00f44164eb59f16cdfc0ad2df99bae2"}


def use_d75():
    """Switch this module to the TH-D75 V1.03 updater (call before decoding a D75 updater)."""
    global RADIO, MACHINE, MODEL, SUPPORTED, MARK, STOCK_SHA256, STOCK_ASSEMBLED, LAYOUT, LABELS, KIND
    RADIO, MACHINE, MODEL = "d75", "thd75", "TH-D75"
    SUPPORTED, MARK, STOCK_SHA256 = D75["SUPPORTED"], D75["MARK"], D75["STOCK_SHA256"]
    STOCK_ASSEMBLED, LAYOUT = D75["STOCK_ASSEMBLED"], D75["LAYOUT"]
    LABELS = {"stock": f"Stock firmware ({SUPPORTED})", "frank": "Frank Mode", "custom": f"Modified {SUPPORTED}"}
    KIND = {"stock": f"the stock Kenwood {SUPPORTED} updater", "frank": f"a FrankenVerter-patched {SUPPORTED} updater",
            "custom": f"a modified {SUPPORTED} updater (not stock, and not only FrankenVerter's changes)"}


def classify_d75(flash):
    """(mode, summary) of a valid D75 V1.03 image. FrankenVerter's D75 windows are not pinned down here: "frank" when
    VOICE DATA, FONT DATA, the banner and the FIRMWARE header are stock (only FIRMWARE code, DSP, IMAGE DATA differ)."""
    if hashlib.sha256(flash).hexdigest() == STOCK_ASSEMBLED:
        return "stock", {}
    n = segments_of(flash)
    probs = [f"{NAMES[sa]} differs from stock (FrankenVerter never changes it)"
             for sa in (VOICE, FONT) if _h(n[sa]) != D75_REF["seg"][sa]]
    if _h(n[BANNER] + n[VOICE]) != D75_REF["banner_voice"] and _h(n[VOICE]) == D75_REF["seg"][VOICE]:
        probs.append(f"{NAMES[BANNER]} differs from stock")
    if _h(n[FW][:FW_HEADER]) != D75_REF["fw_header"]:
        probs.append("FIRMWARE: its header differs from stock")
    return ("custom" if probs else "frank"), {"outside_windows": probs}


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
    """[(name, label, ready image path)] for every image whose first boot is done; stock first, then Frank Mode
    ones, then the rest."""
    base = Path(base) if base else data_dir()
    out, order = [], {"stock": 0, "frank": 1}
    for meta in sorted((base / "images").glob("*/image.json")):
        try:
            m = json.loads(meta.read_text())
        except (OSError, ValueError):
            continue
        ready = meta.parent / "ready.bin"
        if m.get("first_boot", {}).get("ok") and ready.is_file():
            n = meta.parent.name
            out.append((order.get(m.get("mode", n), 2), n.lower(), n, m.get("label") or n, str(ready)))
    return [x[2:] for x in sorted(out)]


def delete_image(name, base=None):
    """Delete the imported image NAME (its folder in images/). Returns the folder it was in."""
    base = Path(base) if base else data_dir()
    if not valid_name(name):
        refuse(f"no imported image {name!r}")
    d = base / "images" / name
    if not (d / "image.json").is_file() and not (d / "assembled.bin").is_file():
        refuse(f"no imported image {name!r} in {d.parent}")
    shutil.rmtree(d)
    return d


def valid_name(name):
    return bool(name) and len(name) <= 64 and name.replace("-", "").replace("_", "").isalnum() and name.isascii()


def name_from_file(filename, mode):
    """The image name for a patched updater: its file name (letters, digits, - and _), never "stock"."""
    stem = re.sub(r"[^A-Za-z0-9_-]+", "-", Path(filename or "").stem).strip("-_")[:48] or mode
    return stem + "-patched" if stem.lower() == "stock" else stem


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


def decode_lines(res, progress=None):
    """[(first character, plain bytes)] of every line, with the one running key. progress(fraction) is called
    every few thousand lines."""
    c = d = 39
    out = []
    toks = res.split()
    for i, tok in enumerate(toks):
        if progress and not i % 4096:
            progress(i / len(toks))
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

    def __init__(self, exe, progress=None):
        self.sha256 = hashlib.sha256(exe).hexdigest()
        self.glob, self.segs = {}, []
        cur = None
        for first, p in decode_lines(find_resource(exe), progress):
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
            refuse(f"the segment list is not the {MODEL} {SUPPORTED} one (another version, or a damaged file)")
        for s in self.segs:
            if s["sa"] - FLASH_BASE < UPDATE_FIRST:
                refuse(f"a segment writes below flash 0x{UPDATE_FIRST:X}")
            if s["bad_sums"] and s["sa"] not in (CHK, BANNER):
                refuse(f"segment 0x{s['sa']:08X} has {s['bad_sums']} record checksum errors")
        g = self.by_sa
        fw = g[FW]["data"]
        if any(b != 0xFF for b in fw[0x40:0x60] + fw[0x62:0x64]):
            refuse("FIRMWARE carries bytes where the final writes go")
        for sa in [x[0] for x in LAYOUT if x[0] not in (FW, CHK, BANNER)]:       # D74: IMG, DSP, DATA, FONT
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
    """[(offset, length)] of the runs where a and b differ (equal 4 KiB blocks are skipped in C)."""
    out, i, n = [], 0, min(len(a), len(b))
    while i < n:
        if not i & 0xFFF and a[i:i + 0x1000] == b[i:i + 0x1000]:
            i += 0x1000
            continue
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


# ----------------------------------------------------------------- stock reference by hash (no stock bytes)
BLOCK = 0x1000                     # FIRMWARE code area block for the per-block hashes
BLOCK_HEX = 16                     # a block hash is the first 64 bits of its sha256
# a block with fewer than BLOCK_MIN_INFO bytes that are neither 0x00 nor 0xFF gets no hash (it could be guessed
# back from its hash); such a block is then not checked (V1.11 has none)
BLOCK_MIN_INFO = 64
FW_CODE_OFF = FW_CODE_SPACE[0] - FW_DDR


def _h(b):
    return hashlib.sha256(b).hexdigest()


def dsp_mask_ranges():
    """Segment offset ranges of FrankenVerter's DSP windows (stubs, module)."""
    out = []
    for addr, k in DSP_STUBS + [(DSP_MODULE[0], DSP_MODULE[1] - DSP_MODULE[0])]:
        for poff, size, base in DSP_PIECES:
            if base <= addr < base + size:
                out.append((poff + addr - base, poff + addr - base + k))
    return out


def masked(data, ranges):
    b = bytearray(data)
    for lo, hi in ranges:
        b[lo:hi] = b"\xff" * (hi - lo)
    return bytes(b)


def splash_range(img):
    lo, hi = struct.unpack_from("<II", img, 0x30 + 4 * IMG_SPLASH)
    return lo, hi


def fw_blocks(fw):
    return [fw[max(FW_HEADER, k * BLOCK):(k + 1) * BLOCK] for k in range(FW_CODE_OFF // BLOCK)]


def make_ref(segs):
    """The reference facts of a stock image ({segment address: bytes}, as segments_of gives it): hashes only."""
    fw, dsp, img = segs[FW], segs[DSP], segs[IMG]
    lo, hi = splash_range(img)
    blocks = []
    for b in fw_blocks(fw):
        info = sum(1 for x in b if x not in (0, 0xFF))
        blocks.append(_h(b)[:BLOCK_HEX] if info >= BLOCK_MIN_INFO else "-" * BLOCK_HEX)
    mod = dsp_mask_ranges()[-1]                 # the module window
    # the 32-byte banner is short text: hashed only together with DATA, so it cannot be guessed back
    return {"seg": {f"{sa:08X}": _h(segs[sa]) for sa in (FW, IMG, DSP, DATA, FONT)},
            "banner_data": _h(segs[BANNER] + segs[DATA]),
            "fw_header": _h(fw[:FW_HEADER]), "fw_blocks": "".join(blocks),
            "fw_code_space_erased": fw[FW_CODE_OFF:] == b"\xff" * (len(fw) - FW_CODE_OFF),
            "dsp_masked": _h(masked(dsp, dsp_mask_ranges())),
            "dsp_module_zero": dsp[mod[0]:mod[1]] == bytes(mod[1] - mod[0]),
            "img_masked": _h(masked(img, [(lo, hi)])),
            "splash_size": list(struct.unpack(">II", img[lo + 16:lo + 24]))}


# generated by: tools/thd74_import.py --make-ref TH-D74_V111_e.exe (sha256 STOCK_SHA256). Hashes of the stock
# V1.11 segments, not Kenwood data: nothing of the firmware can be rebuilt from them.
STOCK_REF = {
    "seg": {"60200000": "6f742b8e6d5fb12235bb3d17febfa065fd14edb3a5c941c92befc5f1e9375a8a",
            "60600000": "227c330acac2cf8476c105bfd292069530f7faa495f7d88408738c535535dbdf",
            "60E00000": "de1e377a2267b7ec2a0da24c275cc74a5b2ba0fdd46c884edd64e6e6c1ae0844",
            "61000000": "f89aedbc41cbee899193ea9cecab7c1e0c662aeb546c8fd1a03480e7144d2edf",
            "61500000": "a9b82e2e54887926f768512d2c8e2a0a0ace032e79927211e8b6f7d4ecceed4c"},
    "banner_data": "82d91e30d1fd43327fbac13d95c0b754525bc37eadcb02ccf96a464727c4ffb2",
    "fw_header": "b1731b01841c5d17eaaa4d482ccb18b72fc94d992e1f2ea265f5324c6464bd41",
    "fw_blocks": (
        "a92d25c478c8663ba540799e5549617f15310d8b806f230901958259d56a569b4eff2b17100f57f3dca6a87dbafe2a99"
        "2aaeb52dbdfbb447895fe39ec41297a9fa68999df029dba404fc57d4bf10e8360ab698e5deab6710e508ce5b5c8f0050"
        "ec2379c2416107872373cc9be18f4c1fd24e0c82fe57b97ab5e3aa5d3e5e33212460094e612f87f7618d0844654014c3"
        "d475a2aac933fa416ebf367aee9bfffd84db4cc9a3f66449cf55fecca1a78b5c12b2776e2e4d5c68c81183d81491af8d"
        "c831431c0a567be53d247f8041f000035926d5ad9786445b559f81d453cccbd1292c91b232e6e37634c71a17988483a7"
        "90f9016728d17fe0a9ccc3ba1c95d0bc561498154d249abe866f8aa4e0c2adab98eceeeea2bca366360f114eb128d979"
        "848e0513ecb09a27cf26632705fd937c76ab7ee822b9dce0b9988e5d1262c02a595afad3070443f2b4012143e0f05984"
        "a380f560356cb4540b553d85c01793e4aae56ca8a10d5d9b4b8c9d41102cd56de7d446fb2abf1ab0228ddd8798620789"
        "268933e59a78f55193c032d4a32d5cfe9bae96280663bf11b040b7e73ef6909742565180d86ef662f158ec61d847a193"
        "1523bca0ff228da82ca6f8e8a02405754ca221f66e245c54891d8c5565b0a6a846edb0bc992612f319d9076acaf16924"
        "05a14d1892411380bdf083ab2a721abd3d577f946ca12419a830618e8c1f0235c1d694b10910cc8cdcc9797e383629d2"
        "ce0fd91f333407fdcac8ff53f7d3e6e98a2884afc7e06b206da4fd7826893c6c547291ff278ab3e5ae5e769947b79f6f"
        "8c0f7ac969e11e1d737d01894f54992df0777b7203bd5f32f64c3b764991da862755d42301b1c6d8ff8234bf6c221a3a"
        "36d8a66cd25d984dac3f8d21d0ce26b523dcb152e86e87878879cab1e601c8c017636506eab067bf51c914994b340daa"
        "efcf1607df971787db34eba03e7390e68f202386df4a0b2f2f24440fd134520eb79cb6361f22a9ca5093c2f85ac7d1c0"
        "f9bfe47c9cb86db3538eb35d83d99ff3d89e267fac94c578ff151e72870bb1f67b551a4f0d1de04fc966bc84867a933f"
        "d220e9b49840a40beca30dfe8a449b699160fe28e9ac9f37aeff7a1d3824cf3fa7dd4dbfafaea03b74d5ebc71c2d9222"
        "25524d824d035f81bb362650ce7dae676d3d096b84f139ecf0d26215fb090986b77ad6773dc242897cd6345a01281044"
        "b1e23d71f04295454b3bbf3ddd4b565a27733b81780f4225a97a72d2f1c3e5afed5f2152df4d2ac773f1b70606ed3a4b"
        "d05f048f6ee5935aa1d67fce72bb42df4323a38f7cd478cc7495adec8ddf5ad6fafcbe157f1e4dc5ee4763be9441a652"
        "1f06a2520193e5507cfcf7a4a58d42b6107861eddcd889da104f8a7eb6aedd44ebc84730e1b45f33105cbc849774c94d"
        "6feedbb067f19e405e8b17385c0fd728ad6e0d9a17492525a5d8b44830cc0e8a095aa7aa0b5a8575e7426e07d28d58d7"
        "f38fcfefe8682ee91b66e6d620382542909134e981a0f7a00b0753994616db7f1bd3497b72c8f29416662031b7dbc4a4"
        "f5a087e8c3e74185c682ea788bdaf911ae5916f3b93dea43da1c3996b7a369945f2ee3fdf1af2a141173b2c74bb12c0e"
        "2cb6de49e04b00dc3198233adb354b58de41130445b44513ff2a627dc5e75278865aada07ab36fcc65070f5bdca2f3bb"
        "1b7f3f3414ab868a5d8459d73adecd531d12d85d8280d29eede645b4d1dbe4e2200b9f0de6bc7a23e09cb41ca0182a1b"
        "a8adc8a7799d6f3d418d45ea2869e70e28293b1dc22bfcf1834077ad088b8f13b93e823c11ca2f61dddbb8f55fb25988"
        "d0f0c5ef9c05aed218663be4ab2c81e1f20b66225628334e1c14d622ab1c2cf3648fdf681036faddea05403fccd6d9ca"
        "fc86852afa0b0e6c25eba8475de9f1796146ce24555a7e927ed0c59d1109ebf302d53c11e1e1cc091f8f508e1e9671de"
        "44b6b3384929c5955776342cd8528d74156a55e6744376a322ff772968bb14340e378e76618efa9f675523bc33aff48f"
        "b7b23971178c84189d1d5dc8d0110ff850d51e06fcd94eae957bf716d9642f1e58d36637bf3d07e6bb4f316be39f79c7"
        "d0a3606fc196f4967f9ee8706de76a7de95650e857790e6db66e165895bd33923007383c32d83b311517c20b3c3190d8"
        "d2e17f1ade5abc0c8bad36456427181cac2564a6d057ccd57a213e395da301d3d92153895f404f61491db6b8b7d68b1a"
        "e57825e9bf9ba60ebd9594a61214e8c7a465302dc28fb20bd099c669ef3e672d9e4c30980a5d04e3d9d370040b026bb9"
        "28ebffd09b863ce9dd89269ca2c1b7dab0927122a9e1c05cf59baef152588cd79b7670d732273363651d7c9d53887393"
        "2b38819aff4cea072aa200bcdf42477d57318547c3c71b98874bb254833deb112d9f28dc7dd3ce77f9da7193eb31978f"
        "3bd2ce557338741afd9a7fd00546c5caeacad52cffaf6fdd0a66c2563a0979372636ec971179a4be4d927e2e91a7391b"
        "5371b857e1e1fe37400b1fd621def09654c94c38578631d16bec498e476f28d3db6cced695a0c6d59dddac519415a20d"
        "7710158be7e33f7ed81ae68c1edd893cf5b8cc646acc1e148f562668905749b72cfe7b0a6671c30b5f04fb8861a3413e"
        "5552ad88355dabbde1ba6cb8255174c0032fbd0f64d6cbf96f1837fe051678af9855d145fbf75d313270afa268c7b6f1"
        "993cc90f65aa45606fd8e942ea1dbf589797bd21a1380f3356b910c9f1eec85d1cfc791cfb0318a1bfe49edf34b4c5d1"
        "86a4fa1a90833290ac72a8be50fb5b6724f79c135372375d9a9a22a24baadb1e1325a0bf9b61fd90f7701bb0b6bfebe3"
        "e7eda4a4d473d94ae800beb238ba5d5a213be99bfdd50b7b2cad6c90e440fa043ec91215165c1f377b213ea2a14dc86d"
        "15d12d1b0c56861ba115cd27e2c947dd0bfe1a0cee4f390d64be035e6f1e363e5812c115f6bbe9d428e67d7c1d032da0"
        "d562290ddf3779a29f3cf286e5343b0d65ff49401f271e02373bc69e3bd6a0127a24d5e7210e48a9fb9c630bbcf3b487"
        "3aa6a8148d8f1b95fa83f041bc9958b67dee1ec15834ceea61a192cd47360448956ea24925bdd9d90af038382abf45d3"
        "3459738a0c38a51e266f9b8258888d7710325a9bbd43b90c6cc56587965aeb0058896d61645c13d34947d14f3d50f777"
        "70ab8663752a71725e69d0c355e02debd124698f66324393cf0102f26183bcc9557c02f2910b424b4aa21716e363accb"
        "f88cd2c26f75e5581fa5226c3eaece3512753b85bc92a837d74835f8c1afb33745d639043cdb57e3e8d51c1e265f2ba2"
        "e0cc1fc62b53bca23788cf143de0d8582cd5bcf16016a59d0458d17db20435d48bc604bbcb59abf0f8634f444912de57"
        "deb78cf476e416eddbff4c0b9ac28a14f18fca4ad08305b47840581d88a4d468f001c02682fa5086f6623cd32a138701"
        "a5002f3fe1f24d8386a1292066ef6b78c57570a1e877456e1a996c23fdc6d260409f6af8b2111cce2372acd937278745"
        "4bca0dc087fcfe40b0a16c7f604337162ee1ebadef9913c87006e35b42da1c4ac02994c66fb4966932d4b8154cad844c"
        "a5afbfa2bd99f5a3019c1466f3a6a338e52487ccef7e0b28e8e81a5c26a8f6a4aefe39bc8e0525fe0868867a532b5f31"
        "5c915b187ac7061e41f524d76da5a6d463427c5bd16bdb8c3213a5c5c06e0bcbd6b9057b7bf0477b6772820fc74b5fe7"
        "514c3e0ff44c41b54ca8b17643335df6b47b3183bb843c777773f5227e814acdb52fc6f8182e8631e09f855a98a15280"
        "e2c1743c94070633e6e0c96e8800c548bd5b240a6baa237408dbe882c550770945a1e08c1def1d053cc8a5ce328f325b"
        "1016b5aaac255a8b2eadbeeffaf07d79204e5b6f2f10f88406dfa1cd4e5cc12436124e5ac8b382ff148a0517770221a3"
        "ea302f714386d907771bbbdc0162978330c75f2b9b8a1f32e42c49de62659d177b7311bebb5dc9cd91c4782d97649f96"
        "53a86123f428e2af71eac7fcc33c2344282df772583b695de9fb6576d2587519c0e1a219291eb0c1ecf4405236f20041"
        "4ff214930f486d34ed8cfaf19dfe1d9306824921a4d39785f06f441d83809701a1cb5e24bfafeefec3ad1b0247e34859"
    ),
    "fw_code_space_erased": True,
    "dsp_masked": "9be289bd18cdaabcd64722a9d8212fb7044dab6de52d68850cbddc4ae032ff7d",
    "dsp_module_zero": True,
    "img_masked": "daa611cc3066d51de3970b642bcfee2622ba5a09529402bfb2b2b8b17ed33564",
    "splash_size": [240, 180],
}


def format_ref(ref):
    """make_ref() as Python source (for --make-ref)."""
    lines = ["{"]
    for k, v in ref.items():
        if k == "seg":
            lines.append('    "seg": {' + ",\n            ".join(f'"{a}": "{h}"' for a, h in v.items()) + "},")
        elif k == "fw_blocks":
            lines.append(f'    "{k}": (')
            lines += [f'        "{v[i:i + 96]}"' for i in range(0, len(v), 96)]
            lines.append("    ),")
        elif isinstance(v, str):
            lines.append(f'    "{k}": "{v}",')
        else:
            lines.append(f'    "{k}": {v!r},')
    return "\n".join(lines) + "\n}"


def check_by_hash(n, ref=None):
    """n: {segment address: bytes} of a valid V1.11 image. Returns (problems, summary): problems lists every
    change outside FrankenVerter's windows that the stock hashes can show (empty: inside the windows)."""
    ref = ref or STOCK_REF
    seg = ref["seg"]
    probs, out = [], {}
    for sa in (DATA, FONT):
        if _h(n[sa]) != seg[f"{sa:08X}"]:
            probs.append(f"{NAMES[sa]} differs from stock (FrankenVerter never changes it)")
    if _h(n[BANNER] + n[DATA]) != ref["banner_data"]:
        if _h(n[DATA]) == seg[f"{DATA:08X}"]:
            probs.append(f"{NAMES[BANNER]} differs from stock (FrankenVerter never changes it)")
    fw = n[FW]
    if _h(fw) != seg[f"{FW:08X}"]:
        if _h(fw[:FW_HEADER]) != ref["fw_header"]:
            probs.append("FIRMWARE: its header differs from stock")
        hs = ref["fw_blocks"]
        changed = unknown = 0
        for k, b in enumerate(fw_blocks(fw)):
            want = hs[k * BLOCK_HEX:(k + 1) * BLOCK_HEX]
            if want.startswith("-"):
                unknown += 1
            elif _h(b)[:BLOCK_HEX] != want:
                changed += 1
        if changed > FW_SITES_MAX:
            probs.append(f"FIRMWARE: {changed} blocks of its code differ from stock (FrankenVerter's hook sites "
                         f"touch at most {FW_SITES_MAX})")
        if not ref["fw_code_space_erased"]:
            probs.append("FIRMWARE: the stock code space is not erased (no reference for it)")
        out["fw_blocks_changed"] = changed
        out["fw_code_space_used"] = sum(1 for x in fw[FW_CODE_OFF:] if x != 0xFF)
    dsp = n[DSP]
    if _h(dsp) != seg[f"{DSP:08X}"]:
        if _h(masked(dsp, dsp_mask_ranges())) != ref["dsp_masked"] or not ref["dsp_module_zero"]:
            probs.append("DSP program differs from stock outside FrankenVerter's stubs and module window")
        out["dsp_changed"] = True
    img = n[IMG]
    if _h(img) != seg[f"{IMG:08X}"]:
        lo, hi = splash_range(img)
        if not (0x30 < lo < hi <= len(img)) or _h(masked(img, [(lo, hi)])) != ref["img_masked"]:
            probs.append(f"IMAGE DATA differs from stock outside picture {IMG_SPLASH} (the power-on picture)")
        elif img[lo:lo + 8] != PNG_SIG:
            probs.append(f"IMAGE DATA: the new picture {IMG_SPLASH} is not a PNG")
        elif list(struct.unpack(">II", img[lo + 16:lo + 24])) != ref["splash_size"]:
            probs.append(f"IMAGE DATA: the new picture {IMG_SPLASH} does not have the stock width and height")
        out["img_changed"] = True
    return probs, out


def classify(flash, ref_flash=None, manifest=None):
    """(mode, summary) of a valid V1.11 image: "stock", "frank" or "custom". ref_flash: the stock image, if one
    is at hand (then the exact window check runs too). Refuses only with --manifest outside its windows."""
    n = segments_of(flash)
    if all(_h(n[sa]) == STOCK_REF["seg"][f"{sa:08X}"] for sa in (FW, IMG, DSP, DATA, FONT)) and \
            _h(n[BANNER] + n[DATA]) == STOCK_REF["banner_data"]:
        return "stock", {}
    probs, summary = check_by_hash(n)
    summary["exact"] = ref_flash is not None
    if manifest and ref_flash is None:
        refuse("--manifest needs the stock reference: import the stock updater too, or pass --stock STOCK.exe")
    if ref_flash is not None:
        try:
            summary.update(check_patched(segments_of(ref_flash), n, manifest))
        except Refused as e:
            if manifest:
                raise
            probs.append(str(e))
    summary["outside_windows"] = probs
    return ("custom" if probs else "frank"), summary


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


def first_boot(src, dst, qemu, timeout=300, settle=15, min_secs=30, log=print, tick=None):
    """Boot a copy of src headless until its settings store holds model type 4 and has not changed for
    `settle` seconds (at least min_secs in all), then quit QEMU and save it as dst. Only the QEMU process started
    here is ever stopped (by its own handle). tick(seconds) is called every 2 s."""
    work = dst.with_name(dst.name + ".boot")
    shutil.copyfile(src, work)
    # the D74 resets once its store is written (-no-reboot ends QEMU there); the D75 resets itself early in its
    # first boot and goes on to its main screen, so it runs until the store has settled
    cmd = [qemu, "-M", MACHINE, "-drive", f"if=pflash,format=raw,file={work}", "-display", "none",
           "-serial", "null", "-monitor", "stdio"] + (["-no-reboot"] if RADIO == "d74" else [])
    # CREATE_NO_WINDOW: no console window when run from the Windows panel (pythonw)
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                         creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    t0 = time.monotonic()
    last, since, result = None, t0, {"ok": False}
    try:
        while True:
            time.sleep(2)
            now = time.monotonic()
            if tick:
                tick(now - t0)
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


STEPS = [("check", "Checking the file"), ("decode", "Decoding the firmware"),
         ("build", "Building the emulator image"), ("boot", "First boot (about 30 s)"), ("ready", "Ready")]
LABELS = {"stock": f"Stock firmware ({SUPPORTED})", "frank": "Frank Mode", "custom": f"Modified {SUPPORTED}"}
KIND = {"stock": "the stock Kenwood V1.11 updater",
        "frank": "a FrankenVerter-patched V1.11 updater",
        "custom": "a modified V1.11 updater (not stock, and not only FrankenVerter's changes)"}


def _stock_ref(a, base):
    """The stock image to compare a patched one with, if there is one: --stock, else the imported stock."""
    if a.stock:
        sx = Path(a.stock).read_bytes()
        if hashlib.sha256(sx).hexdigest() != STOCK_SHA256:
            refuse(f"--stock {a.stock} is not the stock V1.11 updater")
        return Updater(sx).assemble()
    p = base / "images/stock/assembled.bin"
    if p.is_file():
        ref = p.read_bytes()
        if hashlib.sha256(ref).hexdigest() == STOCK_ASSEMBLED:
            return ref
    return None


def exe_from_zip(data):
    """The updater .exe inside the .zip Kenwood's download page serves (as the web importer accepts it):
    the member with TH-D75 firmware in it, else the largest .exe."""
    import io
    import zipfile
    try:
        z = zipfile.ZipFile(io.BytesIO(data))
        names = [i for i in z.infolist() if i.filename.lower().endswith(".exe") and i.file_size <= 96_000_000]
        if not names:
            refuse("this .zip holds no updater .exe; pick the .exe (or the .zip) from Kenwood's page")
        best = None
        for i in sorted(names, key=lambda i: -i.file_size):
            d = z.read(i)
            if D75_MARK in d:
                return d
            best = best or d
        return best
    except (zipfile.BadZipFile, OSError, RuntimeError, NotImplementedError) as e:
        refuse(f"the .zip file is damaged or uses a compression this importer does not know ({e})")


def import_updater(a, log=print, progress=None):
    """Import the updater a.updater. progress(step, **info) reports the steps of STEPS as they start (info:
    fraction for "decode", seconds for "boot", kind/label once known)."""
    step = progress or (lambda *_, **__: None)
    step("check")
    exe_path = Path(a.updater)
    try:
        exe = exe_path.read_bytes()
    except OSError as e:
        refuse(f"cannot read {exe_path}: {e}")
    if exe[:4] == b"PK\x03\x04":
        exe = exe_from_zip(exe)
    base = Path(a.data) if a.data else data_dir()
    if D75_MARK in exe and RADIO != "d75":
        if getattr(a, "radio", None) == "d74":
            refuse("this is a TH-D75 updater; this is the TH-D74 emulator")
        use_d75()
    elif getattr(a, "radio", None) == "d75" and RADIO != "d75":
        refuse("this is not a TH-D75 V1.03 updater (no TH-D75 firmware in it)")
    if MARK not in exe:
        refuse(f"this is not a {MODEL} firmware updater (no firmware resource in it)")
    step("decode", fraction=0.0)
    u = Updater(exe, progress=lambda f: step("decode", fraction=round(f, 3)))
    ver = u.version()
    if not ver.startswith(SUPPORTED):
        refuse(f"this is the updater for firmware {ver or '(unknown version)'}; only {SUPPORTED} is supported. "
               f"Download the {SUPPORTED} updater ({MODEL}_{SUPPORTED.replace('.', '')}_e.exe) from Kenwood.")
    step("build")
    u.check()
    flash = u.assemble()
    if RADIO == "d75":
        mode, summary = classify_d75(flash)
    elif u.sha256 == STOCK_SHA256:
        mode, summary = "stock", {}
        if STOCK_ASSEMBLED and hashlib.sha256(flash).hexdigest() != STOCK_ASSEMBLED:
            refuse("internal error: the stock updater decoded to an unexpected image")
    else:
        mode, summary = classify(flash, _stock_ref(a, base), a.manifest)
    if mode == "stock":
        name, label = "stock", LABELS["stock"]
    else:
        name = name_from_file(exe_path.name, mode)
        label = f"{LABELS[mode]}: {Path(exe_path.name).stem}"
    name = a.name or name
    label = a.label or label
    if not valid_name(name):
        refuse("--name: letters, digits, - and _ only")
    step("build", kind=mode, kind_text=KIND[mode], label=label, name=name)
    if mode == "stock":
        log(f"{exe_path.name}: {KIND['stock']}")
    elif mode == "frank" and RADIO == "d75":
        log(f"{exe_path.name}: {KIND['frank']}: VOICE DATA, FONT DATA, the banner and the FIRMWARE header are stock "
            "(FrankenVerter's TH-D75 windows are not checked byte for byte yet)")
    elif mode == "frank":
        log(f"{exe_path.name}: {KIND['frank']}: every change is inside FrankenVerter's windows"
            + (" (checked byte for byte against the imported stock image)" if summary.get("exact") else
               " (checked against the stock hashes; import the stock updater too for the byte-for-byte check)"))
    else:
        log(f"{exe_path.name}: {KIND['custom']}. Imported anyway, it is a valid V1.11 updater. What differs: "
            + "; ".join(summary["outside_windows"]))
    d = base / "images" / name
    d.mkdir(parents=True, exist_ok=True)
    for f in ("ready.bin", "image.json"):
        (d / f).unlink(missing_ok=True)
    write_atomic(d / "assembled.bin", flash)
    meta = {"name": name, "label": label, "radio": RADIO, "mode": mode, "kind": KIND[mode], "version": ver,
            "updater": {"file": exe_path.name, "sha256": u.sha256},
            "segments": [{"addr": f"0x{s['sa']:08X}", "what": NAMES[s["sa"]], "bytes": len(s["data"]),
                          "sha256": hashlib.sha256(s["data"]).hexdigest()} for s in u.segs],
            "assembled_sha256": hashlib.sha256(flash).hexdigest(), "patch": summary, "first_boot": {"ok": False}}
    log(f"{name}: decoded {len(u.segs)} segments of {exe_path.name} ({ver}), wrote {d / 'assembled.bin'}")
    write_atomic(d / "image.json", (json.dumps(meta, indent=1) + "\n").encode())
    if a.no_boot:
        log("first boot skipped (--no-boot); run: tools/thd74_import.py --first-boot " + name)
        return d
    run_first_boot(d, a, log, progress)
    step("ready", label=label, name=name)
    return d


def run_first_boot(d, a, log=print, progress=None):
    meta = json.loads((d / "image.json").read_text())
    qemu = find_qemu(a.qemu)
    if not qemu:
        log("first boot not run: no qemu-system-arm with the thd74 machine (build it: qemu-machine/setup.sh, or "
            "set THD74_QEMU); then run: tools/thd74_import.py --first-boot " + d.name)
        return False
    log(f"first boot of {d.name} (headless, up to {a.timeout} s) ...")
    tick = (lambda t: progress("boot", seconds=round(t))) if progress else None
    if progress:
        progress("boot", seconds=0)
    r = first_boot(d / "assembled.bin", d / "ready.bin", qemu, timeout=a.timeout, log=log, tick=tick,
                   settle=getattr(a, "settle", 15), min_secs=getattr(a, "min_secs", 30))
    meta["first_boot"] = r
    write_atomic(d / "image.json", (json.dumps(meta, indent=1) + "\n").encode())
    if not r["ok"]:
        refuse(f"first boot failed: {r.get('error')}")
    log(f"ready: {d / 'ready.bin'} ({meta['label']}). A front panel that ran an earlier {d.name} image keeps its "
        f"working copy until you press Fresh copy.")
    return True


def parser():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("updater", nargs="?", help="your own TH-D74 V1.11 updater .exe (or TH-D75 V1.03 .exe/.zip; stock, FrankenVerter-patched "
                                               "or another valid V1.11 one)")
    ap.add_argument("--data", help="data folder (default: $THD74_DATA or the platform default)")
    ap.add_argument("--radio", choices=("d74", "d75"), help="refuse an updater for the other radio (default: "
                                                           "either; a TH-D75 V1.03 updater is recognised by itself)")
    ap.add_argument("--name", help="image name (default: stock, else the updater's file name); an existing image "
                                   "of that name is replaced")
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
    ap.add_argument("--delete", metavar="NAME", help="delete an imported image")
    ap.add_argument("--make-ref", metavar="STOCK.exe", help=argparse.SUPPRESS)   # maintainers: print STOCK_REF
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
                print(f"{n:24} {label:48} {path}")
            return 0
        if a.delete:
            print(f"deleted {delete_image(a.delete, a.data)}")
            return 0
        if a.make_ref:
            u = Updater(Path(a.make_ref).read_bytes())
            if u.sha256 != STOCK_SHA256:
                refuse(f"{a.make_ref} is not the stock V1.11 updater")
            u.check()
            print("STOCK_REF = " + format_ref(make_ref(segments_of(u.assemble()))))
            return 0
        if a.first_boot:
            d = (Path(a.data) if a.data else data_dir()) / "images" / a.first_boot
            if not (d / "image.json").is_file():
                refuse(f"no imported image {a.first_boot!r} in {d.parent}")
            run_first_boot(d, a)
            return 0
        if not a.updater:
            ap.error("give the updater .exe (or --list / --first-boot NAME / --delete NAME)")
        import_updater(a)
        return 0
    except Refused as e:
        print(f"thd74_import: REFUSED: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
