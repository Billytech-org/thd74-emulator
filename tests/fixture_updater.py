# SPDX-License-Identifier: MIT
"""Build SYNTHETIC TH-D74-shaped updaters for the importer's tests. No vendor code or data is involved: every
byte is pseudo-random or 0xFF, laid out like the V1.11 segment list so the real decoder and checks run on it.

    segs = stock_segments()              {segment address: bytes}, a made-up "stock" firmware
    exe = build(segs)                    an updater container carrying them (check values computed)

Records are written only for 255-byte runs that are not all 0xFF (the decoder fills 0xFF), so a fixture is
small and quick to build.
"""
import os
import random
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools"))
import thd74_import as T  # noqa: E402

NB = 255


def _rand(seed, n):
    return random.Random(seed).randbytes(n)


def stock_segments():
    s = {}
    fw = bytearray(b"\xff" * 0x280000)
    fw[0:0x40] = _rand(1, 0x40)                           # a header-like start
    fw[0x64:0x100] = _rand(2, 0x9C)
    fw[0x100:0x8000] = _rand(3, 0x7F00)                   # "code" with room for hook sites
    # the code space (FW_CODE_SPACE to the end) stays erased, as in V1.11
    s[T.FW] = bytes(fw)                                   # 0x40..0x5F and 0x62..0x63 stay 0xFF
    img = bytearray(b"\xff" * 0x60000)
    n = 848
    table = [0x30 + 4 * n + 0x100 * i for i in range(n)]
    struct.pack_into(f"<4I", img, 0x20, table[-1] + 0x100 + 0x40, 1, 0x30, table[-1] + 0x100)
    struct.pack_into(f"<{n}I", img, 0x30, *table)
    for i, off in enumerate(table):
        img[off:off + 8] = T.PNG_SIG
        img[off + 16:off + 24] = struct.pack(">II", 240, 180) if i == T.IMG_SPLASH else struct.pack(">II", 8, 8)
        img[off + 24:off + 0x80] = _rand(100 + i, 0x80 - 24)
    s[T.IMG] = bytes(img)
    dsp = bytearray(b"\xff" * 0x100000)
    dsp[0:0x1000] = _rand(4, 0x1000)
    for a, k in T.DSP_STUBS:                              # the stub addresses hold "stock" code
        off = next(p + a - b for p, z, b in T.DSP_PIECES if b <= a < b + z)
        dsp[off:off + k] = _rand(a, k)
    mod, end = (0x60000 + a - 0xC2000000 for a in T.DSP_MODULE)
    dsp[mod:end] = bytes(end - mod)                       # the module window is empty (zeros), as in V1.11
    s[T.DSP] = bytes(dsp)
    s[T.DATA] = _rand(5, 0x800) + b"\xff" * (0x200000 - 0x800)
    s[T.FONT] = _rand(6, 0x800) + b"\xff" * (0xC0000 - 0x800)
    s[T.BANNER] = b"synthetic fixture banner".ljust(0x20, b"\0")
    return s


def _enc(lines):
    c = d = 39
    out = []
    for first, p in lines:
        t = [first]
        for k, b in enumerate(p, 1):
            t.append("%02X" % (((b + c) & 0xFF) ^ (0xFF if k & 1 else 0)))
            c = (c + d) & 0xFF
        out.append("".join(t))
    return ("\r\n".join(out) + "\r\n").encode("ascii")


def _rec(payload, addr, typ):
    body = bytes([len(payload), addr >> 8, addr & 0xFF, typ]) + payload
    return ("0", body + bytes([(-sum(body)) & 0xFF]))


def _records(data):
    out, block, off = [], None, 0
    while off < len(data):
        n = min(NB, len(data) - off, 0x10000 - (off & 0xFFFF))
        chunk = data[off:off + n]
        off += n
        if chunk == b"\xff" * n and len(data) > 0x20:
            continue
        start = off - n
        if start >> 16 != block:
            block = start >> 16
            out.append(_rec(struct.pack(">H", block), 0, 4))
        out.append(_rec(chunk, start & 0xFFFF, 0))
    out.append(_rec(b"", 0, 1))
    return out


def build(segs, version="V1.11.000", break_fc=False, marker=True):
    s = dict(segs)
    fw = s[T.FW]
    full = bytearray(fw)
    full[0x40:0x60] = s[T.BANNER]
    ca = {sa: T.sum16(s[sa], cl) for sa, _, _, cl, _ in T.LAYOUT if cl}
    fw_cb = T.sum16(full, 0x280000)
    fc = (fw_cb + ca[T.IMG] + ca[T.DSP] + (1 if break_fc else 0)) & 0xFFFF
    s[T.CHK] = struct.pack("<H", (fw_cb + ca[T.IMG] + ca[T.DSP]) & 0xFFFF)
    lines = [("$", b"#HV=0"), ("$", f"#FC=0x{fc:04X}".encode()), ("$", f'#FV="{version:<15}"'.encode()),
             ("$", b"#ED"), ("$", b";")]
    for sa, et, dl, cl, el in T.LAYOUT:
        data = s[sa]
        a = ca.get(sa, T.sum16(data, 0x10000))
        b = fw_cb if sa == T.FW else a
        lines += [("$", b"$ST")] + [("$", f"${k}={v}".encode()) for k, v in (
            ("SA", f"0x{sa:08X}"), ("DL", f"0x{dl:08X}"), ("EL", f"0x{el:08X}"), ("ET", str(et)),
            ("CL", f"0x{cl:08X}"), ("CB", f"0x{b:04X}"), ("CA", f"0x{a:04X}"))] + [("$", b"$ED")]
        lines += _records(data)
    res = _enc(lines)
    head = b"MZ synthetic container, not a program.\0" + bytes(64)
    mark = T.MARK if marker else b"nothing to see here"
    return head + mark + b"\0" + struct.pack("<I", len(res)) + res + b"END" * 8


def patch(segs, sa, off, data):
    s = dict(segs)
    b = bytearray(s[sa])
    b[off:off + len(data)] = data
    s[sa] = bytes(b)
    return s


def dsp_off(addr):
    return next(p + addr - b for p, z, b in T.DSP_PIECES if b <= addr < b + z)


def frank_segments(segs=None):
    """A made-up FrankenVerter patch of the synthetic stock: a DSP stub and module, three hook sites and a code
    blob in FIRMWARE, a new power-on picture."""
    s = segs or stock_segments()
    s = patch(s, T.DSP, dsp_off(T.DSP_STUBS[0][0]), b"\x11" * 0x20)
    s = patch(s, T.DSP, dsp_off(T.DSP_MODULE[0]), b"\x22" * 0x400)
    for site in (0x1000, 0x2002, 0x3000):
        s = patch(s, T.FW, site, b"\xA5\x5A\xC3\x3C")
    s = patch(s, T.FW, T.FW_CODE_SPACE[0] - T.FW_DDR, b"\x77" * 0x1000)
    lo = struct.unpack_from("<I", s[T.IMG], 0x30 + 4 * T.IMG_SPLASH)[0]
    s = patch(s, T.IMG, lo + 24, b"\x99" * 0x40)
    return s
