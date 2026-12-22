#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Generate the 32-bit decode tables (c674x_dec32.h) from the dis6x probes in probe32.json.

Each opcode pattern (word bits 12..1) maps to a form: base mnemonic, unit, and the
operands in assembly order, each tagged with the field it comes from:
  R1/R2/RD  register in src1/src2/dst      P1/P2/PD  register pair (odd:even)
  C1S/C1U   src1 field as signed/unsigned 5-bit constant
  C2S/C2U   same for the src2 field (unary forms)
Patterns whose src1 field is part of the opcode (unary forms, NOP class) get a
32-entry subtable indexed by src1. Forms the executor decodes by hand (loads and
stores, branches, 16-bit constants, field constants, MVC, no-unit) get kind X.
"""
import json, re, sys
r = json.load(open('probe32.json'))
ALIAS_SETS = [{'ADD', 'MV', 'SUB'}, {'NEG', 'SUB'}, {'SUB', 'ZERO'}, {'NOT', 'XOR'},
              {'PACKLH2', 'SWAP2'}, {'ADD', 'MV'}, {'SUB', 'MV'}, {'OR', 'MV'}]
SPECIAL = set('''LDB LDBU LDH LDHU LDW LDNW LDDW LDNDW STB STH STW STNW STDW STNDW PLD LL SL CMTL STWP
B BNOP CALLP BDEC BPOS ADDKPC MVK MVKH ADDK MVC NOP IDLE SPLOOP SPLOOPD SPLOOPW SPKERNEL
SPKERNELR SPMASK SPMASKR DINT RINT SWE SWENR SWI SWBP MARK DDBG EDBG EFCMD EFRDW EFRW EFSDW EFSW
'''.split())

def split_mn(t):
    t = t.strip().lstrip('|').strip()
    p = t.split(None, 1)
    if not p or p[0] == '.word':
        return None, None, ''
    m = p[0]
    mm = re.match(r'([A-Z0-9]+)(?:\.([LSMD])([12])(X?)(?:T[12])?)?$', m)
    if not mm:
        return None, None, ''
    return mm.group(1), mm.group(2) or '-', p[1] if len(p) > 1 else ''

XS1 = set()          # forms whose cross path is on src1 (e.g. SUB .L op 0x17)

def operands(ops, s1, s2=10, d=12, signed=None, side=None):
    toks = [t.strip() for t in ops.split(',')] if ops.strip() else []
    kinds = []
    crossed = []
    for t in toks:
        if side is not None and re.fullmatch(r'[AB]\d+(:[AB]\d+)?', t) and t[0] != 'AB'[side]:
            crossed.append(len(kinds))
        m = re.fullmatch(r'[AB](\d+):[AB](\d+)', t)
        if m:
            hi, lo = int(m.group(1)), int(m.group(2))
            k = {s1: 'P1', s2: 'P2', d: 'PD'}.get(lo) or {s1: 'P1', s2: 'P2', d: 'PD'}.get(hi, '?')
            kinds.append(k)
            continue
        m = re.fullmatch(r'[AB](\d+)', t)
        if m:
            n = int(m.group(1))
            kinds.append({s1: 'R1', s2: 'R2', d: 'RD'}.get(n, '?'))
            continue
        try:
            v = int(t, 0)
        except ValueError:
            kinds.append('?')
            continue
        if v == s1 or (v in (0, 1) and v == (s1 & 1)):
            kinds.append('C1S' if signed else 'C1U')
        elif v == s2 or v == s2 - 32:
            kinds.append('C2S' if v < 0 else 'C2U')
        else:
            kinds.append('?')
    if any(kinds[i] in ('R1', 'P1') for i in crossed):
        kinds.append('XS1')
    return kinds

forms = {}            # key -> index
form_list = [('INVALID', '-', ())]
def form(mn, unit, kinds):
    key = (mn, unit, tuple(kinds))
    if key not in forms:
        forms[key] = len(form_list)
        form_list.append(key)
    return forms[key]

tables = {}
unary = []
problems = []
for space in ('cond', 'nocond'):
    tab = [0] * 4096
    for l in range(4096):
        L = str(l)
        sweep = r['src1' if space == 'cond' else 'src1_nocond'][L]
        sw_mn = [split_mn(t)[0] if not t.strip().lstrip('|').strip().startswith('.word') else None for t in sweep]
        base = set(x for x in sw_mn if x and x not in ('MV', 'NEG', 'ZERO', 'NOT', 'SWAP2'))
        is_unary = (None in sw_mn and base) or (len(base) > 1 and not any(base <= a for a in ALIAS_SETS))
        if is_unary:
            sub = [0] * 32
            bymn = {}
            for s1, t in enumerate(sweep):
                mn, unit, ops = split_mn(t)
                if not mn or mn in SPECIAL or s1 in (10, 11, 12, 13):
                    continue
                bymn.setdefault(mn, operands(ops, s1=s1, side=l & 1))
            for s1, t in enumerate(sweep):
                mn, unit, ops = split_mn(t)
                if not mn:
                    continue
                if mn in SPECIAL:
                    sub[s1] = form(mn, unit, ('X',))
                else:
                    k = operands(ops, s1=s1, side=l & 1) if s1 not in (10, 11, 12, 13) else bymn.get(mn, ['?'])
                    if '?' in k:
                        problems.append((space, hex(l << 1), s1, t))
                    sub[s1] = form(mn, unit, k)
            unary.append(sub)
            tab[l] = 0x8000 | (len(unary) - 1)
            continue
        t7, t6, t25 = r[space][L], r[space + '6'][L], r[space + '25'][L]
        cand = [(t7, 7), (t6, 6)]
        t, s1 = next(((t, s) for t, s in cand if not t.strip().lstrip('|').strip().startswith('.word')), (None, None))
        if t is None:
            continue
        mn, unit, ops = split_mn(t)
        if mn in ('ADDAB', 'ADDAH', 'ADDAW') and re.match(r'B1[45],\d', ops):
            tab[l] = form(mn + 'L', unit, ('X',))      # B14/B15 + ucst15
            continue
        if mn in SPECIAL or (mn in ('EXT', 'EXTU', 'SET', 'CLR') and ops.count(',') == 3):
            tab[l] = form(mn if ops.count(',') != 3 else mn + 'K', unit, ('X',))
            continue
        mn25 = split_mn(t25)[0] if not t25.startswith('.word') else None
        signed = (mn25 is not None and mn25 != mn) or bool(re.search(r'(^|,)\s*-\d', split_mn(t25)[2] if mn25 else ''))
        if mn in ('MV', 'NEG', 'ZERO', 'NOT', 'SWAP2'):
            # alias picked by dis6x for these field values; recover the base form from src1=25
            mn, unit, ops = split_mn(t25)
            s1 = 25
            signed = bool(re.search(r'-\d', ops)) or None
        k = operands(ops, s1=s1, signed=signed, side=l & 1)
        if '?' in k:
            problems.append((space, hex(l << 1), t, t25))
        tab[l] = form(mn, unit, k)
    tables[space] = tab

EXTRA = ['ADDABL', 'ADDAHL', 'ADDAWL', 'EXTK', 'EXTUK', 'SETK', 'CLRK']
mns = sorted(set(f[0] for f in form_list) - {'INVALID'} | set(EXTRA))
outdir = sys.argv[1] if len(sys.argv) > 1 else '../../qemu-machine/src'
with open(outdir + '/c674x_mn.h', 'w') as f:
    f.write('/* Generated by emu/c6x/gen_dec32.py from dis6x probes. Do not edit. */\n')
    f.write(''.join(f'X({m})\n' for m in mns))
with open(outdir + '/c674x_dec32.h', 'w') as f:
    f.write('/* Generated by emu/c6x/gen_dec32.py from dis6x probes (TI C6000 CGT 8.5.0).\n'
            ' * c6x_dec32_*: word bits 12..1 -> form index, or 0x8000 | unary subtable\n'
            ' * (indexed by the src1 field). Do not edit. */\n')
    f.write('static const C6xForm c6x_forms[] = {\n')
    for mn, unit, kinds in form_list:
        xs1 = 'XS1' in kinds
        kinds = [k for k in kinds if k != 'XS1']
        ks = ', '.join('K_' + k for k in kinds) or '0'
        f.write(f'    {{ MN_{mn}, U_{ {"L":"L","S":"S","M":"M","D":"D"}.get(unit,"N") }, {len(kinds)}, {{ {ks} }}, {int(xs1)} }},\n')
    f.write('};\n\n')
    for space in ('cond', 'nocond'):
        f.write(f'static const uint16_t c6x_dec32_{space}[4096] = {{\n')
        tab = tables[space]
        for i in range(0, 4096, 16):
            f.write('    ' + ', '.join(f'0x{v:04x}' for v in tab[i:i + 16]) + ',\n')
        f.write('};\n\n')
    f.write(f'static const uint16_t c6x_unary[{len(unary)}][32] = {{\n')
    for sub in unary:
        f.write('    { ' + ', '.join(str(v) for v in sub) + ' },\n')
    f.write('};\n')
print(sum('XS1' in f[2] for f in form_list), 'forms cross src1:',
      sorted(set(f[0] for f in form_list if 'XS1' in f[2])))
print(len(form_list), 'forms,', len(unary), 'unary subtables,', len(mns), 'mnemonics')
for p in problems[:40]:
    print('PROBLEM', p)
print(len(problems), 'problems')
