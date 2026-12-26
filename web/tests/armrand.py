#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Random-instruction lock-step test of web/core (ARM926 interpreter) against qemu-system-arm.

Builds blobs of random ARMv5TE instructions (ARM and Thumb, data processing, multiplies, DSP
extensions, loads/stores around a buffer, LDM/STM, MSR/MRS), runs each on QEMU
(-M versatilepb -cpu arm926, one instruction per TB, -d cpu) and on web/tests/armtest, and compares
the register state before every instruction.

    web/tests/armrand.py --qemu PATH --runner PATH [--seeds 0-49] [--n 400]
"""
import argparse, os, random, re, struct, subprocess, sys, tempfile

BASE = 0x10000
BUF = 0x200000           # data buffer for loads/stores (r13 points here)


def rot_imm(v):
    """encode v as ARM rotated immediate or None"""
    for r in range(16):
        x = ((v << (2 * r)) | (v >> (32 - 2 * r))) & 0xffffffff if r else v
        if x < 256:
            return (r << 8) | x
    return None


def mov_sp_buf():
    return 0xE3A0D000 | rot_imm(BUF)          # mov sp, #BUF


def sbz(w):
    op = (w >> 21) & 15
    if not (w >> 25) & 1 and (w & 0x90) == 0x90:
        return w
    if op in (8, 9, 10, 11):
        w &= ~(15 << 12)
    if op in (13, 15):
        w &= ~(15 << 16)
    return w


def gen_arm(rng):
    out = []
    lo = lambda: rng.choice([0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14])
    any_ = lambda: rng.randrange(16)
    cond = lambda: rng.choice([0xE] * 6 + list(range(15)))
    k = rng.randrange(14)
    c = cond() << 28
    if k == 0:   # DP imm shift
        op = rng.randrange(16)
        s = rng.randrange(2) if op not in (8, 9, 10, 11) else 1
        out.append(sbz(c | (op << 21) | (s << 20) | (any_() << 16) | (lo() << 12) | (rng.randrange(32) << 7)
                   | (rng.randrange(4) << 5) | any_()))
    elif k == 1:  # DP reg shift
        op = rng.randrange(16)
        s = rng.randrange(2) if op not in (8, 9, 10, 11) else 1
        out.append(sbz(c | (op << 21) | (s << 20) | (lo() << 16) | (lo() << 12) | (lo() << 8)
                   | (rng.randrange(4) << 5) | 0x10 | lo()))
    elif k == 2:  # DP imm
        op = rng.randrange(16)
        s = rng.randrange(2) if op not in (8, 9, 10, 11) else 1
        out.append(sbz(c | (1 << 25) | (op << 21) | (s << 20) | (any_() << 16) | (lo() << 12) | rng.randrange(4096)))
    elif k == 3:  # MUL/MLA
        rd, rm = rng.sample([0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14], 2)
        acc = rng.randrange(2)
        out.append(c | (acc << 21) | (rng.randrange(2) << 20) | (rd << 16) | ((lo() if acc else 0) << 12)
                   | (lo() << 8) | 0x90 | rm)
    elif k == 4:  # long multiply
        hi, lo_, rm = rng.sample([0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14], 3)
        out.append(c | 0x00800090 | (rng.randrange(4) << 21) | (rng.randrange(2) << 20) | (hi << 16)
                   | (lo_ << 12) | (lo() << 8) | rm)
    elif k == 5:  # CLZ, Q*, DSP mul
        t = rng.randrange(3)
        if t == 0:
            out.append(c | 0x016f0f10 | (lo() << 12) | lo())
        elif t == 1:
            out.append(c | 0x01000050 | (rng.randrange(4) << 21) | (lo() << 16) | (lo() << 12) | lo())
        else:
            op = rng.randrange(4)
            hi, lo_ = rng.sample([0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14], 2)
            x = rng.randrange(4)
            if op == 3 or (op == 1 and x & 1):
                lo_ = 0                         # SMULxy / SMULWy: Rn field SBZ
            out.append(c | 0x01000080 | (op << 21) | (hi << 16) | (lo_ << 12) | (lo() << 8)
                       | (x << 5) | lo())
    elif k == 6:  # MRS / MSR flags
        if rng.randrange(2):
            out.append(c | 0x010f0000 | (lo() << 12))
        elif rng.randrange(2):
            out.append(c | 0x0128f000 | lo())
        else:
            out.append(c | 0x0328f000 | (2 << 8) | rng.randrange(256))
    elif k in (7, 8):  # LDR/STR(B) imm/reg around sp
        out.append(mov_sp_buf())
        p, u, w = rng.randrange(2), rng.randrange(2), rng.randrange(2)
        if not p:
            w = 0
        l, b = rng.randrange(2), rng.randrange(2)
        rd = rng.choice([0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14])
        imm = rng.randrange(4096) & (~0 if b else ~3)     # QEMU faults on unaligned with the MMU off
        out.append(c | (1 << 26) | (p << 24) | (u << 23) | (b << 22) | (w << 21) | (l << 20) | (13 << 16)
                   | (rd << 12) | imm)
    elif k == 9:  # halfword / signed / doubleword
        out.append(mov_sp_buf())
        p, u, w = rng.randrange(2), rng.randrange(2), rng.randrange(2)
        if not p:
            w = 0
        l = rng.randrange(2)
        sh = rng.choice([1, 2, 3])
        rd = rng.choice([0, 2, 4, 6, 8, 10]) if (not l and sh in (2, 3)) else rng.choice([0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14])
        imm = rng.randrange(256)
        if not l and sh in (2, 3):
            imm &= ~3
        elif sh != 2:
            imm &= ~1
        out.append(c | (p << 24) | (u << 23) | (1 << 22) | (w << 21) | (l << 20) | (13 << 16) | (rd << 12)
                   | ((imm >> 4) << 8) | 0x90 | (sh << 5) | (imm & 15))
    elif k == 10:  # LDM/STM
        out.append(mov_sp_buf())
        lst = rng.randrange(1, 0x10000) & ~((1 << 13) | (1 << 15))
        if not lst:
            lst = 1
        out.append(c | (4 << 25) | (rng.randrange(4) << 23) | (rng.randrange(2) << 21) | (rng.randrange(2) << 20)
                   | (13 << 16) | lst)
    elif k == 11:  # SWP
        out.append(mov_sp_buf())
        rd, rm = rng.sample([0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12], 2)
        out.append(c | 0x01000090 | (rng.randrange(2) << 22) | (13 << 16) | (rd << 12) | rm)
    else:  # plain AL DP to keep flags busy
        out.append(0xE0900000 | (lo() << 16) | (lo() << 12) | lo())
    return out


def gen_thumb(rng):
    lo = lambda: rng.randrange(8)
    k = rng.randrange(12)
    if k == 0:
        return [(rng.randrange(3) << 11) | (rng.randrange(32) << 6) | (lo() << 3) | lo()]
    if k == 1:
        return [0x1800 | (rng.randrange(4) << 9) | (lo() << 6) | (lo() << 3) | lo()]
    if k == 2:
        return [0x2000 | (rng.randrange(4) << 11) | (lo() << 8) | rng.randrange(256)]
    if k in (3, 4):
        return [0x4000 | (rng.randrange(16) << 6) | (lo() << 3) | lo()]
    if k == 5:  # hi regs add/cmp/mov, no pc dest
        op = rng.randrange(3)
        rd = rng.choice([0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14])
        rm = rng.choice([0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14, 15])
        if op == 1 and rd < 8 and rm < 8:
            rm = 8
        return [0x4400 | (op << 8) | ((rd & 8) << 4) | (rm << 3) | (rd & 7)]
    if k == 6:  # sp-relative load/store
        return [0x9000 | (rng.randrange(2) << 11) | (lo() << 8) | rng.randrange(256)]
    if k == 7:  # add rd, pc/sp
        return [0xA000 | (rng.randrange(2) << 11) | (lo() << 8) | rng.randrange(256)]
    if k == 8:  # push then pop the same list
        lst = rng.randrange(1, 256)
        return [0xB400 | (rng.randrange(2) << 8) | lst, 0xBC00 | lst]
    if k == 9:  # ldr pc-rel
        return [0x4800 | (lo() << 8) | rng.randrange(256)]
    if k == 10:  # load/store imm5 with base = r? sp copied into r7
        return [0x466F, 0x6000 | (rng.randrange(6) << 11) | (rng.randrange(32) << 6) | (7 << 3) | rng.randrange(7)]
    return [0xB000 | (rng.randrange(2) << 7) | rng.randrange(16)]


def build(seed, n):
    rng = random.Random(seed)
    w = []
    # init: r12 -> data, ldm r0-r11,r14, ldr r12, b over
    w += [0xE28FC008,             # add r12, pc, #8  -> BASE+16
          0xE89C4FFF,             # ldmia r12, {r0-r11, r14}
          0xE59CC034,             # ldr r12, [r12, #52]
          0xEA00000D]             # b +13 words (over 14 data words)
    regs = [rng.getrandbits(32) if rng.randrange(3) else rng.choice([0, 1, 0x7fffffff, 0x80000000, 0xffffffff, 31, 32, 33])
            for _ in range(14)]
    w += regs
    w.append(0xE328F000 | (2 << 8) | (rng.randrange(16) << 4) | 0)    # msr cpsr_f
    thumb = seed % 3 == 2
    if thumb:
        w.append(mov_sp_buf())
        # blx to the next word (+4): H=0, offset 0 -> target = pc+8 = next+4
        w.append(0xFA000000)
        w.append(0xE1A00000)      # skipped
        h = []
        for _ in range(n):
            h += gen_thumb(rng)
        if len(h) % 2:
            h.append(0x46C0)      # nop: bx pc must sit on a word boundary
        h += [0x4778, 0x46C0]     # bx pc -> ARM at its address + 4
        # bx pc at halfword index i: target = (addr+4)&~3
        hb = b''.join(struct.pack('<H', x) for x in h)
        while len(hb) % 4:
            hb += struct.pack('<H', 0x46C0)
        blob_mid = hb
    else:
        a = []
        for _ in range(n):
            a += gen_arm(rng)
        blob_mid = b''.join(struct.pack('<I', x) for x in a)
    head = b''.join(struct.pack('<I', x) for x in w)
    body = head + blob_mid
    if thumb:
        # bx pc from thumb: the target is (addr of bx + 4) & ~3; pad with ARM nops after
        body += struct.pack('<I', 0xE1A00000) * 2
    end = BASE + len(body)
    tail = [0xE3A00018, 0xE59F1000, 0xEF123456, 0x00020026]
    body += b''.join(struct.pack('<I', x) for x in tail)
    return body, end


RE_R = re.compile(r'R(\d\d)=([0-9a-f]{8})')
RE_PSR = re.compile(r'PSR=([0-9a-f]{8})')


def qemu_trace(qemu, blob_path, end, tmp):
    log = os.path.join(tmp, 'q.log')
    cmd = [qemu, '-M', 'versatilepb', '-cpu', 'arm926', '-m', '64M', '-nographic', '-monitor', 'none',
           '-serial', 'none', '-semihosting', '-device', f'loader,file={blob_path},addr={BASE:#x}',
           '-device', f'loader,addr={BASE:#x},cpu-num=0', '-accel', 'tcg,one-insn-per-tb=on',
           '-d', 'cpu,nochain', '-D', log]
    try:
        subprocess.run(cmd, timeout=4, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    except subprocess.TimeoutExpired:
        pass
    rows, cur = [], {}
    for line in open(log):
        for m in RE_R.finditer(line):
            cur[int(m.group(1))] = int(m.group(2), 16)
        m = RE_PSR.search(line)
        if m and len(cur) == 16:
            row = [cur[15]] + [cur[i] for i in range(15)] + [int(m.group(1), 16)]
            if not rows or rows[-1] != row:          # a TB can be logged twice (re-translation)
                rows.append(row)
            cur = {}
            if row[0] == end:
                break
    # QEMU logs the state at each TB start; the first is the reset/loader state (pc=BASE)
    return rows


def our_trace(runner, blob_path, end):
    out = subprocess.run([runner, blob_path, hex(end), '200000'], capture_output=True, text=True, timeout=30).stdout
    rows = [[int(x, 16) for x in l.split()] for l in out.splitlines() if l.strip()]
    return rows + [[end]]


def mask_psr(row):
    return row[:16] + [row[16] & 0xf80001ff] if len(row) > 16 else row


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--qemu', required=True)
    ap.add_argument('--runner', required=True)
    ap.add_argument('--seeds', default='0-29')
    ap.add_argument('--n', type=int, default=300)
    ap.add_argument('-v', action='store_true')
    a = ap.parse_args()
    lo, _, hi = a.seeds.partition('-')
    seeds = range(int(lo), int(hi or lo) + 1)
    fails = 0
    total = 0
    with tempfile.TemporaryDirectory() as tmp:
        for seed in seeds:
            blob, end = build(seed, a.n)
            bp = os.path.join(tmp, 'b.bin')
            open(bp, 'wb').write(blob)
            q = qemu_trace(a.qemu, bp, end, tmp)
            o = our_trace(a.runner, bp, end)
            bad = None
            for i, (x, y) in enumerate(zip(q, o)):
                if x[0] == end and y[0] == end:
                    break
                if mask_psr(x) != mask_psr(y):
                    bad = i
                    break
            total += min(len(q), len(o))
            if bad is None and q and q[-1][0] != end:
                bad = len(q) - 1
            if bad is not None:
                fails += 1
                pc = q[bad][0] if bad < len(q) else o[bad][0]
                insn_pc = (q[bad - 1][0] if bad else pc)
                off = insn_pc - BASE
                insn = struct.unpack_from('<I' if not (q[bad - 1][16] & 0x20) else '<H', blob, off)[0] if 0 <= off < len(blob) else None
                print(f'seed {seed}: differs before row {bad}, after insn at {insn_pc:#x}: '
                      f'{insn:#x}' if insn is not None else f'seed {seed}: differs at row {bad}')
                names = ['pc'] + [f'r{i}' for i in range(15)] + ['psr']
                if bad < len(q) and bad < len(o):
                    for j, (x, y) in enumerate(zip(q[bad], o[bad])):
                        if x != y:
                            print(f'   {names[j]}: qemu {x:08x}  ours {y:08x}')
                else:
                    print(f'   lengths qemu {len(q)} ours {len(o)}')
            elif a.v:
                print(f'seed {seed}: ok ({len(q)} rows)')
    print(f'{len(seeds) - fails}/{len(seeds)} blobs identical, {total} instruction states compared')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
