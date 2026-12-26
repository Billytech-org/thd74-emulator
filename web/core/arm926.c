/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ARM926EJ-S interpreter (ARMv5TE, ARM and Thumb state; no Jazelle, no VFP).
 * See arm926.h. Own code of the TH-D7x emulator.
 */
#include "arm926.h"
#include <string.h>
#include <stdio.h>

#define CPSR_N (1u << 31)
#define CPSR_Z (1u << 30)
#define CPSR_C (1u << 29)
#define CPSR_V (1u << 28)
#define CPSR_Q (1u << 27)
#define CPSR_A (1u << 8)
#define CPSR_I (1u << 7)
#define CPSR_F (1u << 6)
#define CPSR_T (1u << 5)

#define ARM_MIDR 0x41069265u
#define ARM_CTR  0x01dd20d2u
#define ARM_RESET_SCTLR 0x00090078u

/* per-instruction context */
static uint32_t g_npc;          /* address of the next instruction */
static uint32_t g_pc;           /* address of this instruction */

static inline uint32_t ror32(uint32_t v, unsigned s) { s &= 31; return s ? (v >> s) | (v << (32 - s)) : v; }

static inline int bank_of(uint32_t mode)
{
    switch (mode & 0x1f) {
    case ARM_MODE_FIQ: return 1;
    case ARM_MODE_IRQ: return 2;
    case ARM_MODE_SVC: return 3;
    case ARM_MODE_ABT: return 4;
    case ARM_MODE_UND: return 5;
    default: return 0;
    }
}

static inline int is_user(ArmCpu *c) { return (c->cpsr & 0x1f) == ARM_MODE_USR; }

/* ---------------------------------------------------------------- modes */

static void switch_bank(ArmCpu *c, uint32_t oldmode, uint32_t newmode)
{
    int ob = bank_of(oldmode), nb = bank_of(newmode);
    if (ob == nb)
        return;
    c->bank_r13[ob] = c->r[13];
    c->bank_r14[ob] = c->r[14];
    c->bank_spsr[ob] = c->spsr;
    if (ob == 1) {
        memcpy(c->fiq_r8_12, &c->r[8], 20);
        memcpy(&c->r[8], c->usr_r8_12, 20);
    } else if (nb == 1) {
        memcpy(c->usr_r8_12, &c->r[8], 20);
        memcpy(&c->r[8], c->fiq_r8_12, 20);
    }
    c->r[13] = c->bank_r13[nb];
    c->r[14] = c->bank_r14[nb];
    c->spsr = c->bank_spsr[nb];
}

static void cpsr_write(ArmCpu *c, uint32_t v)
{
    uint32_t old = c->cpsr;
    if ((old ^ v) & 0x1f) {
        switch_bank(c, old, v);
        if (((old & 0x1f) == ARM_MODE_USR) != ((v & 0x1f) == ARM_MODE_USR))
            c->fetch_tag = 0;
    }
    c->cpsr = v;
    c->pending = 1;
}

uint32_t arm_get_reg(ArmCpu *c, int mode, int n)
{
    int cb = bank_of(c->cpsr), b = bank_of(mode);
    if (cb == b || n < 8 || n == 15)
        return c->r[n];
    if (n < 13) {
        if (b == 1) return c->fiq_r8_12[n - 8];
        if (cb == 1) return c->usr_r8_12[n - 8];
        return c->r[n];
    }
    return n == 13 ? c->bank_r13[b] : c->bank_r14[b];
}

/* user-bank register access for LDM/STM ^ */
static uint32_t user_reg(ArmCpu *c, int n)
{
    return arm_get_reg(c, ARM_MODE_USR, n);
}

static void set_user_reg(ArmCpu *c, int n, uint32_t v)
{
    int cb = bank_of(c->cpsr);
    if (cb == 0 || n < 8 || n == 15) { c->r[n] = v; return; }
    if (n < 13) {
        if (cb == 1) c->usr_r8_12[n - 8] = v; else c->r[n] = v;
        return;
    }
    if (n == 13) c->bank_r13[0] = v; else c->bank_r14[0] = v;
}

/* ---------------------------------------------------------------- MMU */

void arm_tlb_flush(ArmCpu *c)
{
    memset(c->tlb, 0, sizeof(c->tlb));
    c->fetch_tag = 0;
}

static uint32_t phys_read32(ArmCpu *c, uint32_t pa)
{
    uint8_t *h = c->pmap_r[pa >> ARM_PAGE_BITS];
    uint32_t v;
    if (h) { memcpy(&v, h + (pa & 0xffc), 4); return v; }
    return c->bus.read(c->bus.opaque, pa & ~3u, 4);
}

static int ap_ok(ArmCpu *c, unsigned ap, int write, int user)
{
    switch (ap) {
    case 0: {
        int s = (c->sctlr >> 8) & 1, r = (c->sctlr >> 9) & 1;
        if (write) return 0;
        if (s && !r) return !user;
        if (r && !s) return 1;
        return 0;
    }
    case 1: return !user;
    case 2: return !user || !write;
    default: return 1;
    }
}

/* returns 0 or FSR (domain << 4 | status); *uniform: whole 4 KiB page has the same mapping and rights */
static uint32_t mmu_walk(ArmCpu *c, uint32_t va, int write, int user, uint32_t *pa, int *uniform)
{
    uint32_t l1 = phys_read32(c, (c->ttbr & 0xffffc000u) | ((va >> 20) << 2));
    uint32_t dom = (l1 >> 5) & 15, dacr, ap, l2;
    int section = 0;
    *uniform = 1;
    switch (l1 & 3) {
    case 0:
        return (dom << 4) | 0x5;
    case 2:
        section = 1;
        *pa = (l1 & 0xfff00000u) | (va & 0x000fffffu);
        ap = (l1 >> 10) & 3;
        break;
    case 1:
        l2 = phys_read32(c, (l1 & 0xfffffc00u) | ((va >> 10) & 0x3fc));
        goto second;
    default:
        l2 = phys_read32(c, (l1 & 0xfffff000u) | ((va >> 8) & 0xffc));
    second:
        switch (l2 & 3) {
        case 0:
            return (dom << 4) | 0x7;
        case 1:  /* large 64K */
            *pa = (l2 & 0xffff0000u) | (va & 0xffff);
            ap = (l2 >> (4 + ((va >> 13) & 6))) & 3;
            break;
        case 2:  /* small 4K */
            *pa = (l2 & 0xfffff000u) | (va & 0xfff);
            ap = (l2 >> (4 + ((va >> 9) & 6))) & 3;
            if (((l2 >> 4) & 0xff) != ((l2 >> 4) & 3) * 0x55u)
                *uniform = 0;
            break;
        default: /* tiny 1K: only in fine tables */
            if ((l1 & 3) == 1)
                return (dom << 4) | 0x7;
            *pa = (l2 & 0xfffffc00u) | (va & 0x3ff);
            ap = (l2 >> 4) & 3;
            *uniform = 0;
            break;
        }
        break;
    }
    dacr = (c->dacr >> (dom * 2)) & 3;
    if (dacr == 0 || dacr == 2)
        return (dom << 4) | (section ? 0x9 : 0xB);
    if (dacr == 1 && !ap_ok(c, ap, write, user))
        return (dom << 4) | (section ? 0xD : 0xF);
    return 0;
}

int arm_virt_to_phys(ArmCpu *c, uint32_t va, uint32_t *pa)
{
    int u;
    if (va < 0x02000000u) va |= c->fcse;
    if (!(c->sctlr & 1)) { *pa = va; return 1; }
    return mmu_walk(c, va, 0, 0, pa, &u) == 0;
}

/* kind: 0 read, 1 write, 2 exec. Returns the TLB entry or NULL on fault (exception state set). */
static ArmTlbEntry *tlb_fill(ArmCpu *c, uint32_t va, int kind, int user, ArmTlbEntry *e, ArmTlbEntry *tmp)
{
    uint32_t pa, fsr;
    int uniform = 1;
    if (!(c->sctlr & 1)) {
        pa = va;
    } else {
        fsr = mmu_walk(c, va, kind == 1, user, &pa, &uniform);
        if (fsr) {
            c->exc = kind == 2 ? 2 : 1;
            if (kind == 2) {
                c->ifsr = fsr;
            } else {
                c->dfsr = fsr;
                c->far = va;
            }
            return NULL;
        }
    }
    if (!uniform)
        e = tmp;
    e->tag = (va & ~0xfffu) | 1;
    e->pa = pa & ~0xfffu;
    e->host = (kind == 1 ? c->pmap_w : c->pmap_r)[pa >> ARM_PAGE_BITS];
    return e;
}

static inline ArmTlbEntry *tlb_get(ArmCpu *c, uint32_t va, int kind, int user, ArmTlbEntry *tmp)
{
    ArmTlbEntry *e = &c->tlb[user][kind][(va >> 12) & (ARM_TLB_SIZE - 1)];
    if (e->tag == ((va & ~0xfffu) | 1))
        return e;
    return tlb_fill(c, va, kind, user, e, tmp);
}

static inline uint32_t fcse(ArmCpu *c, uint32_t va)
{
    return va < 0x02000000u ? va | c->fcse : va;
}

/* QEMU semantics: plain accesses may be unaligned unless SCTLR.A is set or the MMU is off
 * (memory is Device then); LDM/STM/SWP/LDRD/STRD always need alignment (force=1). */
static int align_fault_f(ArmCpu *c, uint32_t va, int size, int force)
{
    if ((va & (size - 1)) && (force || (c->sctlr & 2) || !(c->sctlr & 1))) {
        c->exc = 1;
        c->dfsr = 0x1;
        c->far = va;
        return 1;
    }
    return 0;
}
#define align_fault(c, va, size) align_fault_f(c, va, size, 0)

static uint32_t rd(ArmCpu *c, uint32_t va, int size, int user)
{
    ArmTlbEntry tmp, *e;
    uint32_t v;
    va = fcse(c, va);
    if (align_fault(c, va, size))
        return 0;
    if ((va & 0xfff) + size > 0x1000) {      /* page-crossing: byte-wise */
        int i;
        for (v = 0, i = 0; i < size && !c->exc; i++)
            v |= rd(c, va + i, 1, user) << (8 * i);
        return c->exc ? 0 : v;
    }
    e = tlb_get(c, va, 0, user, &tmp);
    if (!e)
        return 0;
    if (e->host) {
        uint8_t *p = e->host + (va & 0xfff);
        if (size == 4) { memcpy(&v, p, 4); return v; }
        if (size == 2) { uint16_t h; memcpy(&h, p, 2); return h; }
        return *p;
    }
    return c->bus.read(c->bus.opaque, e->pa | (va & 0xfff), size);
}

static void wr(ArmCpu *c, uint32_t va, uint32_t v, int size, int user)
{
    ArmTlbEntry tmp, *e;
    va = fcse(c, va);
    if (align_fault(c, va, size))
        return;
    if ((va & 0xfff) + size > 0x1000) {
        int i;
        for (i = 0; i < size && !c->exc; i++)
            wr(c, va + i, (v >> (8 * i)) & 0xff, 1, user);
        return;
    }
    e = tlb_get(c, va, 1, user, &tmp);
    if (!e)
        return;
    if (e->host) {
        uint8_t *p = e->host + (va & 0xfff);
        if (size == 4) memcpy(p, &v, 4);
        else if (size == 2) { uint16_t h = v; memcpy(p, &h, 2); }
        else *p = v;
        return;
    }
    c->bus.write(c->bus.opaque, e->pa | (va & 0xfff), v, size);
}

/* QEMU does not rotate unaligned LDR on v5: a plain unaligned access (or an alignment fault) */
static inline uint32_t ld32(ArmCpu *c, uint32_t a, int u) { return rd(c, a, 4, u); }
static inline void st32(ArmCpu *c, uint32_t a, uint32_t v, int u) { wr(c, a, v, 4, u); }

/* instruction fetch; returns 0 on prefetch abort */
static int fetch(ArmCpu *c, uint32_t pc, uint32_t *insn, int size)
{
    uint32_t va = fcse(c, pc);
    int user = is_user(c);
    if (c->fetch_tag != ((va & ~0xfffu) | 1)) {
        ArmTlbEntry tmp, *e = tlb_get(c, va, 2, user, &tmp);
        if (!e) {
            return 0;
        }
        c->fetch_tag = e == &tmp ? 0 : e->tag;
        c->fetch_host = e->host;
        c->fetch_pa = e->pa;
        if (e == &tmp) {   /* non-uniform page: fetch through it once */
            if (e->host) {
                if (size == 4) memcpy(insn, e->host + (va & 0xfff), 4);
                else { uint16_t h; memcpy(&h, e->host + (va & 0xfff), 2); *insn = h; }
            } else {
                *insn = c->bus.read(c->bus.opaque, e->pa | (va & 0xfff), size);
            }
            return 1;
        }
    }
    if (c->fetch_host) {
        if (size == 4) memcpy(insn, c->fetch_host + (va & 0xfff), 4);
        else { uint16_t h; memcpy(&h, c->fetch_host + (va & 0xfff), 2); *insn = h; }
    } else {
        *insn = c->bus.read(c->bus.opaque, c->fetch_pa | (va & 0xfff), size);
    }
    return 1;
}

/* ---------------------------------------------------------------- exceptions */

/* mask bits as QEMU: UND/SVC set I; aborts and IRQ set A|I; FIQ A|I|F */
static void take_exception(ArmCpu *c, uint32_t mode, uint32_t off, uint32_t lr, int fiq)
{
    uint32_t old = c->cpsr;
    uint32_t n = (old & ~(0x1fu | CPSR_T)) | mode | CPSR_I | (fiq ? CPSR_F : 0)
                 | ((mode == ARM_MODE_UND || mode == ARM_MODE_SVC) ? 0 : CPSR_A);
    cpsr_write(c, n);
    c->spsr = old;
    c->r[14] = lr;
    g_npc = ((c->sctlr & (1u << 13)) ? 0xffff0000u : 0) + off;
    c->halted = 0;
}

void arm_set_irq(ArmCpu *c, int level) { c->irq_line = level; c->pending = 1; }
void arm_set_fiq(ArmCpu *c, int level) { c->fiq_line = level; c->pending = 1; }

static void undef(ArmCpu *c, uint32_t insn)
{
    int t = (c->cpsr & CPSR_T) != 0;
    if (c->undef_hook)
        c->undef_hook(c, insn, g_pc);
    take_exception(c, ARM_MODE_UND, 0x04, g_pc + (t ? 2 : 4), 0);
}

/* ---------------------------------------------------------------- helpers */

static inline void set_nz(ArmCpu *c, uint32_t r)
{
    c->cpsr = (c->cpsr & ~(CPSR_N | CPSR_Z)) | (r & CPSR_N) | (r ? 0 : CPSR_Z);
}

static inline void set_nzcv(ArmCpu *c, uint32_t r, int cf, int vf)
{
    c->cpsr = (c->cpsr & 0x0fffffffu) | (r & CPSR_N) | (r ? 0 : CPSR_Z) | (cf ? CPSR_C : 0) | (vf ? CPSR_V : 0);
}

static inline uint32_t add_flags(ArmCpu *c, uint32_t a, uint32_t b, uint32_t cin, int s)
{
    uint64_t r = (uint64_t)a + b + cin;
    uint32_t res = (uint32_t)r;
    if (s)
        set_nzcv(c, res, (r >> 32) & 1, ((a ^ ~b) & (a ^ res)) >> 31);
    return res;
}

static inline int cond_pass(uint32_t cpsr, unsigned cond)
{
    int n = cpsr >> 31, z = (cpsr >> 30) & 1, cf = (cpsr >> 29) & 1, v = (cpsr >> 28) & 1;
    switch (cond) {
    case 0: return z;
    case 1: return !z;
    case 2: return cf;
    case 3: return !cf;
    case 4: return n;
    case 5: return !n;
    case 6: return v;
    case 7: return !v;
    case 8: return cf && !z;
    case 9: return !cf || z;
    case 10: return n == v;
    case 11: return n != v;
    case 12: return !z && n == v;
    case 13: return z || n != v;
    default: return 1;
    }
}

static inline uint32_t reg(ArmCpu *c, int n) { return c->r[n]; }

/* write a register; PC writes branch (no interworking) */
static inline void setr(ArmCpu *c, int n, uint32_t v)
{
    if (n == 15)
        g_npc = v & ((c->cpsr & CPSR_T) ? ~1u : ~3u);
    else
        c->r[n] = v;
}

/* write from a load: v5T interworking on PC */
static inline void setr_load(ArmCpu *c, int n, uint32_t v)
{
    if (n == 15) {
        if (v & 1) { c->cpsr |= CPSR_T; g_npc = v & ~1u; }
        else { c->cpsr &= ~CPSR_T; g_npc = v & ~3u; }
    } else {
        c->r[n] = v;
    }
}

static inline void bx(ArmCpu *c, uint32_t v)
{
    setr_load(c, 15, v);
}

static inline int32_t sat_add(ArmCpu *c, int32_t a, int32_t b)
{
    int64_t r = (int64_t)a + b;
    if (r > 0x7fffffff) { c->cpsr |= CPSR_Q; return 0x7fffffff; }
    if (r < -0x7fffffffll - 1) { c->cpsr |= CPSR_Q; return (int32_t)0x80000000; }
    return (int32_t)r;
}

static inline int32_t sat_sub(ArmCpu *c, int32_t a, int32_t b)
{
    int64_t r = (int64_t)a - b;
    if (r > 0x7fffffff) { c->cpsr |= CPSR_Q; return 0x7fffffff; }
    if (r < -0x7fffffffll - 1) { c->cpsr |= CPSR_Q; return (int32_t)0x80000000; }
    return (int32_t)r;
}

/* shifter: returns operand, *co carry out */
static uint32_t shift_imm(ArmCpu *c, uint32_t v, unsigned type, unsigned amt, int *co)
{
    int cin = (c->cpsr >> 29) & 1;
    switch (type) {
    case 0:
        if (!amt) { *co = cin; return v; }
        *co = (v >> (32 - amt)) & 1; return v << amt;
    case 1:
        if (!amt) { *co = v >> 31; return 0; }
        *co = (v >> (amt - 1)) & 1; return v >> amt;
    case 2:
        if (!amt) { *co = v >> 31; return (uint32_t)((int32_t)v >> 31); }
        *co = (v >> (amt - 1)) & 1; return (uint32_t)((int32_t)v >> amt);
    default:
        if (!amt) { *co = v & 1; return (v >> 1) | ((uint32_t)cin << 31); }
        *co = (v >> (amt - 1)) & 1; return ror32(v, amt);
    }
}

static uint32_t shift_reg(ArmCpu *c, uint32_t v, unsigned type, unsigned amt, int *co)
{
    int cin = (c->cpsr >> 29) & 1;
    amt &= 0xff;
    if (!amt) { *co = cin; return v; }
    switch (type) {
    case 0:
        if (amt < 32) { *co = (v >> (32 - amt)) & 1; return v << amt; }
        *co = amt == 32 ? v & 1 : 0; return 0;
    case 1:
        if (amt < 32) { *co = (v >> (amt - 1)) & 1; return v >> amt; }
        *co = amt == 32 ? v >> 31 : 0; return 0;
    case 2:
        if (amt < 32) { *co = (v >> (amt - 1)) & 1; return (uint32_t)((int32_t)v >> amt); }
        *co = v >> 31; return (uint32_t)((int32_t)v >> 31);
    default:
        amt &= 31;
        if (!amt) { *co = v >> 31; return v; }
        *co = (v >> (amt - 1)) & 1; return ror32(v, amt);
    }
}

/* data processing core, shared by ARM and Thumb hi/ALU ops. returns 1 if rd written */
static void dp(ArmCpu *c, unsigned op, int s, int rdn, uint32_t a, uint32_t b, int sc)
{
    uint32_t r = 0;
    int cin = (c->cpsr >> 29) & 1;
    int logic = 0, write = 1;
    switch (op) {
    case 0x0: r = a & b; logic = 1; break;
    case 0x1: r = a ^ b; logic = 1; break;
    case 0x2: r = add_flags(c, a, ~b, 1, s && rdn != 15); break;
    case 0x3: r = add_flags(c, b, ~a, 1, s && rdn != 15); break;
    case 0x4: r = add_flags(c, a, b, 0, s && rdn != 15); break;
    case 0x5: r = add_flags(c, a, b, cin, s && rdn != 15); break;
    case 0x6: r = add_flags(c, a, ~b, cin, s && rdn != 15); break;
    case 0x7: r = add_flags(c, b, ~a, cin, s && rdn != 15); break;
    case 0x8: r = a & b; logic = 1; write = 0; break;
    case 0x9: r = a ^ b; logic = 1; write = 0; break;
    case 0xA: add_flags(c, a, ~b, 1, 1); write = 0; break;
    case 0xB: add_flags(c, a, b, 0, 1); write = 0; break;
    case 0xC: r = a | b; logic = 1; break;
    case 0xD: r = b; logic = 1; break;
    case 0xE: r = a & ~b; logic = 1; break;
    default: r = ~b; logic = 1; break;
    }
    if (!write) {
        if (logic) {
            c->cpsr = (c->cpsr & ~(CPSR_N | CPSR_Z | CPSR_C)) | (r & CPSR_N) | (r ? 0 : CPSR_Z) | (sc ? CPSR_C : 0);
        }
        return;
    }
    if (rdn == 15) {
        if (s) {               /* exception return: CPSR = SPSR */
            uint32_t sp = c->spsr;
            if (bank_of(c->cpsr) != 0) {
                cpsr_write(c, sp);
            }
            g_npc = r & ((c->cpsr & CPSR_T) ? ~1u : ~3u);
        } else {
            setr(c, 15, r);
        }
        return;
    }
    if (s && logic)
        c->cpsr = (c->cpsr & ~(CPSR_N | CPSR_Z | CPSR_C)) | (r & CPSR_N) | (r ? 0 : CPSR_Z) | (sc ? CPSR_C : 0);
    c->r[rdn] = r;
}

/* ---------------------------------------------------------------- cp15 */

static int cp15(ArmCpu *c, uint32_t insn)
{
    int load = (insn >> 20) & 1, rdn = (insn >> 12) & 15;
    unsigned opc1 = (insn >> 21) & 7, crn = (insn >> 16) & 15, crm = insn & 15, opc2 = (insn >> 5) & 7;
    uint32_t v = 0, w = rdn == 15 ? g_pc + 8 : c->r[rdn];
    if (is_user(c))
        return 0;
    if (opc1 != 0 && !(crn == 0 && opc1 == 1) && crn != 15)
        return 0;
    switch (crn) {
    case 0:
        if (!load) return 1;
        if (opc1 == 1) v = 0;
        else if (crm == 0) v = opc2 == 1 ? ARM_CTR : ARM_MIDR;
        else return 0;
        break;
    case 1:
        if (crm || opc2) return 0;
        if (load) v = c->sctlr;
        else {
            if ((c->sctlr ^ w) & 0x307) arm_tlb_flush(c);
            c->sctlr = w;
            c->fetch_tag = 0;
        }
        break;
    case 2:
        if (crm || opc2) return 0;
        if (load) v = c->ttbr; else { c->ttbr = w; arm_tlb_flush(c); }
        break;
    case 3:
        if (crm || opc2) return 0;
        if (load) v = c->dacr; else { c->dacr = w; arm_tlb_flush(c); }
        break;
    case 5:
        if (crm || opc2 > 1) return 0;
        if (load) v = opc2 ? c->ifsr : c->dfsr;
        else if (opc2) c->ifsr = w; else c->dfsr = w;
        break;
    case 6:
        if (crm || opc2) return 0;
        if (load) v = c->far; else c->far = w;
        break;
    case 7:
        if (load) {
            if ((crm == 10 || crm == 14) && opc2 == 3) v = 1u << 30;
            else return 0;
        } else if ((crm == 0 && opc2 == 4) || (crm == 8 && opc2 == 2)) {
            c->halted = 1;
        }
        break;
    case 8:
        if (load) return 0;
        arm_tlb_flush(c);
        break;
    case 9:
        if (crm != 0 || opc2 > 1) return 0;
        if (load) v = opc2 ? c->c9_i : c->c9_d;
        else if (opc2) c->c9_i = w; else c->c9_d = w;
        break;
    case 10:
        if (crm != 0 && crm != 1 && crm != 4 && crm != 8) return 0;
        v = 0;
        break;
    case 13:
        if (crm || opc2 > 1) return 0;
        if (load) v = opc2 ? c->contextid : c->fcse;
        else if (opc2) c->contextid = w;
        else { c->fcse = w & 0xfe000000u; arm_tlb_flush(c); }
        break;
    case 15:
        v = 0;
        break;
    default:
        return 0;
    }
    if (load) {
        if (rdn == 15) c->cpsr = (c->cpsr & 0x0fffffffu) | (v & 0xf0000000u);
        else c->r[rdn] = v;
    }
    return 1;
}

/* ---------------------------------------------------------------- ARM */

static void msr(ArmCpu *c, uint32_t insn, uint32_t v)
{
    uint32_t mask = 0;
    if (insn & (1 << 16)) mask |= 0x000000ffu;
    if (insn & (1 << 17)) mask |= 0x0000ff00u;
    if (insn & (1 << 18)) mask |= 0x00ff0000u;
    if (insn & (1 << 19)) mask |= 0xff000000u;
    mask &= 0xf80001ffu;
    if (insn & (1 << 22)) {
        if (bank_of(c->cpsr) != 0)
            c->spsr = (c->spsr & ~mask) | (v & mask);
        return;
    }
    if (is_user(c))
        mask &= 0xf8000000u;
    mask &= ~CPSR_T;
    cpsr_write(c, (c->cpsr & ~mask) | (v & mask));
}

static void ldm_stm(ArmCpu *c, uint32_t insn, int thumb_list)
{
    int p = (insn >> 24) & 1, u = (insn >> 23) & 1, s = (insn >> 22) & 1, w = (insn >> 21) & 1, l = (insn >> 20) & 1;
    int rn = (insn >> 16) & 15;
    uint32_t list = insn & 0xffff, base = c->r[rn], addr, wb;
    int n = __builtin_popcount(list), i;
    int user = s && !(l && (list & 0x8000));
    uint32_t vals[16];
    (void)thumb_list;
    if (!n) { undef(c, insn); return; }
    if (u) { addr = base + (p ? 4 : 0); wb = base + 4 * n; }
    else { addr = base - 4 * n + (p ? 0 : 4); wb = base - 4 * n; }
    if (align_fault_f(c, addr, 4, 1))
        return;
    if (l) {
        int k = 0;
        for (i = 0; i < 16; i++) if (list & (1u << i)) {
            vals[i] = rd(c, (addr + 4 * k), 4, is_user(c));
            if (c->exc) return;
            k++;
        }
        if (w) c->r[rn] = wb;
        for (i = 0; i < 15; i++) if (list & (1u << i)) {
            if (user) set_user_reg(c, i, vals[i]); else c->r[i] = vals[i];
        }
        if (list & 0x8000) {
            if (s) {
                if (bank_of(c->cpsr) != 0) cpsr_write(c, c->spsr);
                g_npc = vals[15] & ((c->cpsr & CPSR_T) ? ~1u : ~3u);
            } else {
                setr_load(c, 15, vals[15]);
            }
        }
    } else {
        int k = 0;
        for (i = 0; i < 16; i++) if (list & (1u << i)) {
            uint32_t v = i == 15 ? g_pc + 8 : (user ? user_reg(c, i) : c->r[i]);
            wr(c, (addr + 4 * k), v, 4, is_user(c));
            if (c->exc) return;
            k++;
        }
        if (w) c->r[rn] = wb;
    }
}

static void exec_arm(ArmCpu *c, uint32_t insn)
{
    unsigned cond = insn >> 28;
    c->r[15] = g_pc + 8;
    if (cond == 0xF) {
        if ((insn & 0x0e000000u) == 0x0a000000u) {          /* BLX imm */
            int32_t off = ((int32_t)(insn << 8) >> 6) | ((insn >> 23) & 2);
            c->r[14] = g_pc + 4;
            c->cpsr |= CPSR_T;
            g_npc = g_pc + 8 + off;
            return;
        }
        if ((insn & 0x0d70f000u) == 0x0550f000u)            /* PLD */
            return;
        undef(c, insn);
        return;
    }
    if (cond != 0xE && !cond_pass(c->cpsr, cond))
        return;

    switch ((insn >> 25) & 7) {
    case 0:
        if ((insn & 0x90) == 0x90) {
            int rn = (insn >> 16) & 15, rdn = (insn >> 12) & 15, rs = (insn >> 8) & 15, rm = insn & 15;
            if ((insn & 0x60) == 0) {
                if ((insn & 0x0fc000f0u) == 0x00000090u) {           /* MUL/MLA: rd=19:16 */
                    uint32_t r = c->r[rm] * c->r[rs];
                    if (insn & (1 << 21)) r += c->r[rdn];
                    if (insn & (1 << 20)) set_nz(c, r);
                    setr(c, rn, r);
                    return;
                }
                if ((insn & 0x0f8000f0u) == 0x00800090u) {           /* long multiply */
                    uint64_t r;
                    if (insn & (1 << 22)) r = (uint64_t)((int64_t)(int32_t)c->r[rm] * (int32_t)c->r[rs]);
                    else r = (uint64_t)c->r[rm] * c->r[rs];
                    if (insn & (1 << 21)) r += ((uint64_t)c->r[rn] << 32) | c->r[rdn];
                    if (insn & (1 << 20))
                        c->cpsr = (c->cpsr & ~(CPSR_N | CPSR_Z)) | ((uint32_t)(r >> 32) & CPSR_N) | (r ? 0 : CPSR_Z);
                    c->r[rdn] = (uint32_t)r;
                    c->r[rn] = (uint32_t)(r >> 32);
                    return;
                }
                if ((insn & 0x0fb00ff0u) == 0x01000090u) {           /* SWP/SWPB */
                    uint32_t a = c->r[rn], v;
                    if (insn & (1 << 22)) {
                        v = rd(c, a, 1, is_user(c)); if (c->exc) return;
                        wr(c, a, c->r[rm] & 0xff, 1, is_user(c)); if (c->exc) return;
                    } else {
                        if (align_fault_f(c, a, 4, 1)) return;
                        v = ld32(c, a, is_user(c)); if (c->exc) return;
                        st32(c, a, c->r[rm], is_user(c)); if (c->exc) return;
                    }
                    setr(c, rdn, v);
                    return;
                }
                undef(c, insn);
                return;
            }
            /* extra load/store */
            {
                int p = (insn >> 24) & 1, u = (insn >> 23) & 1, w = (insn >> 21) & 1, l = (insn >> 20) & 1;
                unsigned sh = (insn >> 5) & 3;
                uint32_t off = (insn & (1 << 22)) ? (((insn >> 4) & 0xf0) | (insn & 0xf)) : c->r[rm];
                uint32_t base = c->r[rn], a = p ? (u ? base + off : base - off) : base;
                uint32_t wbv = u ? base + off : base - off;
                int wback = !p || w;
                uint32_t v, v2;
                if (l) {
                    if (sh == 1) v = rd(c, a, 2, is_user(c));
                    else if (sh == 2) v = (uint32_t)(int8_t)rd(c, a, 1, is_user(c));
                    else v = (uint32_t)(int16_t)rd(c, a, 2, is_user(c));
                    if (c->exc) return;
                    if (wback) c->r[rn] = wbv;
                    setr_load(c, rdn, v);
                } else if (sh == 1) {
                    wr(c, a, (rdn == 15 ? g_pc + 8 : c->r[rdn]) & 0xffff, 2, is_user(c));
                    if (c->exc) return;
                    if (wback) c->r[rn] = wbv;
                } else if (sh == 2) {                               /* LDRD */
                    if (rdn & 1) { undef(c, insn); return; }
                    if (align_fault_f(c, a, 4, 1)) return;
                    v = rd(c, a, 4, is_user(c)); if (c->exc) return;
                    v2 = rd(c, a + 4, 4, is_user(c)); if (c->exc) return;
                    if (wback) c->r[rn] = wbv;
                    c->r[rdn] = v;
                    setr_load(c, rdn + 1, v2);
                } else {                                            /* STRD */
                    if (rdn & 1) { undef(c, insn); return; }
                    if (align_fault_f(c, a, 4, 1)) return;
                    wr(c, a, c->r[rdn], 4, is_user(c)); if (c->exc) return;
                    wr(c, a + 4, rdn + 1 == 15 ? g_pc + 8 : c->r[rdn + 1], 4, is_user(c)); if (c->exc) return;
                    if (wback) c->r[rn] = wbv;
                }
                return;
            }
        }
        if ((insn & 0x01900000u) == 0x01000000u) {                /* misc */
            int rdn = (insn >> 12) & 15, rm = insn & 15, rn = (insn >> 16) & 15, rs = (insn >> 8) & 15;
            if ((insn & 0x0fbf0fffu) == 0x010f0000u) {           /* MRS */
                setr(c, rdn, (insn & (1 << 22)) ? (bank_of(c->cpsr) ? c->spsr : 0) : c->cpsr);
                return;
            }
            if ((insn & 0x0fb0fff0u) == 0x0120f000u) { msr(c, insn, c->r[rm]); return; }
            if ((insn & 0x0ffffff0u) == 0x012fff10u) { bx(c, c->r[rm]); return; }
            if ((insn & 0x0ffffff0u) == 0x012fff30u) {
                uint32_t t = c->r[rm];
                c->r[14] = g_pc + 4;
                bx(c, t);
                return;
            }
            if ((insn & 0x0fff0ff0u) == 0x016f0f10u) {
                uint32_t v = c->r[rm];
                setr(c, rdn, v ? __builtin_clz(v) : 32);
                return;
            }
            if ((insn & 0x0f900ff0u) == 0x01000050u) {
                int32_t a = c->r[rm], b = c->r[rn], r;
                switch ((insn >> 21) & 3) {
                case 0: r = sat_add(c, a, b); break;
                case 1: r = sat_sub(c, a, b); break;
                case 2: r = sat_add(c, a, sat_add(c, b, b)); break;
                default: r = sat_sub(c, a, sat_add(c, b, b)); break;
                }
                setr(c, rdn, r);
                return;
            }
            if ((insn & 0x0ff000f0u) == 0x01200070u) {           /* BKPT */
                c->ifsr = 0x2;
                take_exception(c, ARM_MODE_ABT, 0x0c, g_pc + 4, 0);
                return;
            }
            if ((insn & 0x0f900090u) == 0x01000080u) {           /* DSP multiplies */
                int x = (insn >> 5) & 1, y = (insn >> 6) & 1;
                int32_t a = (int16_t)(c->r[rm] >> (x * 16));
                int32_t b = (int16_t)(c->r[rs] >> (y * 16));
                switch ((insn >> 21) & 3) {
                case 0: {                                          /* SMLAxy rd=rn field */
                    int32_t p = a * b, acc = c->r[rdn];
                    int64_t r = (int64_t)p + acc;
                    if (r != (int32_t)r) c->cpsr |= CPSR_Q;
                    setr(c, rn, (uint32_t)r);
                    return;
                }
                case 1: {
                    int64_t p = ((int64_t)(int32_t)c->r[rm] * b) >> 16;
                    if (x) { setr(c, rn, (uint32_t)p); return; }       /* SMULWy */
                    {
                        int64_t r = p + (int32_t)c->r[rdn];
                        if (r != (int32_t)r) c->cpsr |= CPSR_Q;
                        setr(c, rn, (uint32_t)r);
                    }
                    return;
                }
                case 2: {                                          /* SMLALxy */
                    uint64_t acc = ((uint64_t)c->r[rn] << 32) | c->r[rdn];
                    acc += (uint64_t)(int64_t)(a * b);
                    c->r[rdn] = (uint32_t)acc;
                    c->r[rn] = (uint32_t)(acc >> 32);
                    return;
                }
                default:
                    setr(c, rn, (uint32_t)(a * b));
                    return;
                }
            }
            undef(c, insn);
            return;
        }
        {   /* data processing, register operand */
            unsigned op = (insn >> 21) & 15, type = (insn >> 5) & 3;
            int s = (insn >> 20) & 1, rn = (insn >> 16) & 15, rdn = (insn >> 12) & 15, rm = insn & 15, co;
            uint32_t b = c->r[rm];
            if (insn & 0x10)
                b = shift_reg(c, b, type, c->r[(insn >> 8) & 15], &co);
            else
                b = shift_imm(c, b, type, (insn >> 7) & 31, &co);
            dp(c, op, s, rdn, c->r[rn], b, co);
            return;
        }
    case 1:
        if ((insn & 0x01900000u) == 0x01000000u) {
            if (insn & (1 << 21)) {
                msr(c, insn, ror32(insn & 0xff, ((insn >> 8) & 15) * 2));
                return;
            }
            undef(c, insn);
            return;
        }
        {
            unsigned rot = ((insn >> 8) & 15) * 2;
            uint32_t b = ror32(insn & 0xff, rot);
            int co = rot ? b >> 31 : (c->cpsr >> 29) & 1;
            dp(c, (insn >> 21) & 15, (insn >> 20) & 1, (insn >> 12) & 15, c->r[(insn >> 16) & 15], b, co);
            return;
        }
    case 2:
    case 3: {
        int p = (insn >> 24) & 1, u = (insn >> 23) & 1, bb = (insn >> 22) & 1, w = (insn >> 21) & 1, l = (insn >> 20) & 1;
        int rn = (insn >> 16) & 15, rdn = (insn >> 12) & 15, co;
        uint32_t off, base, a, wbv, v;
        int user = (!p && w) || is_user(c);
        if (insn & (1 << 25)) {
            if (insn & 0x10) { undef(c, insn); return; }
            off = shift_imm(c, c->r[insn & 15], (insn >> 5) & 3, (insn >> 7) & 31, &co);
        } else {
            off = insn & 0xfff;
        }
        base = c->r[rn];
        wbv = u ? base + off : base - off;
        a = p ? wbv : base;
        if (l) {
            v = bb ? rd(c, a, 1, user) : ld32(c, a, user);
            if (c->exc) return;
            if (!p || w) c->r[rn] = wbv;
            setr_load(c, rdn, v);
        } else {
            v = rdn == 15 ? g_pc + 8 : c->r[rdn];
            if (bb) wr(c, a, v & 0xff, 1, user); else st32(c, a, v, user);
            if (c->exc) return;
            if (!p || w) c->r[rn] = wbv;
        }
        return;
    }
    case 4:
        ldm_stm(c, insn, 0);
        return;
    case 5: {
        int32_t off = (int32_t)(insn << 8) >> 6;
        if (insn & (1 << 24)) c->r[14] = g_pc + 4;
        g_npc = g_pc + 8 + off;
        return;
    }
    case 6:
        undef(c, insn);
        return;
    default:
        if (insn & (1 << 24)) {
            take_exception(c, ARM_MODE_SVC, 0x08, g_pc + 4, 0);
            return;
        }
        if (((insn >> 8) & 15) == 15 && (insn & 0x10)) {
            if (cp15(c, insn)) return;
        }
        undef(c, insn);
        return;
    }
}

/* ---------------------------------------------------------------- Thumb */

static void exec_thumb(ArmCpu *c, uint32_t insn)
{
    uint32_t pc4 = g_pc + 4;
    c->r[15] = pc4;
    switch (insn >> 11) {
    case 0: case 1: case 2: {                                  /* shift imm */
        int co, rdn = insn & 7;
        uint32_t r = shift_imm(c, c->r[(insn >> 3) & 7], insn >> 11, (insn >> 6) & 31, &co);
        c->r[rdn] = r;
        c->cpsr = (c->cpsr & ~(CPSR_N | CPSR_Z | CPSR_C)) | (r & CPSR_N) | (r ? 0 : CPSR_Z) | (co ? CPSR_C : 0);
        return;
    }
    case 3: {                                                  /* add/sub */
        uint32_t a = c->r[(insn >> 3) & 7];
        uint32_t b = (insn & (1 << 10)) ? (insn >> 6) & 7 : c->r[(insn >> 6) & 7];
        c->r[insn & 7] = (insn & (1 << 9)) ? add_flags(c, a, ~b, 1, 1) : add_flags(c, a, b, 0, 1);
        return;
    }
    case 4: { uint32_t r = insn & 0xff; c->r[(insn >> 8) & 7] = r; set_nz(c, r); return; }
    case 5: add_flags(c, c->r[(insn >> 8) & 7], ~(insn & 0xff), 1, 1); return;
    case 6: { int n = (insn >> 8) & 7; c->r[n] = add_flags(c, c->r[n], insn & 0xff, 0, 1); return; }
    case 7: { int n = (insn >> 8) & 7; c->r[n] = add_flags(c, c->r[n], ~(insn & 0xff), 1, 1); return; }
    case 8:
        if (!(insn & 0x400)) {                                 /* ALU */
            int rdn = insn & 7, rm = (insn >> 3) & 7, co;
            uint32_t a = c->r[rdn], b = c->r[rm], r;
            switch ((insn >> 6) & 15) {
            case 0: dp(c, 0x0, 1, rdn, a, b, (c->cpsr >> 29) & 1); return;
            case 1: dp(c, 0x1, 1, rdn, a, b, (c->cpsr >> 29) & 1); return;
            case 2: case 3: case 4: case 7:
                r = shift_reg(c, a, ((insn >> 6) & 15) == 7 ? 3 : ((insn >> 6) & 15) - 2, b, &co);
                dp(c, 0xD, 1, rdn, 0, r, co);
                return;
            case 5: dp(c, 0x5, 1, rdn, a, b, 0); return;
            case 6: dp(c, 0x6, 1, rdn, a, b, 0); return;
            case 8: dp(c, 0x8, 1, rdn, a, b, (c->cpsr >> 29) & 1); return;
            case 9: dp(c, 0x3, 1, rdn, b, 0, 0); return;       /* NEG = RSB #0 */
            case 10: dp(c, 0xA, 1, rdn, a, b, 0); return;
            case 11: dp(c, 0xB, 1, rdn, a, b, 0); return;
            case 12: dp(c, 0xC, 1, rdn, a, b, (c->cpsr >> 29) & 1); return;
            case 13: r = a * b; c->r[rdn] = r; set_nz(c, r); return;
            case 14: dp(c, 0xE, 1, rdn, a, b, (c->cpsr >> 29) & 1); return;
            default: dp(c, 0xF, 1, rdn, a, b, (c->cpsr >> 29) & 1); return;
            }
        } else {                                               /* hi register ops / BX */
            int rdn = (insn & 7) | ((insn >> 4) & 8), rm = (insn >> 3) & 15;
            uint32_t b = c->r[rm];
            switch ((insn >> 8) & 3) {
            case 0: setr(c, rdn, c->r[rdn] + b); return;
            case 1: add_flags(c, c->r[rdn], ~b, 1, 1); return;
            case 2: setr(c, rdn, b); return;
            default:
                if (insn & 0x80) { c->r[14] = (g_pc + 2) | 1; }
                bx(c, b);
                return;
            }
        }
    case 9: {                                                  /* LDR pc-rel */
        uint32_t v = ld32(c, (pc4 & ~3u) + (insn & 0xff) * 4, is_user(c));
        if (!c->exc) c->r[(insn >> 8) & 7] = v;
        return;
    }
    case 10: case 11: {                                        /* load/store reg offset */
        uint32_t a = c->r[(insn >> 3) & 7] + c->r[(insn >> 6) & 7], v = 0;
        int rdn = insn & 7, u = is_user(c);
        switch ((insn >> 9) & 7) {
        case 0: st32(c, a, c->r[rdn], u); return;
        case 1: wr(c, a, c->r[rdn] & 0xffff, 2, u); return;
        case 2: wr(c, a, c->r[rdn] & 0xff, 1, u); return;
        case 3: v = (uint32_t)(int8_t)rd(c, a, 1, u); break;
        case 4: v = ld32(c, a, u); break;
        case 5: v = rd(c, a, 2, u); break;
        case 6: v = rd(c, a, 1, u); break;
        default: v = (uint32_t)(int16_t)rd(c, a, 2, u); break;
        }
        if (!c->exc) c->r[rdn] = v;
        return;
    }
    case 12: st32(c, c->r[(insn >> 3) & 7] + ((insn >> 6) & 31) * 4, c->r[insn & 7], is_user(c)); return;
    case 13: { uint32_t v = ld32(c, c->r[(insn >> 3) & 7] + ((insn >> 6) & 31) * 4, is_user(c)); if (!c->exc) c->r[insn & 7] = v; return; }
    case 14: wr(c, c->r[(insn >> 3) & 7] + ((insn >> 6) & 31), c->r[insn & 7] & 0xff, 1, is_user(c)); return;
    case 15: { uint32_t v = rd(c, c->r[(insn >> 3) & 7] + ((insn >> 6) & 31), 1, is_user(c)); if (!c->exc) c->r[insn & 7] = v; return; }
    case 16: wr(c, c->r[(insn >> 3) & 7] + ((insn >> 6) & 31) * 2, c->r[insn & 7] & 0xffff, 2, is_user(c)); return;
    case 17: { uint32_t v = rd(c, c->r[(insn >> 3) & 7] + ((insn >> 6) & 31) * 2, 2, is_user(c)); if (!c->exc) c->r[insn & 7] = v; return; }
    case 18: st32(c, c->r[13] + (insn & 0xff) * 4, c->r[(insn >> 8) & 7], is_user(c)); return;
    case 19: { uint32_t v = ld32(c, c->r[13] + (insn & 0xff) * 4, is_user(c)); if (!c->exc) c->r[(insn >> 8) & 7] = v; return; }
    case 20: c->r[(insn >> 8) & 7] = (pc4 & ~3u) + (insn & 0xff) * 4; return;
    case 21: c->r[(insn >> 8) & 7] = c->r[13] + (insn & 0xff) * 4; return;
    case 22: case 23:
        if ((insn & 0xff00) == 0xb000) {
            uint32_t off = (insn & 0x7f) * 4;
            c->r[13] = (insn & 0x80) ? c->r[13] - off : c->r[13] + off;
            return;
        }
        if ((insn & 0x0600) == 0x0400) {                       /* PUSH/POP */
            uint32_t list = insn & 0xff;
            if (insn & 0x800) {                                /* POP: LDMIA sp! {list, pc?} */
                if (insn & 0x100) list |= 0x8000;
                ldm_stm(c, 0x08bd0000u | list, 1);
            } else {                                           /* PUSH: STMDB sp! {list, lr?} */
                if (insn & 0x100) list |= 0x4000;
                ldm_stm(c, 0x092d0000u | list, 1);
            }
            return;
        }
        if ((insn & 0xff00) == 0xbe00) {
            c->ifsr = 0x2;
            take_exception(c, ARM_MODE_ABT, 0x0c, g_pc + 4, 0);
            return;
        }
        undef(c, insn);
        return;
    case 24: case 25: {                                        /* STMIA/LDMIA rn! */
        int rn = (insn >> 8) & 7;
        uint32_t list = insn & 0xff;
        if (insn & 0x800) {
            /* writeback suppressed when rn in list (loaded value wins) */
            ldm_stm(c, 0x08900000u | (rn << 16) | ((list & (1u << rn)) ? 0 : (1u << 21)) | list, 1);
        } else {
            ldm_stm(c, 0x08a00000u | (rn << 16) | list, 1);
        }
        return;
    }
    case 26: case 27: {
        unsigned cond = (insn >> 8) & 15;
        if (cond == 15) { take_exception(c, ARM_MODE_SVC, 0x08, g_pc + 2, 0); return; }
        if (cond == 14) { undef(c, insn); return; }
        if (cond_pass(c->cpsr, cond))
            g_npc = pc4 + ((int32_t)(int8_t)(insn & 0xff) << 1);
        return;
    }
    case 28:
        g_npc = pc4 + ((int32_t)(insn << 21) >> 20);
        return;
    case 29: {                                                 /* BLX suffix */
        uint32_t t;
        if (insn & 1) { undef(c, insn); return; }
        t = (c->r[14] + ((insn & 0x7ff) << 1)) & ~3u;
        c->r[14] = (g_pc + 2) | 1;
        c->cpsr &= ~CPSR_T;
        g_npc = t;
        return;
    }
    case 30: {
        /* like QEMU: a BL/BLX prefix followed by its suffix runs as one instruction */
        uint32_t nx;
        c->r[14] = pc4 + ((int32_t)(insn << 21) >> 9);
        if (((g_pc + 2) & 0xfff) && fetch(c, g_pc + 2, &nx, 2) && ((nx >> 11) == 31 || ((nx >> 11) == 29 && !(nx & 1)))) {
            g_pc += 2;
            exec_thumb(c, nx);
        }
        return;
    }
    default: {
        uint32_t t = c->r[14] + ((insn & 0x7ff) << 1);
        c->r[14] = (g_pc + 2) | 1;
        g_npc = t & ~1u;
        return;
    }
    }
}

/* ---------------------------------------------------------------- run */

void arm_init(ArmCpu *c, uint8_t **pmap_r, uint8_t **pmap_w, ArmBus bus)
{
    memset(c, 0, sizeof(*c));
    c->pmap_r = pmap_r;
    c->pmap_w = pmap_w;
    c->bus = bus;
    arm_reset(c);
}

void arm_reset(ArmCpu *c)
{
    memset(c->r, 0, sizeof(c->r));
    memset(c->bank_r13, 0, sizeof(c->bank_r13));
    memset(c->bank_r14, 0, sizeof(c->bank_r14));
    memset(c->bank_spsr, 0, sizeof(c->bank_spsr));
    memset(c->usr_r8_12, 0, sizeof(c->usr_r8_12));
    memset(c->fiq_r8_12, 0, sizeof(c->fiq_r8_12));
    c->cpsr = ARM_MODE_SVC | CPSR_A | CPSR_I | CPSR_F | CPSR_Z;   /* as QEMU */
    c->spsr = 0;
    c->sctlr = ARM_RESET_SCTLR;
    c->ttbr = c->dacr = c->dfsr = c->ifsr = c->far = c->fcse = c->contextid = 0;
    c->c9_d = c->c9_i = 0;
    c->halted = 0;
    c->pending = 1;
    arm_tlb_flush(c);
}

static void trace_state(ArmCpu *c)
{
    FILE *f = c->trace_fp;
    int i;
    if (c->trace == 2) { fprintf(f, "%08x\n", c->r[15]); return; }
    fprintf(f, "%08x", c->r[15]);
    for (i = 0; i < 15; i++)
        fprintf(f, " %08x", c->r[i]);
    fprintf(f, " %08x\n", c->cpsr);
}

uint64_t arm_run(ArmCpu *c, uint64_t n)
{
    uint64_t done = 0;
    while (done < n) {
        uint32_t insn;
        if (c->pending) {
            c->pending = 0;
            if (c->fiq_line || c->irq_line) {
                c->halted = 0;
                if (c->fiq_line && !(c->cpsr & CPSR_F)) {
                    g_npc = c->r[15];
                    take_exception(c, ARM_MODE_FIQ, 0x1c, c->r[15] + 4, 1);
                    c->r[15] = g_npc;
                } else if (c->irq_line && !(c->cpsr & CPSR_I)) {
                    g_npc = c->r[15];
                    take_exception(c, ARM_MODE_IRQ, 0x18, c->r[15] + 4, 0);
                    c->r[15] = g_npc;
                }
            }
        }
        if (c->halted) {
            if (!c->irq_line && !c->fiq_line)
                break;
            c->halted = 0;
            c->pending = 1;
            continue;
        }
        g_pc = c->r[15];
        if (c->trace)
            trace_state(c);
        c->exc = 0;
        if (c->cpsr & CPSR_T) {
            if (!fetch(c, g_pc, &insn, 2)) goto pabt;
            g_npc = g_pc + 2;
            exec_thumb(c, insn);
        } else {
            if (!fetch(c, g_pc, &insn, 4)) goto pabt;
            g_npc = g_pc + 4;
            exec_arm(c, insn);
        }
        if (c->exc) {          /* data abort */
            c->exc = 0;
            take_exception(c, ARM_MODE_ABT, 0x10, g_pc + 8, 0);
        }
        if (g_npc == c->idle_target && c->idle_branch && (g_pc == c->idle_branch || g_pc == c->idle_branch2 || g_pc == c->idle_branch3)) {
            c->halted = 1;
            c->idle_hits++;
        }
        c->r[15] = g_npc;
        c->insns++;
        done++;
        if (c->stop_req) { c->stop_req = 0; break; }
        continue;
    pabt:
        c->exc = 0;
        take_exception(c, ARM_MODE_ABT, 0x0c, g_pc + 4, 0);
        c->r[15] = g_npc;
        c->insns++;
        done++;
    }
    return done;
}
