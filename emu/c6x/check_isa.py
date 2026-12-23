#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Cross-check this project's C674x decode tables against YOUR OWN TI dis6x.

    CGT=/path/to/ti-cgt-c6000_8.5.0.LTS emu/c6x/check_isa.py [--keep]

Probes dis6x for every 32-bit opcode pattern (probe32.py), builds tables from its answers
(gen_dec32.py) in emu/build/c6x/ti/, and compares them with qemu-machine/src/c674x_dec32.h
(made by gen_isa.py from emu/c6x/isa/c674x_opcodes.txt) for every opcode pattern and src1
value: mnemonic, unit, operand kinds and cross path. The only differences allowed are the
encodings our table leaves out on purpose (instructions not in SPRUFE8B, listed in
c674x_opcodes.txt). Nothing generated here is distributed; emu/build/ is not tracked.
"""
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
NOT_DECODED = {'EFSW', 'EFSDW', 'EFCMD', 'EFRW', 'EFRDW', 'LL', 'SL', 'CMTL', 'STWP',
               'DDBG', 'EDBG', 'MARK', 'SWBP'}


def load(d):
    h = open(os.path.join(d, 'c674x_dec32.h')).read()
    forms = []
    body = h[h.index('c6x_forms[]'):h.index('};')]
    for m in re.finditer(r'\{ MN_(\w+), U_(\w), (\d+), \{ ([^}]*) \}, (\d) \}', body):
        ks = tuple(k.strip() for k in m.group(4).split(',') if k.strip() != '0')
        forms.append((m.group(1), m.group(2), ks, int(m.group(5))))
    tabs = {}
    for sp in ('cond', 'nocond'):
        b = h[h.index(f'c6x_dec32_{sp}['):]
        b = b[b.index('{') + 1:b.index('}')]
        tabs[sp] = [int(x, 16) for x in re.findall(r'0x[0-9a-f]+', b)]
    b = h[h.index('c6x_unary['):]
    b = b[b.index('{') + 1:b.rindex('};')]
    un = [[int(x) for x in re.findall(r'\d+', r)] for r in re.findall(r'\{([^}]*)\}', b)]
    out = {}
    for sp, t in tabs.items():
        for low, e in enumerate(t):
            for s1 in range(32):
                f = un[e & 0x7fff][s1] if e & 0x8000 else e
                out[(sp, low, s1)] = forms[f] if f else None
    return out


def allowed(key, ref, own):
    sp, low, s1 = key
    w = low << 1
    if own is None and ref[0] in NOT_DECODED:
        return True
    # the RCPDP opfield (.S 0x2d) with an odd src1: a pair ADD of a later core
    if own is None and sp == 'cond' and (w >> 2) & 15 == 8 and (w >> 6) & 63 == 0x2d and s1 & 1:
        return True
    return False


def main():
    cgt = os.environ.get('CGT')
    if not cgt or not os.path.exists(os.path.join(cgt, 'bin', 'dis6x')):
        sys.exit('check_isa.py: set CGT to your TI C6000 code generation tools (with bin/dis6x)')
    work = os.path.join(ROOT, 'emu', 'build', 'c6x')
    ti = os.path.join(work, 'ti')
    os.makedirs(ti, exist_ok=True)
    env = dict(os.environ, PYTHONPATH=HERE)
    if '--keep' not in sys.argv or not os.path.exists(os.path.join(work, 'probe32.json')):
        subprocess.run([sys.executable, os.path.join(HERE, 'probe32.py')], cwd=work, env=env, check=True)
    subprocess.run([sys.executable, os.path.join(HERE, 'gen_dec32.py'), ti], cwd=work, env=env,
                   check=True, stdout=subprocess.DEVNULL)
    ref = load(ti)
    own = load(os.path.join(ROOT, 'qemu-machine', 'src'))
    same = ok = bad = 0
    for key in sorted(ref):
        r, o = ref[key], own[key]
        if r == o:
            same += 1
        elif r and allowed(key, r, o):
            ok += 1
        else:
            bad += 1
            if bad <= 20:
                print('DIFF', key[0], f'w[12:1]={key[1] << 1:#06x}', f'src1={key[2]}', 'dis6x:', r, 'ours:', o)
    print(f'{same + ok + bad} opcode patterns x src1: {same} identical, {ok} left out on purpose '
          f'(instructions not in SPRUFE8B), {bad} differ')
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
