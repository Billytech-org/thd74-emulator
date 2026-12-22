/*
 * C674x disassembler (dis6x-like syntax), included by c674x.c. Used for
 * traces and by emu/c6x/check_*.py to compare the decoder with TI's dis6x.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

static const char *const cr_names[CR_COUNT] = {
    "AMR", "CSR", "IFR", "ICR", "IER", "ISTP", "IRP", "NRP", "DESR", "DETR", "TSCL", "TSCH",
    "ARP", "ILC", "RILC", "REP", "PCE1", "DNUM", "FADCR", "FAUCR", "FMCR", "SSR", "GPLYA",
    "GPLYB", "GFPGFR", "DIER", "TSR", "ITSR", "NTSR", "EFR", "EM", "IERR",
};

static int rname(char *b, int side, int r)
{
    return sprintf(b, "%c%d", side ? 'B' : 'A', r);
}

static int pname(char *b, int side, int r)
{
    r &= ~1;
    return sprintf(b, "%c%d:%c%d", side ? 'B' : 'A', r + 1, side ? 'B' : 'A', r);
}

static const char ucode[] = "LSMDN";

void c674x_disasm(const C6xInsn *in, char *buf, int len)
{
    char ops[96] = "", unit[16] = "", cond[8] = "";
    char *o = ops;
    const char *mn = c674x_mn_name(in->mn);
    int s = in->side, s2 = in->s2side, sd = in->dside;

    if (in->creg) {
        static const char *const cn[8] = { "", "B0", "B1", "B2", "A1", "A2", "A0", "?" };
        snprintf(cond, sizeof(cond), "[%c%s]", in->z ? '!' : ' ', cn[in->creg]);
    }
    if (in->unit != U_N) {
        snprintf(unit, sizeof(unit), ".%c%d%s", ucode[in->unit], s + 1,
                 in->x == 1 ? "X" : "");
    }
    if (in->form) {
        const C6xForm *f = &c6x_forms[in->form];
        for (int i = 0; i < f->nops; i++) {
            if (i) {
                *o++ = ',';
            }
            switch (f->k[i]) {
            case K_R1: o += rname(o, in->s1side, in->src1); break;
            case K_R2: o += rname(o, s2, in->src2); break;
            case K_RD: o += rname(o, sd, in->dst); break;
            case K_P1: o += pname(o, in->s1side, in->src1); break;
            case K_P2: o += pname(o, s2, in->src2); break;
            case K_PD: o += pname(o, sd, in->dst); break;
            case K_C1S: o += sprintf(o, "%d", SEXT(in->src1, 5)); break;
            case K_C1U:
                o += sprintf(o, "%d", in->mn == MN_LMBD ? in->src1 & 1 : in->src1);
                break;
            case K_C2S: o += sprintf(o, "%d", SEXT(in->src2, 5)); break;
            case K_C2U: o += sprintf(o, "%d", in->src2); break;
            }
        }
    } else {
        switch (in->mn) {
        case MN_LDB: case MN_LDBU: case MN_LDH: case MN_LDHU: case MN_LDW:
        case MN_STB: case MN_STH: case MN_STW: case MN_LDNW: case MN_STNW:
        case MN_LDDW: case MN_STDW: case MN_LDNDW: case MN_STNDW: case MN_PLD: {
            char base[8], off[16], mem[40], reg[16];
            int m = in->mode;
            const char *pre = "", *post = "";
            snprintf(unit, sizeof(unit), ".D%dT%d", in->side + 1, in->tside + 1);
            rname(base, in->s2side, in->src2);
            if (m & 4) {
                rname(off, in->s2side, in->src1);
            } else {
                snprintf(off, sizeof(off), "%d", in->cst);
            }
            switch (m) {
            case 0x0: case 0x4: pre = "-"; break;
            case 0x1: case 0x5: pre = "+"; break;
            case 0x8: case 0xc: pre = "--"; break;
            case 0x9: case 0xd: pre = "++"; break;
            case 0xa: case 0xe: post = "--"; break;
            case 0xb: case 0xf: post = "++"; break;
            }
            snprintf(mem, sizeof(mem), "*%s%s%s%c%s%c", pre, base, post,
                     in->scaled ? '[' : '(', off, in->scaled ? ']' : ')');
            if (in->msize == 8) {
                pname(reg, in->tside, in->dst);
            } else {
                rname(reg, in->tside, in->dst);
            }
            if (in->mn == MN_PLD) {
                o += sprintf(o, "%s", mem);
            } else if (in->ld) {
                o += sprintf(o, "%s,%s", mem, reg);
            } else {
                o += sprintf(o, "%s,%s", reg, mem);
            }
            break;
        }
        case MN_ADDABL: case MN_ADDAHL: case MN_ADDAWL:
            mn = in->mn == MN_ADDABL ? "ADDAB" : in->mn == MN_ADDAHL ? "ADDAH" : "ADDAW";
            o += sprintf(o, "B%d,%d,", in->src2, in->cst);
            o += rname(o, sd, in->dst);
            snprintf(unit, sizeof(unit), ".D%d%s", s + 1, s ? "" : "X");
            break;
        case MN_B:
            if (in->n == 0xff) {
                o += sprintf(o, "0x%08x", (in->addr & ~31u) + in->disp);
            } else if (in->n == 0xfe) {
                o += sprintf(o, "%s", in->src2 == 6 ? "IRP" : "NRP");
            } else {
                o += rname(o, s2, in->src2);
            }
            break;
        case MN_CALLP:
            o += sprintf(o, "0x%08x,%c3", (in->addr & ~31u) + in->disp, s ? 'B' : 'A');
            break;
        case MN_BNOP:
            if (in->x == 0xff) {
                o += sprintf(o, "0x%08x,%d", (in->addr & ~31u) + in->disp, in->n);
            } else {
                o += rname(o, s2, in->src2);
                o += sprintf(o, ",%d", in->n);
            }
            if (in->x == 0xff) {
                snprintf(unit, sizeof(unit), ".S%d", s + 1);
            }
            break;
        case MN_BDEC: case MN_BPOS:
            o += sprintf(o, "0x%08x,", (in->addr & ~31u) + in->disp);
            o += rname(o, s, in->dst);
            break;
        case MN_ADDKPC:
            o += sprintf(o, "0x%08x,", (in->addr & ~31u) + in->disp);
            o += rname(o, s, in->dst);
            o += sprintf(o, ",%d", in->n);
            break;
        case MN_MVK: case MN_ADDK:
            o += sprintf(o, "%d,", in->cst);
            o += rname(o, s, in->dst);
            break;
        case MN_MVKH:
            o += sprintf(o, "0x%08x,", (uint32_t)in->cst);
            o += rname(o, s, in->dst);
            break;
        case MN_EXTK: case MN_EXTUK: case MN_SETK: case MN_CLRK:
            mn = in->mn == MN_EXTK ? "EXT" : in->mn == MN_EXTUK ? "EXTU" :
                 in->mn == MN_SETK ? "SET" : "CLR";
            o += rname(o, s, in->src2);
            o += sprintf(o, ",%d,%d,", in->csta, in->cstb);
            o += rname(o, s, in->dst);
            break;
        case MN_MVC:
            if (in->n) {
                o += rname(o, in->s2side, in->src2);
                o += sprintf(o, ",%s", in->dst == CR_IFR ? "ISR" : in->dst == CR_EFR ? "ECR" :
                             in->dst < CR_COUNT ? cr_names[in->dst] : "?");
            } else {
                o += sprintf(o, "%s,", in->src2 < CR_COUNT ? cr_names[in->src2] : "?");
                o += rname(o, s, in->dst);
            }
            break;
        case MN_NOP:
            if (in->n > 1) {
                o += sprintf(o, "%d", in->n);
            }
            break;
        case MN_SPLOOP: case MN_SPLOOPD: case MN_SPLOOPW:
            o += sprintf(o, "%d", in->n);
            break;
        case MN_SPKERNEL: case MN_SPKERNELR:
            /* raw fstg/fcyc field; its split depends on the SPLOOP's ii */
            o += sprintf(o, "0x%02x", in->n);
            break;
        case MN_MARK: case MN_SWBP:
            o += sprintf(o, "%d", in->n);
            break;
        case MN_SPMASK: case MN_SPMASKR: {
            static const char *const un[8] = { "L1", "L2", "S1", "S2", "D1", "D2", "M1", "M2" };
            int first = 1;
            for (int i = 0; i < 8; i++) {
                if (in->cst & (1 << i)) {
                    o += sprintf(o, "%s%s", first ? "" : ",", un[i]);
                    first = 0;
                }
            }
            break;
        }
        default:
            break;
        }
    }
    *o = 0;
    snprintf(buf, len, "%-6s %s%s %s", cond, mn, unit, ops);
}
