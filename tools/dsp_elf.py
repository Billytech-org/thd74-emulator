#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Wrap the TH-D74 DSP program (V1.11 flash segment 2) in a C6000 ELF file at the
addresses the ARM loads it to, so TI's dis6x (and nm6x/ofd6x) can read it.

    tools/dsp_elf.py [OUT.elf]          default emu/build/dsp/dsp.elf

The ARM's DSP loader (0xC00A68A8) sets the DSP boot address (SYSCFG HOST1CFG) to
0x11800000 and copies segment 2 in three pieces:
    seg2 0x00000-0x3FFFF  ->  0x11800000  DSP L2 RAM (256 KiB; entry at its start)
    seg2 0x40000-0x5FFFF  ->  0x80000000  shared RAM (128 KiB)
    seg2 0x60000-0xFFFFF  ->  0xC2000000  DDR (640 KiB)
The output is derived from the firmware: keep it in emu/build (not committed).
"""
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SEG2 = ROOT / "firmware/segments_v111/seg2_DATA_00E0_00e00000.bin"
PIECES = [(".l2", 0x00000, 0x40000, 0x11800000),
          (".shram", 0x40000, 0x20000, 0x80000000),
          (".ddr", 0x60000, 0xA0000, 0xC2000000)]
EM_TI_C6000 = 140
ELFOSABI_C6000_ELFABI = 64
SHT_C6000_ATTRIBUTES = 0x70000003
# Build attributes as cl6x -mv6740 writes them (vendor "TI" and "c6xabi", Tag_ISA = 8,
# C674x). Without them dis6x assumes C6200 and leaves compact (16-bit) code as .word.
ATTRIBUTES = bytes.fromhex(
    "412f000000544900012800000005417373656d626c65720008090a060c0180020882020284"
    "02028e02029002039602011400000063367861626900010900000004080601")


def build(seg):
    names = (b"\0" + b"".join(n.encode() + b"\0" for n, *_ in PIECES)
             + b".c6xabi.attributes\0.shstrtab\0")
    name_off = {}
    off = 1
    for n, *_ in PIECES:
        name_off[n] = off
        off += len(n) + 1
    attr_name = off
    shstr_name = off + len(".c6xabi.attributes") + 1
    ehsize, phsize, shsize = 52, 32, 40
    data_off = ehsize + phsize * len(PIECES)
    body = bytearray()
    offsets = []
    for _, start, size, _ in PIECES:
        offsets.append(data_off + len(body))
        body += seg[start:start + size]
    attr_off = data_off + len(body)
    body += ATTRIBUTES
    shstr_off = data_off + len(body)
    body += names
    sh_off = (data_off + len(body) + 3) & ~3
    body += b"\0" * (sh_off - data_off - len(body))

    eh = struct.pack("<4sBBBBB7sHHIIIIIHHHHHH", b"\x7fELF", 1, 1, 1, ELFOSABI_C6000_ELFABI, 0,
                     b"\0" * 7, 2, EM_TI_C6000, 1, PIECES[0][3], ehsize, sh_off, 0,
                     ehsize, phsize, len(PIECES), shsize, len(PIECES) + 3, len(PIECES) + 2)
    ph = b"".join(struct.pack("<IIIIIIII", 1, o, addr, addr, size, size, 7, 32)
                  for (_, _, size, addr), o in zip(PIECES, offsets))
    sh = struct.pack("<10I", *([0] * 10))
    for (n, _, size, addr), o in zip(PIECES, offsets):
        sh += struct.pack("<10I", name_off[n], 1, 0x6, addr, o, size, 0, 0, 32, 0)  # ALLOC|EXEC
    sh += struct.pack("<10I", attr_name, SHT_C6000_ATTRIBUTES, 0, 0, attr_off, len(ATTRIBUTES),
                      0, 0, 1, 0)
    sh += struct.pack("<10I", shstr_name, 3, 0, 0, shstr_off, len(names), 0, 0, 1, 0)
    return eh + ph + bytes(body) + sh


def main():
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "emu/build/dsp/dsp.elf"
    out.parent.mkdir(parents=True, exist_ok=True)
    seg = SEG2.read_bytes()
    assert len(seg) == 0x100000, len(seg)
    out.write_bytes(build(seg))
    print(f"{out}: " + ", ".join(f"{n} {a:#010x} ({s // 1024} KiB)" for n, _, s, a in PIECES))


main()
