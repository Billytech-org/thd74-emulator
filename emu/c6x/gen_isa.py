#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the C674x 32-bit decode tables from this project's own opcode table.

    emu/c6x/gen_isa.py [--check] [OUTDIR]

Reads emu/c6x/isa/c674x_opcodes.txt (written from TI's public instruction set guide,
SPRUFE8B) and writes OUTDIR/c674x_dec32.h and OUTDIR/c674x_mn.h (default
qemu-machine/src). --check compares instead of writing and exits 1 on a difference.
emu/c6x/check_isa.py compares the result with tables made from your own TI dis6x.

Table layout (read by qemu-machine/src/c674x.c):
  c6x_forms[]            form = mnemonic, unit, operand kinds, cross path on src1
  c6x_dec32_cond[4096]   instruction bits 12..1 -> form index, or 0x8000 | unary subtable
  c6x_dec32_nocond[4096] the same for creg=0 z=1
  c6x_unary[n][32]       subtables indexed by the src1 field
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SPEC = os.path.join(ROOT, 'emu', 'c6x', 'isa', 'c674x_opcodes.txt')
KINDS = {'R1', 'R2', 'RD', 'P1', 'P2', 'PD', 'C1S', 'C1U', 'C2S', 'C2U', 'X'}
# mnemonics the decoder in c674x.c produces itself (not from a table entry), and names
# the executor and the compact decoder refer to that no 32-bit table entry decodes
EXTRA = ['ADDABL', 'ADDAHL', 'ADDAWL', 'EXTK', 'EXTUK', 'SETK', 'CLRK',
         'EFSW', 'EFSDW', 'EFCMD', 'EFRW', 'EFRDW', 'LL', 'SL', 'CMTL', 'STWP',
         'DDBG', 'EDBG', 'MARK', 'SWBP']
FORMATS = {   # name: (bit pattern predicate on w, opfield extractor)
    'L': (lambda w: (w >> 2) & 7 == 6, lambda w: (w >> 5) & 0x7f),
    'M': (lambda w: (w >> 2) & 31 == 0, lambda w: (w >> 7) & 0x1f),
    'S': (lambda w: (w >> 2) & 15 == 8, lambda w: (w >> 6) & 0x3f),
    'D': (lambda w: (w >> 2) & 31 == 16, lambda w: (w >> 7) & 0x3f),
    'E': (lambda w: (w >> 2) & 15 == 12, lambda w: (w >> 6) & 0x3f),
}
MODES = {0b0000, 0b0001, 0b0100, 0b0101} | set(range(8, 16))


def src1_set(spec):
    if spec is None:
        return set(range(32))
    if spec == 'even':
        return set(range(0, 32, 2))
    if spec == 'odd':
        return set(range(1, 32, 2))
    out = set()
    for part in spec.split(','):
        a, _, b = part.partition('-')
        out |= set(range(int(a), int(b or a) + 1))
    return out


def pattern(bits):
    """'mmmm0.00001.' (w[12:1]) -> predicate on w"""
    assert len(bits) == 12, bits
    mask = val = 0
    mode = False
    for i, ch in enumerate(bits):
        b = 12 - i
        if ch in '01':
            mask |= 1 << b
            val |= int(ch) << b
        elif ch == 'm':
            mode = True
        elif ch != '.':
            raise ValueError(bits)
    return lambda w: (w & mask) == val and (not mode or (w >> 9) & 15 in MODES)


def parse(path):
    rules = {'c': [], 'n': []}       # (predicate(w), src1 set, x, s, key)
    mns = set()
    for n, line in enumerate(open(path), 1):
        line = line.split('#', 1)[0].split()
        if not line:
            continue
        space, fmt, op, mu = line[:4]
        ops = line[4] if len(line) > 4 else ''
        flags = set(line[5:])
        mn, _, unit = mu.partition('.')
        kinds = tuple(ops.split(',')) if ops else ()
        if space not in rules or not set(kinds) <= KINDS or unit not in 'LSMDN' or \
                not flags <= {'xs1', 'x0', 'x1', 's1'}:
            raise SystemExit(f'{path}:{n}: bad line')
        mns.add(mn)
        if fmt == 'pat':
            pred, s1 = pattern(op), None
        else:
            o, _, s1 = op.partition('/')
            p, field = FORMATS[fmt]
            pred = (lambda p, field, o: lambda w: p(w) and field(w) == o)(p, field, int(o, 16))
        rules[space].append((pred, src1_set(s1 or None), flags, mn, unit, kinds))
    return rules, mns


def row(rules, w):
    """the 32 decodings (one per src1 value) of the opcode bits w[12:1]"""
    x, s = (w >> 12) & 1, (w >> 1) & 1
    out = [None] * 32
    for pred, src1s, flags, mn, unit, kinds in rules:
        if not pred(w) or ('x0' in flags and x) or ('x1' in flags and not x) or \
                ('s1' in flags and not s):
            continue
        k = kinds + (('XS1',) if 'xs1' in flags and x else ())
        for s1 in src1s:
            if out[s1]:
                raise SystemExit(f'overlapping entries for w={w:#06x} src1={s1}: {out[s1]} {mn}')
            out[s1] = (mn, unit, k)
    return out


def build(rules):
    forms, form_list = {}, [('INVALID', '-', ())]

    def form(key):
        if key not in forms:
            forms[key] = len(form_list)
            form_list.append(key)
        return forms[key]

    tables, unary = {}, []
    for space, name in (('c', 'cond'), ('n', 'nocond')):
        tab = [0] * 4096
        for low in range(4096):
            r = row(rules[space], low << 1)
            if all(e == r[0] for e in r):
                tab[low] = form(r[0]) if r[0] else 0
            else:
                unary.append([form(e) if e else 0 for e in r])
                tab[low] = 0x8000 | (len(unary) - 1)
        tables[name] = tab
    return form_list, tables, unary


def render(form_list, tables, unary, mns):
    mn = ['/* SPDX-License-Identifier: GPL-2.0-or-later */\n',
          '/* Generated by emu/c6x/gen_isa.py from emu/c6x/isa/c674x_opcodes.txt. Do not edit. */\n']
    mn += [f'X({m})\n' for m in sorted(mns | set(EXTRA))]
    d = ['/* SPDX-License-Identifier: GPL-2.0-or-later */\n',
         '/* Generated by emu/c6x/gen_isa.py from emu/c6x/isa/c674x_opcodes.txt.\n'
         ' * c6x_dec32_*: word bits 12..1 -> form index, or 0x8000 | unary subtable\n'
         ' * (indexed by the src1 field). Do not edit. */\n',
         'static const C6xForm c6x_forms[] = {\n']
    for m, unit, kinds in form_list:
        xs1 = 'XS1' in kinds
        kinds = [k for k in kinds if k != 'XS1']
        ks = ', '.join('K_' + k for k in kinds) or '0'
        u = unit if unit in 'LSMD' else 'N'
        d.append(f'    {{ MN_{m}, U_{u}, {len(kinds)}, {{ {ks} }}, {int(xs1)} }},\n')
    d.append('};\n\n')
    for name in ('cond', 'nocond'):
        d.append(f'static const uint16_t c6x_dec32_{name}[4096] = {{\n')
        tab = tables[name]
        for i in range(0, 4096, 16):
            d.append('    ' + ', '.join(f'0x{v:04x}' for v in tab[i:i + 16]) + ',\n')
        d.append('};\n\n')
    d.append(f'static const uint16_t c6x_unary[{len(unary)}][32] = {{\n')
    for sub in unary:
        d.append('    { ' + ', '.join(str(v) for v in sub) + ' },\n')
    d.append('};\n')
    return ''.join(d), ''.join(mn)


def main():
    args = sys.argv[1:]
    check = '--check' in args
    args = [a for a in args if not a.startswith('--')]
    outdir = args[0] if args else os.path.join(ROOT, 'qemu-machine', 'src')
    rules, mns = parse(SPEC)
    form_list, tables, unary = build(rules)
    dec, mn = render(form_list, tables, unary, mns)
    bad = 0
    for fname, text in (('c674x_dec32.h', dec), ('c674x_mn.h', mn)):
        path = os.path.join(outdir, fname)
        if check:
            old = open(path).read() if os.path.exists(path) else None
            if old != text:
                print(f'gen_isa.py: {path} differs from the opcode table', file=sys.stderr)
                bad = 1
        else:
            with open(path, 'w') as f:
                f.write(text)
    print(f'{len(form_list)} forms, {len(unary)} unary subtables, {len(mns | set(EXTRA))} mnemonics')
    sys.exit(bad)


if __name__ == '__main__':
    main()
