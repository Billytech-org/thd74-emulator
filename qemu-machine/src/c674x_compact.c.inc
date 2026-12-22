/*
 * C674x compact (16-bit) instructions, included by c674x.c.
 *
 * Each compact opcode is turned into the decoded form of its 32-bit
 * equivalent (SPRUFE8B 3.10, 16-bit opcode maps in appendices C-H). The
 * fetch packet header supplies RS (register set), DSZ (load/store sizes),
 * BR (.S opcodes are branches), SAT (saturating forms) and PROT.
 * emu/c6x/check_compact.py compares the result with dis6x for every opcode
 * under every header setting.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/* find the table form with this mnemonic, unit and operand kinds */
static uint16_t findform(int mn, int unit, int k0, int k1, int k2)
{
    for (unsigned i = 1; i < sizeof(c6x_forms) / sizeof(c6x_forms[0]); i++) {
        const C6xForm *f = &c6x_forms[i];
        if (f->mn == mn && f->unit == unit && f->k[0] == k0 && f->k[1] == k1 &&
            (f->nops < 3 || f->k[2] == k2)) {
            return i;
        }
    }
    return 0;
}

static bool setform(C6xInsn *in, int mn, int unit, int k0, int k1, int k2)
{
    static uint16_t cache[MN_COUNT][4][16];
    int key = (k0 == K_C1S || k0 == K_C1U) ? 1 : (k0 == K_R2 ? 2 : (k0 == K_P1 ? 3 : 0));
    int key2 = k1 & 15;
    uint16_t *slot = &cache[mn][unit & 3][(key * 4 + key2) & 15];
    uint16_t f;

    (void)slot;
    f = findform(mn, unit, k0, k1, k2);
    if (!f) {
        return false;
    }
    in->form = f;
    in->mn = mn;
    in->unit = unit;
    return true;
}

/* load/store helper: size code from DSZ and sz; returns mnemonic */
static int cldst(int dsz, int sz, int ld, int *dw)
{
    *dw = 0;
    if (!sz) {
        if (dsz & 4) {
            *dw = 1;
            return ld ? MN_LDDW : MN_STDW;
        }
        return ld ? MN_LDW : MN_STW;
    }
    switch (dsz) {
    case 0: return ld ? MN_LDBU : MN_STB;
    case 1: return ld ? MN_LDB : MN_STB;
    case 2: return ld ? MN_LDHU : MN_STH;
    case 3: return ld ? MN_LDH : MN_STH;
    case 4: return ld ? MN_LDW : MN_STW;
    case 5: return ld ? MN_LDB : MN_STB;
    case 6: return ld ? MN_LDNW : MN_STNW;
    default: return ld ? MN_LDH : MN_STH;
    }
}

static void setmem(C6xInsn *in, int mn)
{
    in->mn = mn;
    in->unit = U_D;
    in->ld = !(mn == MN_STB || mn == MN_STH || mn == MN_STW || mn == MN_STNW ||
               mn == MN_STDW || mn == MN_STNDW);
    in->msign = mn == MN_LDB || mn == MN_LDH;
    in->aligned = !(mn == MN_LDNW || mn == MN_STNW || mn == MN_LDNDW || mn == MN_STNDW);
    switch (mn) {
    case MN_LDB: case MN_LDBU: case MN_STB: in->msize = 1; break;
    case MN_LDH: case MN_LDHU: case MN_STH: in->msize = 2; break;
    case MN_LDDW: case MN_STDW: case MN_LDNDW: case MN_STNDW: in->msize = 8; break;
    default: in->msize = 4; break;
    }
    in->scaled = 1;
}

static bool expand16(uint16_t h, uint32_t hdr, uint32_t addr, uint32_t fp, C6xInsn *in)
{
    int s = BIT(h, 0);
    int rs = BIT(hdr, 19) ? 16 : 0;
    int dsz = BITS(hdr, 18, 16);
    int br = BIT(hdr, 15);
    int sat = BIT(hdr, 14);
    int prot = BIT(hdr, 20);

    (void)addr;
    in->word = h;
    in->side = s;
    in->creg = 0;
    in->z = 0;
    in->x = 0;

    /* ---- .D unit memory: bits 2..1 = 10 ---- */
    if (BITS(h, 2, 1) == 2) {
        int t = BIT(h, 12);
        int ld = BIT(h, 3);
        int ptr = BITS(h, 8, 7) + 4;
        int sz = BIT(h, 9);
        int b1110 = BITS(h, 11, 10);
        int dw, mn, reg;

        if (b1110 == 3 && BIT(h, 15)) {
            /* Dstk: *B15[ucst5] */
            mn = ld ? MN_LDW : MN_STW;
            setmem(in, mn);
            in->dst = BITS(h, 6, 4) + rs;
            in->tside = t;
            in->src2 = 15;
            in->side = s;                       /* .D1/.D2 from s; base is B15 */
            in->s2side = 1;
            in->mode = 0x1;
            in->cst = (BITS(h, 9, 7) << 2) | BITS(h, 14, 13);
            in->prot = prot && ld;
            return true;
        }
        mn = cldst(dsz, sz, ld, &dw);
        if (dw) {
            int na = BIT(h, 4);
            if (na) {
                mn = ld ? MN_LDNDW : MN_STNDW;
            }
            reg = (BITS(h, 6, 5) << 1) + rs;
        } else {
            reg = BITS(h, 6, 4) + rs;
        }
        setmem(in, mn);
        in->dst = reg;
        in->tside = t;
        in->src2 = ptr;
        in->side = s;
        in->s2side = s;
        in->prot = prot && ld;
        if (dw && (mn == MN_LDNDW || mn == MN_STNDW)) {
            in->scaled = 0;
        }
        switch (b1110) {
        case 0: case 2:                         /* Doff4: *ptr[ucst4] */
            in->mode = 0x1;
            in->cst = (BIT(h, 11) << 3) | BITS(h, 15, 13);
            break;
        case 1:                                 /* Dind: *ptr[src1] */
            in->mode = 0x5;
            in->src1 = BITS(h, 15, 13) + rs;
            break;
        default:
            if (BIT(h, 14)) {                   /* Ddec: *--ptr[ucst2] */
                in->mode = 0x8;
            } else {                            /* Dinc: *ptr[ucst2]++ */
                in->mode = 0xb;
            }
            in->cst = BIT(h, 13) + 1;
            if (dw && (mn == MN_LDNDW || mn == MN_STNDW)) {
                in->scaled = 1;
            }
            break;
        }
        return true;
    }

    /* ---- .L 3-operand: bits 3..1 = 000 ---- */
    if (BITS(h, 3, 1) == 0) {
        int src1 = BITS(h, 15, 13) + rs, src2 = BITS(h, 9, 7) + rs, dst = BITS(h, 6, 4) + rs;
        in->x = BIT(h, 12);
        in->src2 = src2;
        in->dst = dst;
        if (!BIT(h, 10)) {                      /* L3 */
            int sub = BIT(h, 11);
            in->src1 = src1;
            return setform(in, sub ? (sat ? MN_SSUB : MN_SUB) : (sat ? MN_SADD : MN_ADD),
                           U_L, K_R1, K_R2, K_RD);
        }
        /* L3i: ADD scst, src2, dst */
        {
            int c3 = BITS(h, 15, 13), sn = BIT(h, 11);
            int v = sn ? (c3 - 8) : (c3 ? c3 : 8);
            in->src1 = v & 31;
            return setform(in, MN_ADD, U_L, K_C1S, K_R2, K_RD);
        }
    }

    /* ---- .L 2c: bits 3..1 = 100 ---- */
    if (BITS(h, 3, 1) == 4) {
        static const int ops[8] = { MN_AND, MN_OR, MN_XOR, MN_CMPEQ, MN_CMPLT, MN_CMPGT,
                                    MN_CMPLTU, MN_CMPGTU };
        if (!BIT(h, 10)) {
            return false;                       /* Ltbd: reserved */
        }
        in->x = BIT(h, 12);
        in->src1 = BITS(h, 15, 13) + rs;
        in->src2 = BITS(h, 9, 7) + rs;
        in->dst = BIT(h, 4);
        return setform(in, ops[(BIT(h, 11) << 2) | BITS(h, 6, 5)], U_L, K_R1, K_R2, K_RD);
    }

    /* ---- .M M3: bits 4..1 = 1111 ---- */
    if (BITS(h, 4, 1) == 0xf) {
        static const int ops[2][4] = { { MN_MPY, MN_MPYH, MN_MPYLH, MN_MPYHL },
                                       { MN_SMPY, MN_SMPYH, MN_SMPYLH, MN_SMPYHL } };
        in->x = BIT(h, 12);
        in->src1 = BITS(h, 15, 13) + rs;
        in->src2 = BITS(h, 9, 7) + rs;
        in->dst = BITS(h, 11, 10) * 2 + rs;
        return setform(in, ops[sat][BITS(h, 6, 5)], U_M, K_R1, K_R2, K_RD);
    }

    /* ---- .S with bits 3..1 = 101: branches (BR=1) or S3/S3i (BR=0) ---- */
    if (BITS(h, 3, 1) == 5) {
        if (br) {
            int b5 = BIT(h, 5), b4 = BIT(h, 4);
            in->unit = U_S;
            if (!b5 && b4) {                    /* Scs10: CALLP */
                in->mn = MN_CALLP;
                in->disp = SEXT(BITS(h, 15, 6), 10) * 4;
                in->n = 5;
                return true;
            }
            in->mn = MN_BNOP;
            in->x = 0xff;
            if (BITS(h, 15, 14) == 3) {         /* Sbu8 / Sbu8c */
                in->disp = BITS(h, 13, 6) * 2;
                in->n = 5;
            } else {                            /* Sbs7 / Sbs7c */
                in->disp = SEXT(BITS(h, 12, 6), 7) * 2;
                in->n = BITS(h, 15, 13);
            }
            if (b5) {                           /* conditional on A0 / B0 */
                in->creg = s ? 1 : 6;           /* creg 1 = B0, 6 = A0 */
                in->z = b4;
            }
            return true;
        }
        in->x = BIT(h, 12);
        in->src2 = BITS(h, 9, 7) + rs;
        in->dst = BITS(h, 6, 4) + rs;
        if (!BIT(h, 10)) {                      /* S3 */
            in->src1 = BITS(h, 15, 13) + rs;
            if (BIT(h, 11)) {
                return setform(in, MN_SUB, U_S, K_R1, K_R2, K_RD);
            }
            return setform(in, sat ? MN_SADD : MN_ADD, U_S, K_R1, K_R2, K_RD);
        }
        {                                       /* S3i: SHL / SHR src2, ucst5, dst */
            static const int c[8] = { 16, 1, 2, 3, 4, 5, 6, 8 };
            in->src1 = c[BITS(h, 15, 13)];
            return setform(in, BIT(h, 11) ? MN_SHR : MN_SHL, U_S, K_R2, K_C1U, K_RD);
        }
    }

    /* ---- .S Smvk8: bits 4..1 = 1001 ---- */
    if (BITS(h, 4, 1) == 9) {
        in->mn = MN_MVK;
        in->unit = U_S;
        in->dst = BITS(h, 9, 7) + rs;
        in->cst = (BIT(h, 10) << 7) | (BITS(h, 6, 5) << 5) | (BITS(h, 12, 11) << 3) | BITS(h, 15, 13);
        return true;
    }

    /* ---- .S Ssh5 / S2sh / Sc5 / S2ext: bits 4..1 = 0001 ---- */
    if (BITS(h, 4, 1) == 1) {
        int op = BITS(h, 6, 5);
        int u5 = (BITS(h, 12, 11) << 3) | BITS(h, 15, 13);
        int r = BITS(h, 9, 7) + rs;
        in->src2 = r;
        in->dst = r;
        if (BIT(h, 10)) {
            if (op != 3) {                      /* Ssh5 */
                static const int ops[2][3] = { { MN_SHL, MN_SHR, MN_SHRU },
                                               { MN_SHL, MN_SHR, MN_SSHL } };
                in->src1 = u5;
                return setform(in, ops[sat][op], U_S, K_R2, K_C1U, K_RD);
            }
            /* S2sh: SHL/SHR/SHRU/SSHL src2, src1, dst */
            {
                static const int ops[4] = { MN_SHL, MN_SHR, MN_SHRU, MN_SSHL };
                in->src1 = BITS(h, 15, 13) + rs;
                return setform(in, ops[BITS(h, 12, 11)], U_S, K_R2, K_R1, K_RD);
            }
        }
        if (op != 3) {                          /* Sc5 */
            in->unit = U_S;
            in->csta = u5;
            if (op == 0) {
                in->mn = MN_EXTUK;
                in->cstb = 31;
                in->dst = 0;
            } else {
                in->mn = op == 1 ? MN_SETK : MN_CLRK;
                in->cstb = u5;
            }
            return true;
        }
        /* S2ext */
        in->unit = U_S;
        in->dst = BITS(h, 15, 13) + rs;
        in->mn = BIT(h, 12) ? MN_EXTUK : MN_EXTK;
        in->csta = in->cstb = BIT(h, 11) ? 24 : 16;
        return true;
    }

    /* ---- bits 2..1 = 11: x2op/x5/x1 groups, LSD moves, loop buffer ---- */
    if (BITS(h, 2, 1) == 3) {
        int unit = BITS(h, 4, 3);               /* 0 L, 1 S, 2 D */
        int grp = BITS(h, 6, 5);
        static const int umap[3] = { U_L, U_S, U_D };

        if (grp == 0 || grp == 2) {             /* LSDmvto / LSDmvfr */
            int ms = BITS(h, 11, 10);
            if (unit == 3) {
                break_out:
                return false;
            }
            in->x = BIT(h, 12);
            if (grp == 0) {
                in->src2 = (ms << 3) | BITS(h, 9, 7);
                in->dst = BITS(h, 15, 13) + rs;
            } else {
                in->src2 = BITS(h, 9, 7) + rs;
                in->dst = (ms << 3) | BITS(h, 15, 13);
            }
            in->src1 = 0;
            if (umap[unit] == U_D) {
                return setform(in, MN_ADD, U_D, K_R2, K_C1U, K_RD) ||
                       setform(in, MN_ADD, U_D, K_R2, K_C1S, K_RD);
            }
            return setform(in, MN_ADD, umap[unit], K_C1S, K_R2, K_RD);
        }
        if (grp == 1) {
            if (unit == 3) {
                goto break_out;
            }
            if (BIT(h, 10)) {                   /* x5 */
                int u5 = (BITS(h, 12, 11) << 3) | BITS(h, 15, 13);
                in->dst = BITS(h, 9, 7) + rs;
                if (unit == 0) {                /* Lx5: MVK scst5 */
                    in->mn = MN_MVK;
                    in->unit = U_L;
                    in->cst = SEXT(u5, 5);
                    return true;
                }
                if (unit == 1) {                /* Sx5: ADDK ucst5 */
                    in->mn = MN_ADDK;
                    in->unit = U_S;
                    in->cst = u5;
                    return true;
                }
                in->src2 = 15;                  /* Dx5: ADDAW B15, ucst5, dst */
                in->side = 1;
                in->x = s ? 0 : 1;
                in->src1 = u5;
                in->side = s;
                return setform(in, MN_ADDAW, U_D, K_R2, K_C1U, K_RD);
            }
            in->src2 = BITS(h, 9, 7) + rs;
            if (unit == 0) {
                in->dst = BIT(h, 11);
                if (!BIT(h, 12)) {              /* Lx3c: CMPEQ ucst3, src2, dst */
                    in->src1 = BITS(h, 15, 13);
                    return setform(in, MN_CMPEQ, U_L, K_C1S, K_R2, K_RD);
                }
                {                               /* Lx1c */
                    static const int ops[4] = { MN_CMPLT, MN_CMPGT, MN_CMPLTU, MN_CMPGTU };
                    int mn = ops[BITS(h, 15, 14)];
                    in->src1 = BIT(h, 13);
                    return setform(in, mn, U_L, mn >= MN_CMPLTU || mn == MN_CMPGTU ? K_C1U : K_C1S,
                                   K_R2, K_RD) ||
                           setform(in, mn, U_L, K_C1U, K_R2, K_RD);
                }
            }
            /* Sx2op / Dx2op: ADD / SUB src1, src2, dst (src1 = dst) */
            in->x = BIT(h, 12);
            in->src1 = BITS(h, 15, 13) + rs;
            in->dst = in->src1;
            if (unit == 1) {
                return setform(in, BIT(h, 11) ? MN_SUB : MN_ADD, U_S, K_R1, K_R2, K_RD);
            }
            if (BIT(h, 11)) {
                return setform(in, MN_SUB, U_D, K_R1, K_R2, K_RD) ||
                       setform(in, MN_SUB, U_D, K_R2, K_R1, K_RD);
            }
            return setform(in, MN_ADD, U_D, K_R1, K_R2, K_RD) ||
                   setform(in, MN_ADD, U_D, K_R2, K_R1, K_RD);
        }
        /* grp 3 */
        {
            int b1210 = BITS(h, 12, 10);
            int r = BITS(h, 9, 7) + rs;
            if (unit == 3) {
                goto break_out;
            }
            if (b1210 == 6) {                   /* x1 group */
                int op = BITS(h, 15, 13);
                in->dst = r;
                in->src2 = r;
                switch (op) {
                case 0: case 1:                 /* MVK 0/1, dst */
                    in->mn = MN_MVK;
                    in->unit = umap[unit];
                    in->cst = op;
                    return true;
                case 2:                         /* SUB 0, src2, dst  (NEG) */
                    if (unit == 2) {
                        return false;
                    }
                    in->src1 = 0;
                    return setform(in, MN_SUB, umap[unit], K_C1S, K_R2, K_RD);
                case 3:
                    if (unit == 2) {            /* Dx1: SUB src2, 1, dst */
                        in->src1 = 1;
                        return setform(in, MN_SUB, U_D, K_R2, K_C1U, K_RD);
                    }
                    in->src1 = 31;              /* ADD -1, src2, dst */
                    return setform(in, MN_ADD, umap[unit], K_C1S, K_R2, K_RD);
                case 5:                         /* ADD src, 1, dst */
                    in->src1 = 1;
                    if (unit == 2) {
                        return setform(in, MN_ADD, U_D, K_R2, K_C1U, K_RD);
                    }
                    return setform(in, MN_ADD, umap[unit], K_C1S, K_R2, K_RD);
                case 6:
                    if (unit == 1) {            /* MVC Bsrc, ILC (always a B register) */
                        in->mn = MN_MVC;
                        in->unit = U_S;
                        in->n = 1;
                        in->src2 = r;
                        in->s2side = 1;
                        in->dst = CR_ILC;
                        in->src1 = 0;
                        return true;
                    }
                    return false;
                case 7:                         /* XOR 1, src, dst  (NOT?) */
                    in->src1 = 1;
                    if (unit == 2) {
                        return setform(in, MN_XOR, U_D, K_C1S, K_R2, K_RD);
                    }
                    return setform(in, MN_XOR, umap[unit], K_C1S, K_R2, K_RD);
                default:
                    return false;
                }
            }
            if (b1210 == 2) {                   /* LSDx1c: [cc] MVK ucst1, dst */
                static const uint8_t cr[4][2] = { { 6, 0 }, { 6, 1 }, { 1, 0 }, { 1, 1 } };
                int cc = BITS(h, 15, 14);
                in->mn = MN_MVK;
                in->unit = umap[unit];
                in->dst = r;
                in->cst = BIT(h, 13);
                in->creg = cr[cc][0];
                in->z = cr[cc][1];
                return true;
            }
            if (b1210 == 3 && unit == 2) {      /* Dx5p: ADDAW/SUBAW B15, ucst5, B15 */
                in->src2 = 15;
                in->dst = 15;
                in->s2side = in->dside = 1;
                in->src1 = (BITS(h, 9, 8) << 3) | BITS(h, 15, 13);
                return setform(in, BIT(h, 7) ? MN_SUBAW : MN_ADDAW, U_D, K_R2, K_C1U, K_RD);
            }
            if (unit == 0 && (b1210 == 3 || b1210 == 7)) {
                in->unit = U_N;
                if (BIT(h, 13)) {               /* Uspm: SPMASK / SPMASKR */
                    in->mn = b1210 == 7 ? MN_SPMASKR : MN_SPMASK;
                    /* cst bits: L1 L2 S1 S2 D1 D2 M1 M2 */
                    in->cst = BIT(h, 0) | BIT(h, 7) << 1 | BIT(h, 8) << 2 | BIT(h, 9) << 3 |
                              BIT(h, 14) << 4 | BIT(h, 15) << 5;
                    return true;
                }
                if (b1210 == 3) {               /* Uspl / Uspldr */
                    int ii = ((BIT(h, 14) << 3) | BITS(h, 9, 7)) + 1;
                    in->n = ii;
                    if (BIT(h, 15)) {
                        in->mn = MN_SPLOOPD;
                        in->creg = BIT(h, 0) ? 1 : 6;   /* [B0] / [A0] */
                        in->z = 0;
                    } else {
                        in->mn = BIT(h, 0) ? MN_SPLOOPD : MN_SPLOOP;
                    }
                    return true;
                }
                /* Uspk: SPKERNEL, fstg/fcyc field bit 5 = h0, 4-3 = h15-14, 2-0 = h9-7 */
                in->mn = MN_SPKERNEL;
                in->n = (BIT(h, 0) << 5) | (BITS(h, 15, 14) << 3) | BITS(h, 9, 7);
                return true;
            }
            if (unit == 1 && b1210 == 7 && BIT(h, 13)) {   /* MARK / SWBP n */
                in->mn = s ? MN_SWBP : MN_MARK;
                in->unit = U_N;
                in->n = (BITS(h, 15, 14) << 3) | BITS(h, 9, 7);
                return true;
            }
            if (unit == 1 && b1210 == 3) {      /* Unop: NOP N3 (bits 9-7, s ignored) */
                in->mn = MN_NOP;
                in->unit = U_N;
                in->n = BITS(h, 15, 13) + 1;
                return true;
            }
            if (unit == 2 && !BIT(h, 11)) {     /* Dpp: push/pop on B15, reg bits 10-7 */
                int dw = BIT(h, 15), ld = BIT(h, 14);
                setmem(in, dw ? (ld ? MN_LDDW : MN_STDW) : (ld ? MN_LDW : MN_STW));
                in->tside = BIT(h, 12);
                in->dst = BITS(h, 10, 7);
                if (dw) {
                    in->dst &= ~1u;
                }
                in->src2 = 15;
                in->s2side = 1;
                in->side = s;
                in->cst = BIT(h, 13) + 1;
                in->mode = ld ? 0x9 : 0xa;      /* *++B15[n] / *B15--[n] */
                in->prot = prot && ld;
                return true;
            }
            if (unit == 1 && BITS(h, 12, 11) == 0) {   /* Sx1b: BNOP src2, N3 */
                in->mn = MN_BNOP;
                in->unit = U_S;
                in->src2 = BITS(h, 10, 7);
                in->s2side = 1;
                in->n = BITS(h, 15, 13);
                in->x = 0;
                return true;
            }
            return false;
        }
    }
    return false;
}
