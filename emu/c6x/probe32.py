#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Probe dis6x for every 32-bit opcode pattern (bits 12..1) -> mnemonic. Writes probe32.json."""
import json
from oracle import disasm

def run(words):
    pk=[]; idx=[]
    for i,w in enumerate(words):
        if len(pk)%8==7: pk.append(0)
        idx.append(len(pk)*4); pk.append(w)
    pk += [0]*(-len(pk)%8)
    d=disasm(pk)
    return [d.get(a,('','?'))[1] for a in idx]

def word(low, top=0, dst=12, src2=10, src1=7):
    return (top<<28)|(dst<<23)|(src2<<18)|(src1<<13)|(low<<1)

res={}
import os
lows=list(range(4096))
for name,top in (('cond',0),('nocond',1)):
    res[name]=dict(zip(lows, run([word(l,top) for l in lows])))
# src1 sweep (unary forms, nop-class, etc.)
ws=[word(l,0,src1=s1) for l in lows for s1 in range(32)]
out=run(ws)
res['src1']={l: out[l*32:(l+1)*32] for l in lows}
json.dump(res,open('probe32.json','w'))
print('done')

# second pass: src1 = 6 (even, so register-pair sources decode)
res=json.load(open('probe32.json'))
for name,top in (('cond6',0),('nocond6',1)):
    res[name]=dict(zip(map(str,lows), run([word(l,top,src1=6) for l in lows])))
ws=[word(l,1,src1=s1) for l in lows for s1 in range(32)]
out=run(ws)
res['src1_nocond']={str(l): out[l*32:(l+1)*32] for l in lows}
json.dump(res,open('probe32.json','w'))

res=json.load(open('probe32.json'))
for name,top in (('cond25',0),('nocond25',1)):
    res[name]=dict(zip(map(str,lows), run([word(l,top,src1=25) for l in lows])))
json.dump(res,open('probe32.json','w'))
