#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exhaustive check of the compact (16-bit) decoder against TI's dis6x.

Every halfword is decoded in an all-compact fetch packet under every header
setting (RS, DSZ, BR, SAT); the emulator's c6xdis and dis6x must agree.

    check_compact.py [--show N] [--only MNEMONIC] [--hw 0xHHHH]
"""
import collections, os, struct, sys, tempfile
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from check_dis import both, differs

def header(rs, dsz, br, sat, prot=0):
    return 0xE << 28 | 0x7f << 21 | prot << 20 | rs << 19 | dsz << 16 | br << 15 | sat << 14

def main():
    show = int(sys.argv[sys.argv.index('--show') + 1]) if '--show' in sys.argv else 40
    only = sys.argv[sys.argv.index('--only') + 1] if '--only' in sys.argv else None
    hws = range(65536)
    if '--hw' in sys.argv:          # 0xHHHH or 0xLLLL-0xHHHH, or a bit pattern like xx01x1110110x11x
        a = sys.argv[sys.argv.index('--hw') + 1]
        if len(a) == 16 and set(a) <= set('01x'):
            hws = [h for h in range(65536)
                   if all(c == 'x' or int(c) == (h >> (15 - i)) & 1 for i, c in enumerate(a))]
        else:
            lo, _, hi = a.partition('-')
            hws = range(int(lo, 0), int(hi or lo, 0) + 1)
    variants = [(rs, dsz, br, sat) for rs in (0, 1) for dsz in range(8)
                for br in (0, 1) for sat in (0, 1)]
    if '--v' in sys.argv:           # e.g. --v 0,0,0,0
        variants = [tuple(int(x) for x in sys.argv[sys.argv.index('--v') + 1].split(','))]
    img = bytearray()
    where = {}
    for v in variants:
        hw = list(hws)
        for i in range(0, len(hw), 14):
            chunk = hw[i:i + 14] + [0x0c6e] * (14 - len(hw[i:i + 14]))   # pad: NOP
            base = len(img)
            for k, h in enumerate(chunk[:len(hw[i:i + 14])]):
                where[base + 2 * k] = (h, v)
            words = [chunk[2 * j] | chunk[2 * j + 1] << 16 for j in range(7)]
            img += struct.pack('<8I', *words, header(*v))
    with tempfile.TemporaryDirectory() as td:
        path = os.path.join(td, 'c.bin')
        open(path, 'wb').write(img)
        ti, mine = both(path, 0)
    bad = collections.Counter()
    ex = collections.defaultdict(list)
    total = 0
    for a, (h, v) in where.items():
        if a not in ti:
            continue
        total += 1
        d = differs(ti[a], mine.get(a))
        if d:
            bad[d] += 1
            ex[d].append((h, v, ti[a].strip(), mine.get(a)))
    print(f'{total} compact decodes, {sum(bad.values())} differ')
    for k, n in bad.most_common():
        print(f'  {n:7d} {k}')
    for k, n in bad.most_common():
        if only and k != only:
            continue
        for h, v, t, m in ex[k][:show if only else 4]:
            print(f'{h:04x} rs{v[0]} dsz{v[1]} br{v[2]} sat{v[3]}  TI: {t:45s} me: {m}')

if __name__ == '__main__':
    main()
