#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare a QEMU -d cpu log (one insn per TB) with web/tests/boottrace output; print the first difference."""
import re, sys, subprocess
RE_R = re.compile(r'R(\d\d)=([0-9a-f]{8})'); RE_PSR = re.compile(r'PSR=([0-9a-f]{8})')
def qrows(path, limit):
    cur, last = {}, None
    for line in open(path):
        for m in RE_R.finditer(line):
            cur[int(m.group(1))] = int(m.group(2), 16)
        m = RE_PSR.search(line)
        if m and len(cur) == 16:
            row = [cur[15]] + [cur[i] for i in range(15)] + [int(m.group(1), 16)]
            cur = {}
            if row != last:
                yield row
                last = row
                limit -= 1
                if not limit: return
log, runner, flash, n = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
p = subprocess.Popen([runner, flash, str(n)], stdout=subprocess.PIPE, text=True)
names = ['pc'] + [f'r{i}' for i in range(15)] + ['psr']
prev = None
for i, q in enumerate(qrows(log, n)):
    o = [int(x, 16) for x in p.stdout.readline().split()]
    if q != o:
        print(f'row {i}: first difference (previous pc {prev[0]:#x})' if prev else f'row {i}')
        for j, (a, b) in enumerate(zip(q, o)):
            if a != b: print(f'  {names[j]}: qemu {a:08x} ours {b:08x}')
        break
    prev = q
else:
    print(f'{i + 1} rows identical')
p.kill()
