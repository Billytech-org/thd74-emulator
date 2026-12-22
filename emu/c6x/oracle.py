#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run TI's dis6x on arbitrary C674x fetch packets and return its decoding.

    from oracle import disasm
    lines = disasm(words, base=0)      # words: list of 32-bit ints, multiple of 8
    -> {addr: (hex_field, text)} for every instruction dis6x printed

dis6x reads ELF files only and takes the CPU type from the build attributes, so the
words are wrapped in a minimal ELF with C6740 attributes (as tools/dsp_elf.py does).
"""
import os
import re
import struct
import subprocess
import tempfile

# TI C6000 code generation tools, installed by the user (not distributed here).
DIS6X = os.path.join(os.environ.get('CGT', ''), 'bin', 'dis6x') if os.environ.get('CGT') else 'dis6x'
ATTRIBUTES = bytes.fromhex(
    "412f000000544900012800000005417373656d626c65720008090a060c0180020882020284"
    "02028e02029002039602011400000063367861626900010900000004080601")
LINE = re.compile(r'^([0-9a-f]{8})\s+([0-9a-f]{4,8})\s(.*)$')


def make_elf(code, base):
    names = b"\0.text\0.c6xabi.attributes\0.shstrtab\0"
    data_off = 52 + 32
    body = bytearray(code)
    attr_off = data_off + len(body)
    body += ATTRIBUTES
    str_off = data_off + len(body)
    body += names
    pad = (-(data_off + len(body))) % 4
    body += b"\0" * pad
    sh_off = data_off + len(body)
    eh = struct.pack("<4sBBBBB7sHHIIIIIHHHHHH", b"\x7fELF", 1, 1, 1, 64, 0, b"\0" * 7, 2, 140, 1,
                     base, 52, sh_off, 0, 52, 32, 1, 40, 4, 3)
    ph = struct.pack("<8I", 1, data_off, base, base, len(code), len(code), 7, 32)
    sh = struct.pack("<10I", *([0] * 10))
    sh += struct.pack("<10I", 1, 1, 6, base, data_off, len(code), 0, 0, 32, 0)
    sh += struct.pack("<10I", 7, 0x70000003, 0, 0, attr_off, len(ATTRIBUTES), 0, 0, 1, 0)
    sh += struct.pack("<10I", 26, 3, 0, 0, str_off, len(names), 0, 0, 1, 0)
    return eh + ph + bytes(body) + sh


def disasm(words, base=0):
    assert len(words) % 8 == 0
    code = b"".join(struct.pack("<I", w & 0xffffffff) for w in words)
    with tempfile.TemporaryDirectory() as td:
        elf = os.path.join(td, "p.elf")
        out = os.path.join(td, "p.dis")
        open(elf, "wb").write(make_elf(code, base))
        subprocess.run([DIS6X, elf, out], check=True, capture_output=True)
        res = {}
        for ln in open(out):
            m = LINE.match(ln.rstrip("\n"))
            if m:
                res[int(m.group(1), 16)] = (m.group(2), m.group(3))
        return res


if __name__ == "__main__":
    import sys
    ws = [int(x, 16) for x in sys.argv[1:]]
    ws += [0] * (-len(ws) % 8)
    for a, (h, t) in sorted(disasm(ws).items()):
        print(f"{a:08x} {h:>8} {t}")
