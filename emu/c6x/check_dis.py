#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compare the emulator's C674x decoder (c6xdis) with TI's dis6x on a raw image.

    check_dis.py FILE BASE [--c6xdis PATH] [--show N]
"""
import os, re, subprocess, sys, tempfile, collections
sys.path.insert(0, os.path.dirname(__file__))
from oracle import make_elf, DIS6X

LINE = re.compile(r'^([0-9a-f]{8})\s+([0-9a-f]{4,8})\s(.*)$')
COND = re.compile(r'^\[([ !])([AB]\d)\]\s*')

def parse(text):
    t = text.strip()
    par = t.startswith('||')
    t = t.lstrip('|').lstrip('^').strip()
    cond = ''
    m = COND.match(t)
    if m:
        cond = m.group(1) + m.group(2)
        t = t[m.end():]
    p = t.split(None, 1)
    if not p:
        return None
    mn = p[0]
    ops = p[1].strip() if len(p) > 1 else ''
    return cond, mn, ops

def num(tok):
    try:
        return int(tok, 0)
    except ValueError:
        return None

def toks(ops):
    out = []
    for t in re.split(r',(?![^\[\(]*[\]\)])', ops) if ops else []:
        t = t.strip()
        v = num(t)
        out.append(v if v is not None else re.sub(r'(?<![\w])0x[0-9a-f]+|\b\d+\b',
                                                   lambda m: str(int(m.group(0), 0)), t))
    return out

def canon(cond, mn, ops):
    base, _, unit = mn.partition('.')
    unit = re.sub(r'T[12]$', '', unit) if not base.startswith(('LD', 'ST', 'PLD')) else unit
    t = toks(ops)
    alias = None
    if base == 'MV':
        base, t, alias = 'ADD', t[:1] + [0] + t[1:], 1
    elif base == 'NEG':
        base, t, alias = 'SUB', [0] + t, 1
    elif base == 'SUB' and len(t) == 3 and t[0] == t[1] and not isinstance(t[0], int):
        base, t = 'ZERO', t[2:]
    elif base == 'NOT':
        base, t, alias = 'XOR', [-1] + t, 1
    elif base == 'SWAP2':
        base, t, alias = 'PACKLH2', t[:1] * 2 + t[1:], 1
    elif base == 'SUB' and len(t) == 3 and isinstance(t[1], int) and not isinstance(t[0], int):
        base, t, alias = 'ADD', [-t[1], t[0], t[2]], 1
    if base == 'MV':
        alias = None
    if base in ('SPKERNEL', 'SPKERNELR'):
        t = []          # fstg/fcyc split depends on the loop's ii (dis6x tracks it)
    if base == 'NOP' and not t:
        t = [1]
    if base in ('ADD', 'OR') and len(t) == 3 and 0 in t[:2] and t.index(0) < 2:
        base, t = 'MV', [x for i, x in enumerate(t) if not (i < 2 and x == 0)][:2]
        alias = None
    if base in ('ADD', 'AND', 'OR', 'XOR', 'MPY', 'MPYH', 'SADD', 'CMPEQ', 'ADD2', 'MAX2',
                'MIN2', 'MPY32') and len(t) == 3:
        t = sorted(t[:2], key=str) + t[2:]
    t = [re.sub(r'\*\+(\w+)([\[\(])', r'*\1\2', x) if isinstance(x, str) else x for x in t]
    if base in ('MVKH', 'MVKLH'):
        t = [x & 0xffff0000 if isinstance(x, int) else x for x in t]
    if base in ('MVK', 'ADDK', 'ADD', 'SUB', 'AND', 'OR', 'XOR', 'CMPEQ', 'CMPGT', 'CMPLT',
                'ADDAB', 'ADDAH', 'ADDAW', 'ADDAD', 'MPY', 'MPYI', 'MPYID', 'MPYSU'):
        t = [((x + 2**31) % 2**32) - 2**31 if isinstance(x, int) else x for x in t]
    return cond, base, unit, t, alias

def same(a, b):
    if a[:3] != b[:3]:
        return False
    if a[3] == b[3]:
        return True
    if a[4] or b[4]:
        return sorted(map(str, a[3])) == sorted(map(str, b[3]))
    return False

C6XDIS = os.environ.get('C6XDIS', os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                                 '../build/c6x/c6xdis'))


def both(path, base, c6xdis=C6XDIS):
    """-> (ti {addr: text}, mine {addr: text}) for the raw image at path"""
    data = open(path, 'rb').read()
    with tempfile.TemporaryDirectory() as td:
        elf = os.path.join(td, 'x.elf')
        open(elf, 'wb').write(make_elf(data, base))
        subprocess.run([DIS6X, elf, os.path.join(td, 'x.dis')], check=True, capture_output=True)
        ti = {}
        for ln in open(os.path.join(td, 'x.dis')):
            m = LINE.match(ln.rstrip('\n'))
            if m:
                ti[int(m.group(1), 16)] = m.group(3)
    mine = {}
    out = subprocess.run([c6xdis, path, hex(base)], capture_output=True, text=True).stdout
    for ln in out.splitlines():
        a, p, t = ln.split(' ', 2)
        mine[int(a, 16)] = t
    return ti, mine


def differs(ti_text, my_text):
    """None if equal (or TI has no instruction there), else a category"""
    pt = parse(ti_text)
    if not pt or pt[1] == '.word' or pt[1].startswith(('.fphead', 'PLD', 'EF')):
        return None
    pm = parse(my_text) if my_text is not None else None
    if pm is None or pm[1] == '.word':
        return 'mine-invalid ' + pt[1]
    if not same(canon(*pt), canon(*pm)):
        return pt[1].split('.')[0]
    return None


def main():
    path, base = sys.argv[1], int(sys.argv[2], 0)
    c6xdis = C6XDIS
    show = 30
    if '--c6xdis' in sys.argv:
        c6xdis = sys.argv[sys.argv.index('--c6xdis') + 1]
    only = sys.argv[sys.argv.index('--only') + 1] if '--only' in sys.argv else None
    if '--show' in sys.argv:
        show = int(sys.argv[sys.argv.index('--show') + 1])
    ti, mine = both(path, base, c6xdis)
    bad = collections.Counter()
    shown = 0
    total = 0
    for a in sorted(ti):
        pt = parse(ti[a])
        if not pt or pt[1] == '.word' or pt[1].startswith('.fphead'):
            continue
        total += 1
        d = differs(ti[a], mine.get(a))
        if d:
            bad[d] += 1
            if shown < show and (not only or d == only):
                print(f'{a:08x}  TI: {ti[a].strip():50s}  me: {mine.get(a)}'); shown += 1
    print(f'{total} instructions, {sum(bad.values())} differ')
    for k, v in bad.most_common(40):
        print(f'  {v:6d} {k}')

if __name__ == '__main__':
    main()
