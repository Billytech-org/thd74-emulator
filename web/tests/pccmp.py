#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""First difference between a QEMU `-d exec,nochain` log (one insn per TB) and a PC-per-line trace of
thd7x-lite (THD7X_PCTRACE=1). Consecutive repeats are folded on both sides."""
import sys
def q(path):
    last = None
    for l in open(path):
        if l.startswith('Trace'):
            pc = int(l.split('/')[1], 16)
            if pc != last:
                yield pc
                last = pc
def o(path):
    last = None
    for l in open(path):
        pc = int(l, 16)
        if pc != last:
            yield pc
            last = pc
i, hist = 0, []
for a, b in zip(q(sys.argv[1]), o(sys.argv[2])):
    if a != b:
        print(f'diverge at {i}: qemu {a:08x} ours {b:08x}')
        print('previous', ' '.join(f'{x:08x}' for x in hist[-12:]))
        break
    hist.append(a)
    i += 1
else:
    print(f'identical for {i} PCs')
