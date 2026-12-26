/*
 * C674x DSP core for the TH-D74 emulator. See c674x.h.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <math.h>
#include "c674x.h"
#include "c674x_dec32.h"

#define BIT(w, n)        (((w) >> (n)) & 1u)
#define BITS(w, hi, lo)  (((w) >> (lo)) & ((1u << ((hi) - (lo) + 1)) - 1))
#define SEXT(v, n)       ((int32_t)((uint32_t)(v) << (32 - (n))) >> (32 - (n)))

static const char *const mn_names[] = {
    "INVALID",
#define X(m) #m,
#include "c674x_mn.h"
#undef X
};

const char *c674x_mn_name(int mn)
{
    return mn >= 0 && mn < MN_COUNT ? mn_names[mn] : "?";
}

/* ------------------------------------------------------------------ memory */

static inline uint8_t *ram_ptr(C674x *c, uint32_t addr, int size)
{
    uintptr_t e = c->pg[addr >> 16];
    if (e && (addr & 0xffff) + size <= 0x10000) {
        return (uint8_t *)(e + addr);
    }
    int l = c->mem.last;
    uint32_t off = addr - c->mem.ram[l].base;

    if (l < c->mem.nram && off < c->mem.ram[l].size && off + size <= c->mem.ram[l].size) {
        return c->mem.ram[l].host + off;
    }
    for (int i = 0; i < c->mem.nram; i++) {
        off = addr - c->mem.ram[i].base;
        if (off < c->mem.ram[i].size && off + size <= c->mem.ram[i].size) {
            c->mem.last = i;
            return c->mem.ram[i].host + off;
        }
    }
    return NULL;
}

static inline __attribute__((always_inline)) uint32_t mem_rd(C674x *c, uint32_t addr, int size)
{
    uint8_t *p = ram_ptr(c, addr, size);
    if (p) {
        switch (size) {
        case 1: return p[0];
        case 2: return p[0] | p[1] << 8;
        default: return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
        }
    }
    return c->mem.read ? c->mem.read(c->mem.opaque, addr, size) : 0;
}

uint32_t c674x_rd(C674x *c, uint32_t addr, int size)
{
    return mem_rd(c, addr, size);
}

static inline __attribute__((always_inline)) void mem_wr(C674x *c, uint32_t addr, uint32_t val, int size)
{
    uint8_t *p = ram_ptr(c, addr, size);
    if (p) {
        p[0] = val;
        if (size > 1) {
            p[1] = val >> 8;
        }
        if (size > 2) {
            p[2] = val >> 16;
            p[3] = val >> 24;
        }
        return;
    }
    if (c->mem.write) {
        c->mem.write(c->mem.opaque, addr, val, size);
    }
}

void c674x_wr(C674x *c, uint32_t addr, uint32_t val, int size)
{
    mem_wr(c, addr, val, size);
}

/* ------------------------------------------------------------------ decode */

/* fill an instruction from a 32-bit opcode; returns false if invalid */
static bool decode32(uint32_t w, C6xInsn *in)
{
    uint32_t low = BITS(w, 12, 1);
    uint32_t top = BITS(w, 31, 28);
    uint16_t e;
    const C6xForm *f;

    in->word = w;
    in->creg = BITS(w, 31, 29);
    in->z = BIT(w, 28);
    in->dst = BITS(w, 27, 23);
    in->src2 = BITS(w, 22, 18);
    in->src1 = BITS(w, 17, 13);
    in->x = BIT(w, 12);
    in->side = BIT(w, 1);
    in->p = BIT(w, 0);
    in->mn = MN_INVALID;
    in->form = 0;
    if (in->creg == 7) {
        return false;
    }
    e = (top == 1 ? c6x_dec32_nocond : c6x_dec32_cond)[low];
    if (top == 1) {
        in->creg = 0;
        in->z = 0;
    }
    if (e & 0x8000) {
        e = c6x_unary[e & 0x7fff][in->src1];
        if (e && c6x_forms[e].k[0] == K_P2) {
            in->x = 0;                  /* unary DP forms ignore x (as dis6x) */
        }
    }
    if (e == 0) {
        return false;
    }
    f = &c6x_forms[e];
    in->form = e;
    in->mn = f->mn;
    in->unit = f->unit;

    if (f->k[0] != K_X) {
        /* table form; constants are read from the fields by the executor.
         * The .D "1 or 2 sources" format has its opcode in bit 12: no x. */
        if (in->unit == U_D && BITS(w, 6, 2) == 0x10) {
            in->x = 0;
        }
        if (f->xs1 && in->x) {
            in->s1side = in->side ^ 1;
            in->s2side = in->side;
        }
        return true;
    }
    in->form = 0;
    {
        /* bit 12 is a cross path only for B reg, BNOP reg and MVC to a cr */
        bool xok = (in->mn == MN_B && BITS(w, 6, 2) != 0x04 && BITS(w, 11, 6) != 0x03) ||
                   (in->mn == MN_BNOP && BITS(w, 11, 6) != 0x04) ||
                   (in->mn == MN_MVC && BITS(w, 11, 6) == 0x0e);
        if (!xok) {
            in->x = 0;
        }
    }
    switch (in->mn) {
    case MN_LDB: case MN_LDBU: case MN_LDH: case MN_LDHU: case MN_LDW:
    case MN_STB: case MN_STH: case MN_STW: case MN_LDNW: case MN_STNW:
    case MN_LDDW: case MN_STDW: case MN_LDNDW: case MN_STNDW: case MN_PLD:
        in->unit = U_D;
        in->tside = BIT(w, 1);
        in->side = BIT(w, 7);                       /* y: .D1/.D2 */
        in->ld = !(in->mn == MN_STB || in->mn == MN_STH || in->mn == MN_STW ||
                   in->mn == MN_STNW || in->mn == MN_STDW || in->mn == MN_STNDW);
        in->msign = in->mn == MN_LDB || in->mn == MN_LDH;
        in->aligned = !(in->mn == MN_LDNW || in->mn == MN_STNW ||
                        in->mn == MN_LDNDW || in->mn == MN_STNDW);
        switch (in->mn) {
        case MN_LDB: case MN_LDBU: case MN_STB: in->msize = 1; break;
        case MN_LDH: case MN_LDHU: case MN_STH: in->msize = 2; break;
        case MN_LDDW: case MN_STDW: case MN_LDNDW: case MN_STNDW: in->msize = 8; break;
        default: in->msize = 4; break;
        }
        if (BITS(w, 3, 2) == 3) {
            /* long immediate: *+B14/B15[ucst15] */
            in->mode = 0x1;                         /* positive offset, constant */
            in->src2 = BIT(w, 7) ? 15 : 14;
            in->side = 1;                           /* base is a B register */
            in->cst = BITS(w, 22, 8);
            in->scaled = 1;
            in->unit = U_D;
            in->s2side = 1;
        } else {
            in->s2side = in->side;
            in->mode = BITS(w, 12, 9);
            in->cst = in->src1;
            in->scaled = 1;
            if (in->mn == MN_LDNDW || in->mn == MN_STNDW || in->mn == MN_PLD) {
                in->scaled = BIT(w, 23);            /* sc */
                in->dst = BITS(w, 27, 24) << 1;
            }
        }
        if (in->msize == 8 && in->mn != MN_LDNDW && in->mn != MN_STNDW) {
            in->dst &= ~1u;
        }
        return true;
    case MN_ADDABL: case MN_ADDAHL: case MN_ADDAWL:
        in->unit = U_D;
        in->s2side = 1;
        in->src2 = BIT(w, 7) ? 15 : 14;
        in->cst = BITS(w, 22, 8);
        return true;
    case MN_B:
        in->unit = U_S;
        if (BITS(w, 6, 2) == 0x04) {
            in->disp = SEXT(BITS(w, 27, 7), 21) * 4;
            in->n = 0xff;                           /* displacement form */
        } else if (BITS(w, 11, 6) == 0x03) {
            in->n = 0xfe;                           /* B IRP / B NRP */
        } else if (in->dst == 1) {                  /* BNOP register */
            in->mn = MN_BNOP;
            in->n = BITS(w, 15, 13);
        } else {
            in->n = 0xfd;                           /* B register */
        }
        return true;
    case MN_CALLP:
        in->unit = U_S;
        in->disp = SEXT(BITS(w, 27, 7), 21) * 4;
        in->n = 5;
        return true;
    case MN_BNOP:
        in->unit = U_S;
        in->n = BITS(w, 15, 13);
        if (BITS(w, 11, 6) == 0x04) {
            in->disp = SEXT(BITS(w, 27, 16), 12) * 4;
            in->x = 0xff;                           /* displacement form */
        }
        return true;
    case MN_BDEC: case MN_BPOS:
        in->unit = U_S;
        in->disp = SEXT(BITS(w, 22, 13), 10) * 4;
        return true;
    case MN_ADDKPC:
        in->unit = U_S;
        in->disp = SEXT(BITS(w, 22, 16), 7) * 4;
        in->n = BITS(w, 15, 13);
        return true;
    case MN_MVK:
        if (in->unit == U_S) {
            in->cst = SEXT(BITS(w, 22, 7), 16);
        } else if (in->unit == U_L) {
            in->cst = SEXT(in->src2, 5);
        } else {
            in->cst = SEXT(in->src1, 5);
        }
        return true;
    case MN_MVKH:
        in->cst = BITS(w, 22, 7) << 16;
        return true;
    case MN_ADDK:
        in->cst = SEXT(BITS(w, 22, 7), 16);
        return true;
    case MN_EXTK: case MN_EXTUK: case MN_SETK: case MN_CLRK:
        /* F-16: csta bits 17..13, cstb bits 12..8 ("src2,csta,cstb,dst") */
        in->csta = BITS(w, 17, 13);
        in->cstb = BITS(w, 12, 8);
        return true;
    case MN_MVC:
        in->unit = U_S;
        in->n = BITS(w, 11, 6) == 0x0e;             /* 1: to control register */
        return true;
    case MN_NOP:
        in->unit = U_N;
        in->n = in->src1 + 1;
        return true;
    case MN_SPLOOP: case MN_SPLOOPD: case MN_SPLOOPW:
        in->unit = U_N;
        in->n = in->dst + 1;                        /* ii */
        return true;
    case MN_SPKERNEL: case MN_SPKERNELR:
        in->unit = U_N;
        in->n = BITS(w, 27, 22);                    /* fstg/fcyc */
        return true;
    case MN_SPMASK: case MN_SPMASKR:
        in->unit = U_N;
        in->cst = BITS(w, 25, 18);                  /* L1 L2 S1 S2 D1 D2 M1 M2 */
        return true;
    case MN_IDLE: case MN_DINT: case MN_RINT: case MN_SWE: case MN_SWENR:
    case MN_SWBP: case MN_MARK: case MN_DDBG: case MN_EDBG:
        in->unit = U_N;
        return true;
    default:
        return true;
    }
}

/* -------------------------------------------------------- compact (16-bit) */

/* returns false for an invalid compact opcode (c674x_compact.c.inc) */
static bool expand16(uint16_t h, uint32_t hdr, uint32_t addr, uint32_t fp, C6xInsn *in);

/* exec_fast()'s operands (c674x_exec.c.inc) */
static void prep_fast(C6xInsn *in);

/* --------------------------------------------------------- fetch packets */

/* what step() needs to know about an execute packet, beyond its instructions */
#define EPF_SPLOOP   1      /* has SPLOOP, SPLOOPD or SPLOOPW */
#define EPF_SPKERNEL 2      /* has SPKERNEL or SPKERNELR */

typedef struct C6xFP {
    uint32_t addr;          /* fetch packet address, 1 = empty */
    uint8_t n;
    uint8_t at[16];         /* halfword offset -> first instruction at or after it */
    /*
     * execute packet starting at instruction i, filled on first use: count
     * (0 = not known yet; more than n - i when it runs into the next fetch
     * packet), SPMASK unit bits, EPF_* flags
     */
    uint8_t epn[14], epmask[14], epflags[14];
    C6xInsn insn[14];
} C6xFP;

/* default register sides unless the decoder set them */
static void fix_sides(C6xInsn *in)
{
    if (in->s1side == 0xff) {
        in->s1side = in->side;
    }
    if (in->s2side == 0xff) {
        in->s2side = in->side ^ (in->x == 1);
    }
    if (in->dside == 0xff) {
        in->dside = in->side;
    }
}

int c674x_decode_fp(C674x *c, uint32_t fp, C6xInsn *out, int max)
{
    uint32_t w[8];
    int n = 0;

    for (int i = 0; i < 8; i++) {
        w[i] = c674x_rd(c, fp + 4 * i, 4);
    }
    if ((w[7] >> 28) == 0xe) {
        uint32_t hdr = w[7];
        for (int i = 0; i < 7 && n < max; i++) {
            if (BIT(hdr, 21 + i)) {
                for (int hlf = 0; hlf < 2 && n < max; hlf++) {
                    C6xInsn *in = &out[n++];
                    memset(in, 0, sizeof(*in));
                    in->addr = fp + 4 * i + 2 * hlf;
                    in->len = 2;
                    in->compact = 1;
                    in->s1side = in->s2side = in->dside = 0xff;
                    if (!expand16(w[i] >> (16 * hlf), hdr, in->addr, fp, in)) {
                        in->mn = MN_INVALID;
                    }
                    in->p = BIT(hdr, 2 * i + hlf);
                    fix_sides(in);
                }
            } else {
                C6xInsn *in = &out[n++];
                memset(in, 0, sizeof(*in));
                in->addr = fp + 4 * i;
                in->len = 4;
                in->s1side = in->s2side = in->dside = 0xff;
                decode32(w[i], in);
                fix_sides(in);
                if (in->mn == MN_BNOP && in->x == 0xff) {
                    in->disp /= 2;      /* header packet: scst12 counts halfwords */
                }
                if (BIT(hdr, 20) && in->unit == U_D && in->ld && in->msize) {
                    in->prot = 1;
                }
            }
        }
    } else {
        for (int i = 0; i < 8 && n < max; i++) {
            C6xInsn *in = &out[n++];
            memset(in, 0, sizeof(*in));
            in->addr = fp + 4 * i;
            in->len = 4;
            in->s1side = in->s2side = in->dside = 0xff;
            decode32(w[i], in);
            fix_sides(in);
        }
    }
    for (int i = 0; i < n; i++) {
        out[i].st = out[i].unit == U_D && !out[i].form && !out[i].ld && out[i].msize;
        prep_fast(&out[i]);
    }
    return n;
}

#include "c674x_compact.c.inc"
#include "c674x_disasm.c.inc"
#include "c674x_exec.c.inc"
