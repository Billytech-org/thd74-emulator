/*
 * C674x executor, included by c674x.c: instruction semantics, the pending
 * register-write pipeline, branches, interrupts and the SPLOOP buffer.
 *
 * Timing model: one execute packet issues per cycle. Every result is queued
 * with the cycle it becomes visible (issue + delay slots + 1), so code that
 * reads a register inside another instruction's delay slots sees the old
 * value, as compiled C6000 code expects. Loads and stores access memory at
 * issue; within a packet the loads go first. Memory stalls are not modelled.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define REG(s, n)   (c->r[((s) << 5) | ((n) & 31)])
#define CSR_GIE     (1u << 0)
#define CSR_PGIE    (1u << 1)
#define CSR_SAT     (1u << 9)
#define TSR_GIE     (1u << 0)
#define TSR_SGIE    (1u << 1)
#define TSR_SPLX    (1u << 14)

/* ------------------------------------------------------------ delay slots */

static uint8_t mn_delay[MN_COUNT];
static uint8_t mn_split[MN_COUNT];     /* pair result: low half one cycle before high */
static uint8_t mn_late[MN_COUNT];      /* stage (2-4) at which DP high halves are read */

static void init_delays(void)
{
    static const struct { int mn, d; } t[] = {
        { MN_LDB, 4 }, { MN_LDBU, 4 }, { MN_LDH, 4 }, { MN_LDHU, 4 }, { MN_LDW, 4 },
        { MN_LDNW, 4 }, { MN_LDDW, 4 }, { MN_LDNDW, 4 }, { MN_LL, 4 },
        { MN_MPY, 1 }, { MN_MPYU, 1 }, { MN_MPYUS, 1 }, { MN_MPYSU, 1 },
        { MN_MPYH, 1 }, { MN_MPYHU, 1 }, { MN_MPYHUS, 1 }, { MN_MPYHSU, 1 },
        { MN_MPYHL, 1 }, { MN_MPYHLU, 1 }, { MN_MPYHULS, 1 }, { MN_MPYHSLU, 1 },
        { MN_MPYLH, 1 }, { MN_MPYLHU, 1 }, { MN_MPYLUHS, 1 }, { MN_MPYLSHU, 1 },
        { MN_SMPY, 1 }, { MN_SMPYH, 1 }, { MN_SMPYHL, 1 }, { MN_SMPYLH, 1 },
        { MN_AVG2, 1 }, { MN_AVGU4, 1 }, { MN_BITC4, 1 }, { MN_BITR, 1 }, { MN_DEAL, 1 },
        { MN_SHFL, 1 }, { MN_ROTL, 1 }, { MN_SSHVL, 1 }, { MN_SSHVR, 1 },
        { MN_XPND2, 1 }, { MN_XPND4, 1 },
        { MN_MPY2, 3 }, { MN_SMPY2, 3 }, { MN_MPY2IR, 3 }, { MN_MPYSU4, 3 }, { MN_MPYU4, 3 },
        { MN_DOTP2, 3 }, { MN_DOTPN2, 3 }, { MN_DOTPRSU2, 3 },
        { MN_DOTPNRSU2, 3 }, { MN_DOTPU4, 3 }, { MN_DOTPSU4, 3 },
        { MN_MPYHI, 3 }, { MN_MPYLI, 3 }, { MN_MPYHIR, 3 }, { MN_MPYLIR, 3 },
        { MN_MPY32, 3 }, { MN_MPY32U, 3 }, { MN_MPY32SU, 3 }, { MN_MPY32US, 3 }, { MN_SMPY32, 3 },
        { MN_MVD, 3 }, { MN_GMPY, 3 }, { MN_GMPY4, 3 }, { MN_XORMPY, 3 },
        { MN_CMPY, 3 }, { MN_CMPYR, 3 }, { MN_CMPYR1, 3 }, { MN_DDOTP4, 3 },
        { MN_DDOTPH2, 3 }, { MN_DDOTPH2R, 3 }, { MN_DDOTPL2, 3 }, { MN_DDOTPL2R, 3 },
        { MN_ADDSP, 3 }, { MN_SUBSP, 3 }, { MN_MPYSP, 3 }, { MN_INTSP, 3 }, { MN_INTSPU, 3 },
        { MN_SPINT, 3 }, { MN_SPTRUNC, 3 }, { MN_DPSP, 3 }, { MN_DPINT, 3 }, { MN_DPTRUNC, 3 },
        { MN_SPDP, 1 }, { MN_ABSDP, 1 }, { MN_RCPDP, 1 }, { MN_RSQRDP, 1 },
        { MN_CMPEQDP, 1 }, { MN_CMPGTDP, 1 }, { MN_CMPLTDP, 1 },
        { MN_INTDP, 4 }, { MN_INTDPU, 4 }, { MN_MPYSP2DP, 4 }, { MN_ADDDP, 6 }, { MN_SUBDP, 6 },
        { MN_MPYSPDP, 6 }, { MN_MPYI, 8 }, { MN_MPYID, 9 }, { MN_MPYDP, 9 },
    };
    static const int split[] = { MN_ADDDP, MN_SUBDP, MN_MPYDP, MN_MPYSPDP, MN_MPYSP2DP, MN_MPYID,
                                 MN_INTDP, MN_INTDPU, MN_SPDP, MN_ABSDP, MN_RCPDP, MN_RSQRDP };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        mn_delay[t[i].mn] = t[i].d;
    }
    for (unsigned i = 0; i < sizeof(split) / sizeof(split[0]); i++) {
        mn_split[split[i]] = 1;
    }
    mn_late[MN_ADDDP] = mn_late[MN_SUBDP] = 2;
    mn_late[MN_CMPEQDP] = mn_late[MN_CMPGTDP] = mn_late[MN_CMPLTDP] = 2;
    mn_late[MN_MPYSPDP] = 2;
    mn_late[MN_MPYDP] = 4;
}

/* ------------------------------------------------------- register writes */

static void commit_slow(C674x *c, uint64_t upto);

static __attribute__((noinline)) void pend_slow(C674x *c, int reg, uint32_t val, uint64_t due)
{
    unsigned s, n;

    if (!c->npend && c->cycle > c->pend_done) {
        c->pend_done = c->cycle;                /* nothing pending: all done */
    }
    if (due <= c->pend_done) {
        due = c->pend_done + 1;                 /* run_deferred() times from the past: next commit */
    }
    if (due - c->pend_done > C6X_PW) {
        commit_slow(c, due - C6X_PW);           /* not reached: delays are at most 9 */
    }
    s = due & (C6X_PW - 1);
    n = c->pwn[s];
    if (n >= C6X_PWCAP) {
        c->halted = true;
        snprintf(c->halt_reason, sizeof(c->halt_reason), "pending write queue full");
        return;
    }
    c->pw[s][n].val = val;
    c->pw[s][n].reg = reg;
    c->pw[s][n].seq = c->pend_seq++;
    c->pwn[s] = n + 1;
    c->npend++;
}

static inline __attribute__((always_inline)) void pend(C674x *c, int reg, uint32_t val, int delay)
{
    uint64_t due = c->cycle + delay + 1;
    unsigned s = due & (C6X_PW - 1), n = c->pwn[s];

    if (__builtin_expect(due - c->pend_done - 1 >= C6X_PW || n >= C6X_PWCAP, 0)) {
        pend_slow(c, reg, val, due);
        return;
    }
    c->pw[s][n].val = val;
    c->pw[s][n].reg = reg;
    c->pw[s][n].seq = c->pend_seq++;
    c->pwn[s] = n + 1;
    c->npend++;
}

static inline __attribute__((always_inline)) void wr32(C674x *c, int side, int r, uint32_t v, int d)
{
    pend(c, (side << 5) | (r & 31), v, d);
}

static void wr64(C674x *c, int side, int r, uint64_t v, int d)
{
    wr32(c, side, r & ~1, (uint32_t)v, d);
    wr32(c, side, r | 1, (uint32_t)(v >> 32), d);
}

static void wr40(C674x *c, int side, int r, int64_t v, int d)
{
    wr32(c, side, r & ~1, (uint32_t)v, d);
    wr32(c, side, r | 1, (uint32_t)(v >> 32) & 0xff, d);
}

static uint32_t cr_read(C674x *c, int n)
{
    switch (n) {
    case CR_TSCL: {
        uint64_t t = c->cycle - c->tsc_base;
        c->tsch_latch = (uint32_t)(t >> 32);
        return (uint32_t)t;
    }
    case CR_TSCH:
        return c->tsch_latch;
    case CR_CSR:
        return (c->cr[CR_CSR] & ~CSR_GIE) | (c->cr[CR_TSR] & TSR_GIE);
    default:
        return n < CR_COUNT ? c->cr[n] : 0;
    }
}

static void cr_write(C674x *c, int n, uint32_t v)
{
    switch (n) {
    case CR_IFR:                                /* ISR: set flags */
        c->cr[CR_IFR] |= v & 0xfff2;
        break;
    case CR_ICR:
        c->cr[CR_IFR] &= ~(v & 0xfff2);
        break;
    case CR_IER:
        c->cr[CR_IER] = v | 1;
        break;
    case CR_CSR:
        c->cr[CR_CSR] = (c->cr[CR_CSR] & 0xffff0100) | (v & 0xfeff);
        c->cr[CR_TSR] = (c->cr[CR_TSR] & ~TSR_GIE) | (v & CSR_GIE);
        break;
    case CR_TSR:
        c->cr[CR_TSR] = v;
        c->cr[CR_CSR] = (c->cr[CR_CSR] & ~CSR_GIE) | (v & TSR_GIE);
        break;
    case CR_ISTP:
        c->cr[CR_ISTP] = v & 0xfffffc00;
        break;
    case CR_TSCL:
        c->tsc_base = c->cycle;
        break;
    case CR_EFR:                                /* ECR: clear exception flags */
        c->cr[CR_EFR] &= ~v;
        break;
    case CR_TSCH: case CR_DNUM: case CR_PCE1:
        break;
    default:
        if (n < CR_COUNT) {
            c->cr[n] = v;
        }
        break;
    }
}

static inline __attribute__((always_inline)) void commit_slot(C674x *c, unsigned s)
{
    const C6xPend *p = c->pw[s];
    unsigned n = c->pwn[s];

    for (unsigned i = 0; i < n; i++) {
        if (p[i].reg < 64) {
            c->r[p[i].reg] = p[i].val;
        } else {
            cr_write(c, p[i].reg - 64, p[i].val);
        }
    }
    c->pwn[s] = 0;
    c->npend -= n;
}

static int pend_seq_cmp(const void *a, const void *b)
{
    uint32_t x = ((const C6xPend *)a)->seq, y = ((const C6xPend *)b)->seq;
    return x < y ? -1 : x > y;
}

/* writes of several cycles: in issue order, as one list would have them */
static __attribute__((noinline)) void commit_merge(C674x *c, uint64_t span)
{
    C6xPend *all = c->pwall;   /* not on the stack: QEMU builds zero-fill locals */
    unsigned m = 0;

    for (uint64_t d = c->pend_done + 1; d <= c->pend_done + span; d++) {
        unsigned s = d & (C6X_PW - 1);
        memcpy(&all[m], c->pw[s], c->pwn[s] * sizeof(C6xPend));
        m += c->pwn[s];
        c->npend -= c->pwn[s];
        c->pwn[s] = 0;
    }
    qsort(all, m, sizeof(all[0]), pend_seq_cmp);
    for (unsigned i = 0; i < m; i++) {
        if (all[i].reg < 64) {
            c->r[all[i].reg] = all[i].val;
        } else {
            cr_write(c, all[i].reg - 64, all[i].val);
        }
    }
}

static void commit_slow(C674x *c, uint64_t upto)
{
    unsigned ns = 0, last = 0;
    uint64_t span = upto - c->pend_done;

    if (span > C6X_PW) {
        span = C6X_PW;
    }
    for (uint64_t d = c->pend_done + 1; ns < 2 && d <= c->pend_done + span; d++) {
        unsigned s = d & (C6X_PW - 1);
        if (c->pwn[s]) {
            ns++;
            last = s;
        }
    }
    if (ns == 1) {
        commit_slot(c, last);
    } else if (ns) {
        commit_merge(c, span);
    }
    if (upto - c->pend_done > C6X_PW) {
        /* everything (take_interrupt(): UINT64_MAX): the wheel is empty, so
         * it may count from the current cycle */
        upto = upto > c->cycle ? c->cycle : upto;
        if (upto < c->pend_done) {
            upto = c->pend_done;
        }
    }
    c->pend_done = upto;
}

/* make every write due up to cycle `upto` visible */
static inline __attribute__((always_inline)) void commit(C674x *c, uint64_t upto)
{
    if (upto <= c->pend_done) {
        return;
    }
    if (upto == c->pend_done + 1) {
        commit_slot(c, upto & (C6X_PW - 1));
        c->pend_done = upto;
        return;
    }
    commit_slow(c, upto);
}

/* ------------------------------------------------------------ arithmetic */

static int32_t sat32(C674x *c, int64_t v)
{
    if (v > INT32_MAX) {
        c->cr[CR_CSR] |= CSR_SAT;
        return INT32_MAX;
    }
    if (v < INT32_MIN) {
        c->cr[CR_CSR] |= CSR_SAT;
        return INT32_MIN;
    }
    return (int32_t)v;
}

static int64_t sat40(C674x *c, int64_t v)
{
    const int64_t mx = ((int64_t)1 << 39) - 1, mn = -((int64_t)1 << 39);
    if (v > mx) {
        c->cr[CR_CSR] |= CSR_SAT;
        return mx;
    }
    if (v < mn) {
        c->cr[CR_CSR] |= CSR_SAT;
        return mn;
    }
    return v;
}

static int16_t sat16(C674x *c, int32_t v)
{
    if (v > 32767) {
        c->cr[CR_CSR] |= CSR_SAT;
        return 32767;
    }
    if (v < -32768) {
        c->cr[CR_CSR] |= CSR_SAT;
        return -32768;
    }
    return (int16_t)v;
}

#define LO16(x)  ((int32_t)(int16_t)(x))
#define HI16(x)  ((int32_t)(int16_t)((x) >> 16))
#define ULO16(x) ((uint32_t)(uint16_t)(x))
#define UHI16(x) ((uint32_t)((uint32_t)(x) >> 16))
#define UB(x, i) (((uint32_t)(x) >> (8 * (i))) & 0xff)
#define SB(x, i) ((int32_t)(int8_t)((uint32_t)(x) >> (8 * (i))))
#define PK16(h, l) (((uint32_t)(h) << 16) | ((uint32_t)(l) & 0xffff))

static int64_t sx40(uint64_t v)
{
    return (int64_t)(v << 24) >> 24;
}

static uint32_t norm32(int32_t v)
{
    uint32_t u = v < 0 ? ~(uint32_t)v : (uint32_t)v;
    return u ? (uint32_t)__builtin_clz(u) - 1 : 31;
}

static uint32_t norm40(int64_t v)
{
    uint64_t u = (v < 0 ? ~(uint64_t)v : (uint64_t)v) & 0xffffffffffull;
    return u ? (uint32_t)__builtin_clzll(u) - 25 : 39;
}

static uint32_t gmpy(uint32_t a, uint32_t b, uint32_t poly, int bits)
{
    /* Galois field multiply of a (bits wide) by b, modulo poly (9 or 32 bits) */
    uint64_t acc = 0;
    for (int i = 0; i < 9 && i < 32; i++) {
        if (b & (1u << i)) {
            acc ^= (uint64_t)a << i;
        }
    }
    (void)bits;
    for (int i = 40; i >= 32; i--) {
        if (acc & ((uint64_t)1 << i)) {
            acc ^= ((uint64_t)poly << (i - 32)) | ((uint64_t)1 << i);
        }
    }
    return (uint32_t)acc;
}

static uint8_t gmpy8(uint8_t a, uint8_t b, uint32_t gfpgfr)
{
    int size = ((gfpgfr >> 24) & 7) + 1;
    uint32_t poly = (gfpgfr & 0xff) | (1u << size);
    uint32_t acc = 0;
    for (int i = 0; i < 8; i++) {
        if (b & (1u << i)) {
            acc ^= (uint32_t)a << i;
        }
    }
    for (int i = 15; i >= size; i--) {
        if (acc & (1u << i)) {
            acc ^= poly << (i - size);
        }
    }
    return (uint8_t)acc;
}

/* ---------------------------------------------------------------- float */

static float f32(uint32_t u)
{
    float f;
    if ((u & 0x7f800000) == 0) {
        u &= 0x80000000;                        /* denormal input -> 0 */
    }
    memcpy(&f, &u, 4);
    return f;
}

static uint32_t uf32(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    if ((u & 0x7f800000) == 0) {
        u &= 0x80000000;                        /* denormal result -> 0 */
    }
    return u;
}

static double f64(uint64_t u)
{
    double d;
    if ((u & 0x7ff0000000000000ull) == 0) {
        u &= 0x8000000000000000ull;
    }
    memcpy(&d, &u, 8);
    return d;
}

static uint64_t uf64(double d)
{
    uint64_t u;
    memcpy(&u, &d, 8);
    if ((u & 0x7ff0000000000000ull) == 0) {
        u &= 0x8000000000000000ull;
    }
    return u;
}

static double round_mode(C674x *c, double v, int side)
{
    int m = (c->cr[CR_FADCR] >> (side ? 25 : 9)) & 3;
    switch (m) {
    case 1: return trunc(v);
    case 2: return ceil(v);
    case 3: return floor(v);
    default: return nearbyint(v);
    }
}

static uint32_t to_int(double v)
{
    if (isnan(v)) {
        return 0x7fffffff;
    }
    if (v >= 2147483647.0) {
        return 0x7fffffff;
    }
    if (v <= -2147483648.0) {
        return 0x80000000;
    }
    return (uint32_t)(int32_t)v;
}

static uint32_t rcp_approx(float x)
{
    /* RCPSP: mantissa accurate to 8 bits */
    uint32_t u = uf32(1.0f / x);
    if ((u & 0x7f800000) != 0x7f800000) {
        u &= 0xffff8000;
    }
    return u;
}

/* -------------------------------------------------------------- operands */

typedef struct Ops {
    uint32_t v[3];          /* source values in assembly order */
    uint64_t w[3];          /* raw 64-bit pair values */
    bool pair[3];
    int n;                  /* number of sources */
    int dkind;              /* K_RD / K_PD / 0 */
} Ops;

static void get_ops(C674x *c, const C6xInsn *in, const C6xForm *f, Ops *o)
{
    int n = f->nops;
    o->dkind = 0;
    if (n && (f->k[n - 1] == K_RD || f->k[n - 1] == K_PD)) {
        o->dkind = f->k[n - 1];
        n--;
    }
    o->n = n;
    for (int i = 0; i < n && i < 3; i++) {
        o->pair[i] = false;
        o->w[i] = 0;
        switch (f->k[i]) {
        case K_R1: o->v[i] = REG(in->s1side, in->src1); break;
        case K_R2: o->v[i] = REG(in->s2side, in->src2); break;
        case K_RD: o->v[i] = REG(in->dside, in->dst); break;
        case K_P1:
            o->w[i] = ((uint64_t)REG(in->s1side, in->src1 | 1) << 32) | REG(in->s1side, in->src1 & ~1);
            o->v[i] = (uint32_t)o->w[i];
            o->pair[i] = true;
            break;
        case K_P2:
            o->w[i] = ((uint64_t)REG(in->s2side, in->src2 | 1) << 32) | REG(in->s2side, in->src2 & ~1);
            o->v[i] = (uint32_t)o->w[i];
            o->pair[i] = true;
            break;
        case K_PD:
            o->w[i] = ((uint64_t)REG(in->dside, in->dst | 1) << 32) | REG(in->dside, in->dst & ~1);
            o->v[i] = (uint32_t)o->w[i];
            o->pair[i] = true;
            break;
        case K_C1S: o->v[i] = SEXT(in->src1, 5); break;
        case K_C1U: o->v[i] = in->src1; break;
        case K_C2S: o->v[i] = SEXT(in->src2, 5); break;
        case K_C2U: o->v[i] = in->src2; break;
        default: o->v[i] = 0; break;
        }
    }
}

/* signed 40-bit view of source i (pair: 40-bit value, else sign-extended) */
static int64_t sl(const Ops *o, int i)
{
    return o->pair[i] ? sx40(o->w[i]) : (int64_t)(int32_t)o->v[i];
}

static uint64_t ul(const Ops *o, int i)
{
    return o->pair[i] ? (o->w[i] & 0xffffffffffull) : (uint64_t)o->v[i];
}

/* ---------------------------------------------------------- addressing */

/* circular addressing per AMR for A4-A7 / B4-B7 */
static uint32_t amr_add_slow(C674x *c, int side, int reg, uint32_t base, int32_t off)
{
    uint32_t amr = c->cr[CR_AMR];
    if (reg >= 4 && reg <= 7) {
        int mode = (amr >> (2 * (reg - 4) + (side ? 8 : 0))) & 3;
        if (mode == 1 || mode == 2) {
            int n = (amr >> (mode == 1 ? 16 : 21)) & 31;
            uint32_t size = n >= 31 ? 0 : (1u << (n + 1));
            if (size) {
                return (base & ~(size - 1)) | ((base + off) & (size - 1));
            }
        }
    }
    return base + off;
}

static inline uint32_t amr_add(C674x *c, int side, int reg, uint32_t base, int32_t off)
{
    if (!c->cr[CR_AMR]) {
        return base + off;                      /* linear addressing everywhere */
    }
    return amr_add_slow(c, side, reg, base, off);
}

/* ------------------------------------------------------------ cache model */

static void cache_fetch(C674x *c, uint32_t pc)
{
    C6xCacheSim *k = c->cache;
    uint32_t fp = pc & ~31u;
    int r = k->region[pc >> 24];
    if (fp == k->last_fp) {
        return;
    }
    k->last_fp = fp;
    k->fetch[r]++;
    if (r == C6X_MEM_L2 || r == C6X_MEM_EXT_CACHED) {
        uint32_t line = fp >> 5, *tag = &k->l1p_tag[line & 1023];
        if (*tag != line + 1) {
            *tag = line + 1;
            k->fetch_miss[r]++;
        }
    } else {
        k->fetch_miss[r]++;
    }
}

static void cache_data(C674x *c, uint32_t addr, bool ld)
{
    C6xCacheSim *k = c->cache;
    int r = k->region[addr >> 24];
    uint32_t line = addr >> 6, set = line & 255, *w = k->l1d_tag[set];
    bool hit;
    if (ld) {
        k->rd[r]++;
    } else {
        k->wr[r]++;
    }
    if (r != C6X_MEM_L2 && r != C6X_MEM_EXT_CACHED) {
        if (r == C6X_MEM_EXT_UNCACHED) {
            (ld ? k->rd_miss : k->wr_miss)[r]++;
        }
        return;
    }
    hit = w[0] == line + 1 || w[1] == line + 1;
    if (hit) {
        k->l1d_lru[set] = w[0] == line + 1;     /* the other way is older */
        return;
    }
    if (!ld) {
        k->wr_miss[r]++;                        /* write miss: write buffer, no allocate */
        return;
    }
    k->rd_miss[r]++;
    w[k->l1d_lru[set]] = line + 1;
    k->l1d_lru[set] ^= 1;
}

static inline __attribute__((always_inline)) void exec_mem_k(C674x *c, const C6xInsn *in, bool direct, int mn, bool ld)
{
    int bs = in->s2side, br = in->src2;
    uint32_t base = REG(bs, br), addr, upd = 0;
    int size = in->msize, sh = in->msh;
    int32_t off;
    int m = in->mode;
    bool modify = false;

    off = (m & 4) ? (int32_t)REG(bs, in->src1) : in->cst;
    off <<= sh;
    if (!(m & 1)) {
        off = -off;                             /* modes 0,4,8,a,c,e subtract */
    }
    switch (m) {
    case 0x0: case 0x1: case 0x4: case 0x5:     /* *+-R[off] */
        addr = amr_add(c, bs, br, base, off);
        break;
    case 0x8: case 0x9: case 0xc: case 0xd:     /* *--R / *++R: pre-modify */
        addr = upd = amr_add(c, bs, br, base, off);
        modify = true;
        break;
    default:                                    /* *R-- / *R++: post-modify */
        addr = base;
        upd = amr_add(c, bs, br, base, off);
        modify = true;
        break;
    }
    addr &= ~(uint32_t)in->amask;
    if (addr - c->watch_lo < c->watch_hi - c->watch_lo && c->watch && mn != MN_PLD) {
        c->watch(c, addr, size, ld);
    }
    if (c->cache && mn != MN_PLD) {
        cache_data(c, addr, ld);
        if (size == 8 && (addr & 63) > 56) {
            cache_data(c, addr + 8, ld);    /* non-aligned pair across lines */
        }
    }
    if (ld) {
        int ts = in->tside, d = in->dst;
        switch (mn) {
        case MN_LDB: wr32(c, ts, d, (uint32_t)(int32_t)(int8_t)mem_rd(c, addr, 1), 4); break;
        case MN_LDBU: wr32(c, ts, d, mem_rd(c, addr, 1), 4); break;
        case MN_LDH: wr32(c, ts, d, (uint32_t)(int32_t)(int16_t)mem_rd(c, addr, 2), 4); break;
        case MN_LDHU: wr32(c, ts, d, mem_rd(c, addr, 2), 4); break;
        case MN_LDDW: case MN_LDNDW: {
            const uint8_t *p = ram_ptr(c, addr, 8);   /* both words in one RAM range: one lookup */
            if (p) {
                wr32(c, ts, d & ~1, p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24, 4);
                wr32(c, ts, d | 1, p[4] | p[5] << 8 | p[6] << 16 | (uint32_t)p[7] << 24, 4);
                break;
            }
            wr32(c, ts, d & ~1, mem_rd(c, addr, 4), 4);
            wr32(c, ts, d | 1, mem_rd(c, addr + 4, 4), 4);
            break;
        }
        case MN_PLD:
            break;
        default:                                /* LDW, LDNW, LL */
            wr32(c, ts, d, mem_rd(c, addr, 4), 4);
            break;
        }
    } else {
        int ts = in->tside, d = in->dst;
        switch (mn) {
        case MN_STB: mem_wr(c, addr, REG(ts, d), 1); break;
        case MN_STH: mem_wr(c, addr, REG(ts, d), 2); break;
        case MN_STDW: case MN_STNDW: {
            uint8_t *p = ram_ptr(c, addr, 8);
            if (p) {
                uint32_t lo = REG(ts, d & ~1), hi = REG(ts, d | 1);
                p[0] = lo; p[1] = lo >> 8; p[2] = lo >> 16; p[3] = lo >> 24;
                p[4] = hi; p[5] = hi >> 8; p[6] = hi >> 16; p[7] = hi >> 24;
                break;
            }
            mem_wr(c, addr, REG(ts, d & ~1), 4);
            mem_wr(c, addr + 4, REG(ts, d | 1), 4);
            break;
        }
        default:
            mem_wr(c, addr, REG(ts, d), 4);
            break;
        }
    }
    if (modify) {
        if (direct) {
            REG(bs, br) = upd;                  /* epc_direct(): nothing else reads it */
        } else {
            wr32(c, bs, br, upd, 0);
        }
    }
}

#ifndef NO_FN
__attribute__((noinline))
#endif
static void exec_mem(C674x *c, const C6xInsn *in, bool direct)
{
    exec_mem_k(c, in, direct, in->mn, in->ld);
}

/* -------------------------------------------------------------- branches */

static void branch(C674x *c, uint32_t to)
{
    if (c->nbr < 8) {
        c->br[c->nbr].due = c->cycle + 6;
        c->br[c->nbr].to = to;
        c->nbr++;
    }
}

static bool cond_true(C674x *c, int creg, int z)
{
    static const int8_t cr[8] = { -1, 32, 33, 34, 1, 2, 0, -1 };
    if (!creg) {
        return true;
    }
    if (cr[creg] < 0) {
        return false;
    }
    return (c->r[(int)cr[creg]] == 0) == (z != 0);
}

/* ----------------------------------------------------------- instruction */

static void halt(C674x *c, const C6xInsn *in, const char *why)
{
    c->halted = true;
    snprintf(c->halt_reason, sizeof(c->halt_reason), "%s at %08x", why, in ? in->addr : c->pc);
}

static void exec_table(C674x *c, const C6xInsn *in, const uint32_t *dlo);

/* ----------------------------------------------------------- fast path */

/* run_plain()'s dispatch of an instruction (C6xInsn.xk) */
enum { XK_GEN, XK_FAST, XK_MEM, XK_NOP, XK_MVK, XK_MVKH,
       /* run_plain() records only: the same with the delay-0 result written
        * straight to the register file (epc_direct() decides) */
       XK_FASTD, XK_MVKD, XK_MVKHD, XK_MEMD };

/* the condition, from the decoded register index (C6xInsn.ccr) */
static inline __attribute__((always_inline)) bool cond_ccr(const C674x *c, const C6xInsn *in)
{
    return in->ccr == -1 || (in->ccr >= 0 && (c->r[in->ccr] == 0) == (in->z != 0));
}

/* SPMASK bit of an instruction's unit: L1 L2 S1 S2 D1 D2 M1 M2, -1 for none */
static int unit_bit(const C6xInsn *in)
{
    static const int8_t base[5] = { 0, 2, 6, 4, -1 };   /* L S M D N */
    int b = base[in->unit < 5 ? in->unit : 4];
    return b < 0 ? -1 : b + in->side;
}

/*
 * Common table forms whose operands and result are single 32-bit values
 * (no register pairs, no deferred DP stage). The results are those of the
 * same cases in exec_table(); the operands come straight from the fields
 * prep_fast() filled in at decode.
 */
static void prep_fast0(C6xInsn *in);
static void set_fn(C6xInsn *in);
static void prep_fast(C6xInsn *in)
{
    prep_fast0(in);
    set_fn(in);
}

static void prep_fast0(C6xInsn *in)
{
    const C6xForm *f;
    int n;

    in->fast = 0;
    in->xk = XK_GEN;
    {
        static const int8_t cr[8] = { -1, 32, 33, 34, 1, 2, 0, -2 };
        in->ccr = cr[in->creg & 7];
        if (in->creg == 0) {
            in->ccr = -1;
        }
    }
    if (in->mn != MN_INVALID && !in->form && in->unit == U_D && in->msize &&
        in->mn != MN_PLD && in->mn >= 0) {
        switch (in->mn) {
        case MN_LDB: case MN_LDBU: case MN_LDH: case MN_LDHU: case MN_LDW: case MN_LDNW:
        case MN_LDDW: case MN_LDNDW: case MN_STB: case MN_STH: case MN_STW: case MN_STNW:
        case MN_STDW: case MN_STNDW:
            in->xk = XK_MEM;
            break;
        default:
            break;
        }
    }
    /* hand-decoded forms exec_insn() runs in its own switch */
    if (in->form) {
    } else if (in->mn == MN_NOP) {
        in->xk = XK_NOP;
    } else if (in->mn == MN_MVK) {
        in->xk = XK_MVK;
    } else if (in->mn == MN_MVKH) {
        in->xk = XK_MVKH;
    }
    {
        int b = unit_bit(in);
        in->umask = b < 0 ? 0 : 1u << b;
    }
    /* loads and stores: offset scaling and address alignment (exec_mem) */
    in->msh = !in->scaled ? 0 : in->msize == 8 ? 3 : in->msize == 4 ? 2 : in->msize == 2 ? 1 : 0;
    in->amask = !in->aligned || in->msize <= 1 ? 0 : in->msize >= 4 ? (in->msize == 8 ? 7 : 3) : 1;
    if (!in->form) {
        return;
    }
    f = &c6x_forms[in->form];
    n = f->nops;
    if (n < 2 || n > 3 || f->k[n - 1] != K_RD) {
        return;
    }
    switch (in->mn) {
    case MN_ADD: case MN_ADDU: case MN_SUB: case MN_SUBU:
    case MN_AND: case MN_ANDN: case MN_OR: case MN_XOR:
    case MN_ADDSP: case MN_SUBSP: case MN_MPYSP:
    case MN_CMPEQ: case MN_CMPGT: case MN_CMPLT: case MN_CMPGTU: case MN_CMPLTU:
    case MN_CMPEQSP: case MN_CMPGTSP: case MN_CMPLTSP:
    case MN_ABSSP: case MN_INTSP: case MN_INTSPU: case MN_SPTRUNC: case MN_SPINT: case MN_RCPSP:
    case MN_EXT: case MN_EXTU: case MN_SET: case MN_CLR:
    case MN_SHL: case MN_SHR: case MN_SHRU: case MN_ROTL:
    case MN_ADD2: case MN_SUB2: case MN_PACK2: case MN_PACKH2: case MN_PACKHL2: case MN_PACKLH2:
    case MN_MVD: case MN_MPY: case MN_MPYU: case MN_MPYH: case MN_MPYHL: case MN_MPYLH:
    case MN_DOTP2: case MN_MPYI:
    case MN_ADDAB: case MN_ADDAH: case MN_ADDAW: case MN_ADDAD:
    case MN_SUBAB: case MN_SUBAH: case MN_SUBAW:
        break;
    default:
        return;
    }
    in->fb = 0xff;
    in->fcb = 0;
    for (int i = 0; i < n - 1; i++) {
        uint8_t r = 0xff;
        int32_t v = 0;
        switch (f->k[i]) {
        case K_R1: r = (in->s1side << 5) | (in->src1 & 31); break;
        case K_R2: r = (in->s2side << 5) | (in->src2 & 31); break;
        case K_C1S: v = SEXT(in->src1, 5); break;
        case K_C1U: v = in->src1; break;
        case K_C2S: v = SEXT(in->src2, 5); break;
        case K_C2U: v = in->src2; break;
        default: return;
        }
        if (i == 0) {
            in->fa = r;
            in->fca = v;
        } else {
            in->fb = r;
            in->fcb = v;
        }
    }
    in->fd = (in->dside << 5) | (in->dst & 31);
    in->fast = 1;
    in->xk = XK_FAST;
}

static inline __attribute__((always_inline)) void exec_fast(C674x *c, const C6xInsn *in, bool direct)
{
    uint32_t a = in->fa < 64 ? c->r[in->fa] : (uint32_t)in->fca;
    uint32_t b = in->fb < 64 ? c->r[in->fb] : (uint32_t)in->fcb;
    uint32_t r;

    switch (in->mn) {
    case MN_ADD: case MN_ADDU: r = a + b; break;
    case MN_SUB: case MN_SUBU: r = a - b; break;
    case MN_AND: r = a & b; break;
    case MN_ANDN: r = a & ~b; break;
    case MN_OR: r = a | b; break;
    case MN_XOR: r = a ^ b; break;
    case MN_ADDSP: r = uf32(f32(a) + f32(b)); break;
    case MN_SUBSP: r = uf32(f32(a) - f32(b)); break;
    case MN_MPYSP: r = uf32(f32(a) * f32(b)); break;
    case MN_CMPEQ: r = a == b; break;
    case MN_CMPGT: r = (int32_t)a > (int32_t)b; break;
    case MN_CMPLT: r = (int32_t)a < (int32_t)b; break;
    case MN_CMPGTU: r = a > b; break;
    case MN_CMPLTU: r = a < b; break;
    case MN_CMPEQSP: r = f32(a) == f32(b); break;
    case MN_CMPGTSP: r = f32(a) > f32(b); break;
    case MN_CMPLTSP: r = f32(a) < f32(b); break;
    case MN_ABSSP: r = uf32(f32(a)) & 0x7fffffff; break;
    case MN_INTSP: r = uf32((float)(int32_t)a); break;
    case MN_INTSPU: r = uf32((float)a); break;
    case MN_SPTRUNC: r = to_int(trunc(f32(a))); break;
    case MN_SPINT: r = to_int(round_mode(c, f32(a), in->side)); break;
    case MN_RCPSP: r = rcp_approx(f32(a)); break;
    case MN_EXT: r = (uint32_t)((int32_t)(a << ((b >> 5) & 31)) >> (b & 31)); break;
    case MN_EXTU: r = (a << ((b >> 5) & 31)) >> (b & 31); break;
    case MN_SET: case MN_CLR: {
        int lo = (b >> 5) & 31, hi = b & 31;
        uint32_t mask = hi >= lo ? (uint32_t)(((uint64_t)1 << (hi - lo + 1)) - 1) << lo : 0;
        r = in->mn == MN_SET ? (a | mask) : (a & ~mask);
        break;
    }
    case MN_SHL: {
        unsigned n = b & 0x3f;
        r = n > 31 ? 0 : a << n;
        break;
    }
    case MN_SHR: {
        unsigned n = b & 0x3f;
        r = (uint32_t)((int32_t)a >> (n > 31 ? 31 : n));
        break;
    }
    case MN_SHRU: {
        unsigned n = b & 0x3f;
        r = n > 31 ? 0 : a >> n;
        break;
    }
    case MN_ROTL: {
        unsigned n = b & 31;
        r = n ? (a << n) | (a >> (32 - n)) : a;
        break;
    }
    case MN_ADD2: r = PK16(HI16(a) + HI16(b), LO16(a) + LO16(b)); break;
    case MN_SUB2: r = PK16(HI16(a) - HI16(b), LO16(a) - LO16(b)); break;
    case MN_PACK2: r = PK16(a, b); break;
    case MN_PACKH2: r = PK16(a >> 16, b >> 16); break;
    case MN_PACKHL2: r = PK16(a >> 16, b); break;
    case MN_PACKLH2: r = PK16(a, b >> 16); break;
    case MN_MVD: r = a; break;
    case MN_MPY: r = (uint32_t)(LO16(a) * LO16(b)); break;
    case MN_MPYU: r = ULO16(a) * ULO16(b); break;
    case MN_MPYH: r = (uint32_t)(HI16(a) * HI16(b)); break;
    case MN_MPYHL: r = (uint32_t)(HI16(a) * LO16(b)); break;
    case MN_MPYLH: r = (uint32_t)(LO16(a) * HI16(b)); break;
    case MN_DOTP2: r = (uint32_t)(HI16(a) * HI16(b) + LO16(a) * LO16(b)); break;
    case MN_MPYI: r = a * b; break;
    case MN_ADDAB: case MN_ADDAH: case MN_ADDAW: case MN_ADDAD:
    case MN_SUBAB: case MN_SUBAH: case MN_SUBAW: {
        int sh = (in->mn == MN_ADDAB || in->mn == MN_SUBAB) ? 0 :
                 (in->mn == MN_ADDAH || in->mn == MN_SUBAH) ? 1 :
                 in->mn == MN_ADDAD ? 3 : 2;
        int32_t off = (int32_t)(b << sh);
        if (in->mn == MN_SUBAB || in->mn == MN_SUBAH || in->mn == MN_SUBAW) {
            off = -off;
        }
        r = c6x_forms[in->form].k[0] == K_R2 ? amr_add(c, in->s2side, in->src2, a, off) : a + off;
        break;
    }
    default:
        exec_table(c, in, NULL);
        return;
    }
    if (direct) {
        c->r[in->fd] = r;
    } else {
        pend(c, in->fd, r, mn_delay[in->mn]);
    }
}

/* returns the number of NOP cycles this instruction adds to its packet */
#ifdef MNSTAT
unsigned long mn_hist[MN_COUNT];
__attribute__((destructor)) static void mn_dump(void)
{
    FILE *f = fopen(getenv("MNSTAT_OUT") ? getenv("MNSTAT_OUT") : "/dev/null", "w");
    for (int i = 0; f && i < MN_COUNT; i++) if (mn_hist[i]) fprintf(f, "%lu %s\n", mn_hist[i], c674x_mn_name(i));
    if (f) fclose(f);
}
#endif
#ifdef PCSTAT
/* execute packets per address (run_plain and step) and the DSP's counters,
 * dumped at exit to $PCSTAT_OUT */
static unsigned long pc_hist[1 << 20];
static C674x *pc_cpu;
__attribute__((destructor)) static void pc_dump(void)
{
    FILE *f = fopen(getenv("PCSTAT_OUT") ? getenv("PCSTAT_OUT") : "/dev/null", "w");
    if (f && pc_cpu) fprintf(f, "# cycle %llu insns %llu packets %llu nop_cycles %llu idle_cycles %llu ints %llu\n",
        (unsigned long long)pc_cpu->cycle, (unsigned long long)pc_cpu->insns, (unsigned long long)pc_cpu->packets,
        (unsigned long long)pc_cpu->nop_cycles, (unsigned long long)pc_cpu->idle_cycles, (unsigned long long)pc_cpu->ints_taken);
    for (int i = 0; f && i < (1 << 20); i++) if (pc_hist[i]) fprintf(f, "%lu %05x\n", pc_hist[i], i << 1);
    if (f) fclose(f);
}
#define PC_COUNT(c, pc) (pc_cpu = (c), pc_hist[((pc) >> 1) & 0xfffff]++)
#else
#define PC_COUNT(c, pc) ((void)0)
#endif
static int exec_insn(C674x *c, const C6xInsn *in, uint32_t next_pc)
{
    int s = in->side;
#ifdef MNSTAT
    mn_hist[in->mn]++;
#endif

    if (in->mn == MN_INVALID) {
        halt(c, in, "invalid instruction");
        return 0;
    }
    /* BNOP inserts its NOPs whatever the condition */
    if (in->mn == MN_BNOP) {
        if (cond_true(c, in->creg, in->z)) {
            branch(c, in->x == 0xff ? (in->addr & ~31u) + in->disp : REG(in->s2side, in->src2));
        }
        return in->n;
    }
    if (!cond_true(c, in->creg, in->z)) {
        /*
         * A protected load (header PROT) adds its four NOP cycles whatever
         * the condition, like BNOP (SPRUFE8B 3.10: "four cycles of NOP are
         * added after each LD instruction"). Compiled code relies on it: a
         * false [!A0] LDBU fills the delay slots of a taken [A0] B.
         */
        return in->mn == MN_NOP ? in->n - 1 : in->prot ? 4 : 0;
    }
    if (in->fast) {
        exec_fast(c, in, false);
        return 0;
    }
    if (in->form) {
        if (mn_late[in->mn] && c->ndfr < 8) {
            /* capture the low halves now (E1); the rest runs at the late stage */
            const C6xForm *f = &c6x_forms[in->form];
            typeof(c->dfr[0]) *d = &c->dfr[c->ndfr++];
            d->when = c->cycle + mn_late[in->mn] - 1;
            d->issue = c->cycle;
            d->insn = *in;
            for (int i = 0; i < f->nops && i < 3; i++) {
                d->lo[i] = f->k[i] == K_P1 ? REG(in->s1side, in->src1 & ~1) :
                           f->k[i] == K_P2 ? REG(in->s2side, in->src2 & ~1) :
                           f->k[i] == K_R1 ? REG(in->s1side, in->src1) :
                           f->k[i] == K_R2 ? REG(in->s2side, in->src2) : 0;
            }
            return 0;
        }
        exec_table(c, in, NULL);
        return 0;
    }
    switch (in->mn) {
    case MN_LDB: case MN_LDBU: case MN_LDH: case MN_LDHU: case MN_LDW: case MN_LDNW:
    case MN_LDDW: case MN_LDNDW: case MN_STB: case MN_STH: case MN_STW: case MN_STNW:
    case MN_STDW: case MN_STNDW: case MN_PLD:
        exec_mem(c, in, false);
        return in->prot ? 4 : 0;
    case MN_ADDABL: case MN_ADDAHL: case MN_ADDAWL: {
        int sh = in->mn == MN_ADDABL ? 0 : in->mn == MN_ADDAHL ? 1 : 2;
        wr32(c, in->dside, in->dst, REG(1, in->src2) + ((uint32_t)in->cst << sh), 0);
        return 0;
    }
    case MN_B:
        if (in->n == 0xff) {
            branch(c, (in->addr & ~31u) + in->disp);
        } else if (in->n == 0xfe) {
            if (in->src2 == 6) {                /* B IRP: return from interrupt */
                branch(c, c->cr[CR_IRP]);
                c->cr[CR_TSR] = c->cr[CR_ITSR];
                c->cr[CR_CSR] = (c->cr[CR_CSR] & ~CSR_GIE) | ((c->cr[CR_CSR] >> 1) & 1);
                c->cr[CR_TSR] = (c->cr[CR_TSR] & ~TSR_GIE) | (c->cr[CR_CSR] & CSR_GIE);
            } else {
                branch(c, c->cr[CR_NRP]);
                c->cr[CR_TSR] = c->cr[CR_NTSR];
            }
        } else {
            branch(c, REG(in->s2side, in->src2));
        }
        return 0;
    case MN_CALLP:
        branch(c, (in->addr & ~31u) + in->disp);
        wr32(c, s, 3, next_pc, 0);
        return 5;
    case MN_BDEC: case MN_BPOS: {
        int32_t v = (int32_t)REG(s, in->dst);
        if (v >= 0) {
            branch(c, (in->addr & ~31u) + in->disp);
            if (in->mn == MN_BDEC) {
                wr32(c, s, in->dst, (uint32_t)(v - 1), 0);
            }
        }
        return 0;
    }
    case MN_ADDKPC:
        wr32(c, s, in->dst, (in->addr & ~31u) + in->disp, 0);
        return in->n;
    case MN_MVK:
        wr32(c, in->dside, in->dst, (uint32_t)in->cst, 0);
        return 0;
    case MN_MVKH:
        wr32(c, in->dside, in->dst, (REG(in->dside, in->dst) & 0xffff) | ((uint32_t)in->cst & 0xffff0000), 0);
        return 0;
    case MN_ADDK:
        wr32(c, in->dside, in->dst, REG(in->dside, in->dst) + (uint32_t)in->cst, 0);
        return 0;
    case MN_EXTK: case MN_EXTUK: case MN_SETK: case MN_CLRK: {
        uint32_t v = REG(in->s2side, in->src2);
        int a = in->csta, b = in->cstb;
        uint32_t r;
        if (in->mn == MN_EXTK) {
            r = (uint32_t)((int32_t)(v << a) >> b);
        } else if (in->mn == MN_EXTUK) {
            r = (v << a) >> b;
        } else {
            uint32_t mask = b >= a ? (uint32_t)(((uint64_t)1 << (b - a + 1)) - 1) << a : 0;
            r = in->mn == MN_SETK ? (v | mask) : (v & ~mask);
        }
        wr32(c, in->dside, in->dst, r, 0);
        return 0;
    }
    case MN_MVC:
        if (in->n) {                            /* to control register */
            pend(c, 64 + in->dst, REG(in->s2side, in->src2), 0);
        } else {
            wr32(c, in->dside, in->dst, cr_read(c, in->src2), 0);
        }
        return 0;
    case MN_NOP:
        return in->n - 1;
    case MN_IDLE:
        c->idle = true;
        return 0;
    case MN_DINT:
        c->cr[CR_TSR] = (c->cr[CR_TSR] & ~TSR_SGIE) | ((c->cr[CR_TSR] & TSR_GIE) << 1);
        c->cr[CR_TSR] &= ~TSR_GIE;
        c->cr[CR_CSR] &= ~CSR_GIE;
        return 0;
    case MN_RINT:
        c->cr[CR_TSR] = (c->cr[CR_TSR] & ~TSR_GIE) | ((c->cr[CR_TSR] & TSR_SGIE) >> 1);
        c->cr[CR_CSR] = (c->cr[CR_CSR] & ~CSR_GIE) | (c->cr[CR_TSR] & TSR_GIE);
        return 0;
    case MN_SPLOOP: case MN_SPLOOPD: case MN_SPLOOPW: case MN_SPKERNEL: case MN_SPKERNELR:
    case MN_SPMASK: case MN_SPMASKR: case MN_MARK: case MN_DDBG: case MN_EDBG:
        return 0;                               /* handled by the packet / no effect */
    case MN_SWE: case MN_SWENR:
        halt(c, in, "software exception");
        return 0;
    case MN_SWBP:
        halt(c, in, "software breakpoint");
        return 0;
    default:
        halt(c, in, "unimplemented instruction");
        return 0;
    }
}

/* exec_insn() with the common forms dispatched inline (C6xInsn.xk) */
static inline __attribute__((always_inline)) int exec_xk(C674x *c, const C6xInsn *in, uint32_t next_pc)
{
    switch (in->xk) {
    case XK_FAST:
        if (cond_ccr(c, in)) {
            exec_fast(c, in, false);
        }
        return 0;
    case XK_MEMD:
        if (cond_ccr(c, in)) {
            exec_mem(c, in, true);
        }
        return in->prot ? 4 : 0;
    case XK_FASTD:
        if (cond_ccr(c, in)) {
            exec_fast(c, in, true);
        }
        return 0;
    case XK_MVKD:
        if (!cond_ccr(c, in)) {
            return in->prot ? 4 : 0;
        }
        REG(in->dside, in->dst) = (uint32_t)in->cst;
        return 0;
    case XK_MVKHD:
        if (!cond_ccr(c, in)) {
            return in->prot ? 4 : 0;
        }
        REG(in->dside, in->dst) = (REG(in->dside, in->dst) & 0xffff) | ((uint32_t)in->cst & 0xffff0000);
        return 0;
    case XK_MEM:
        if (cond_ccr(c, in)) {
            exec_mem(c, in, false);
        }
        return in->prot ? 4 : 0;
    case XK_NOP:                                /* as exec_insn(): whatever the condition */
        return in->n - 1;
    case XK_MVK:
        if (!cond_ccr(c, in)) {
            return in->prot ? 4 : 0;
        }
        wr32(c, in->dside, in->dst, (uint32_t)in->cst, 0);
        return 0;
    case XK_MVKH:
        if (!cond_ccr(c, in)) {
            return in->prot ? 4 : 0;
        }
        wr32(c, in->dside, in->dst, (REG(in->dside, in->dst) & 0xffff) | ((uint32_t)in->cst & 0xffff0000), 0);
        return 0;
    default:
        return exec_insn(c, in, next_pc);
    }
}


#ifndef NO_FN
/*
 * Threaded dispatch: each instruction carries its handler (C6xInsn.fn),
 * picked by set_fn() from the dispatch kind, the mnemonic, the operand kinds
 * (both registers or not), the condition (none or a register) and, for the
 * fast ALU forms, whether the result goes straight to the register file
 * (epc_direct). The bodies are those of exec_fast() / exec_xk(); anything
 * without a handler of its own goes through exec_xk().
 */
static inline __attribute__((always_inline)) uint32_t fn_setclr(uint32_t a, uint32_t b, int set)
{
    int lo = (b >> 5) & 31, hi = b & 31;
    uint32_t mask = hi >= lo ? (uint32_t)(((uint64_t)1 << (hi - lo + 1)) - 1) << lo : 0;
    return set ? (a | mask) : (a & ~mask);
}
#define FN_CC(c, in) ((c)->r[(in)->ccr] == 0) == ((in)->z != 0)
#define FN_A(c, in) ((in)->fa < 64 ? (c)->r[(in)->fa] : (uint32_t)(in)->fca)
#define FN_B(c, in) ((in)->fb < 64 ? (c)->r[(in)->fb] : (uint32_t)(in)->fcb)
#ifdef FN_SWITCH
#define FN_INL inline __attribute__((always_inline))
#else
#define FN_INL
#endif
#define FN_OP(NAME, EXPR, D) \
static FN_INL int fn_##NAME##_gu(C674x *c, const C6xInsn *in, uint32_t np) \
{ uint32_t a = FN_A(c, in), b = FN_B(c, in); (void)b; pend(c, in->fd, (EXPR), D); return 0; } \
static FN_INL int fn_##NAME##_gc(C674x *c, const C6xInsn *in, uint32_t np) \
{ if (FN_CC(c, in)) { uint32_t a = FN_A(c, in), b = FN_B(c, in); (void)b; pend(c, in->fd, (EXPR), D); } return 0; } \
static FN_INL int fn_##NAME##_ru(C674x *c, const C6xInsn *in, uint32_t np) \
{ uint32_t a = c->r[in->fa], b = c->r[in->fb]; (void)b; pend(c, in->fd, (EXPR), D); return 0; } \
static FN_INL int fn_##NAME##_rc(C674x *c, const C6xInsn *in, uint32_t np) \
{ if (FN_CC(c, in)) { uint32_t a = c->r[in->fa], b = c->r[in->fb]; (void)b; pend(c, in->fd, (EXPR), D); } return 0; } \
static FN_INL int fn_##NAME##_gud(C674x *c, const C6xInsn *in, uint32_t np) \
{ uint32_t a = FN_A(c, in), b = FN_B(c, in); (void)b; c->r[in->fd] = (EXPR); return 0; } \
static FN_INL int fn_##NAME##_gcd(C674x *c, const C6xInsn *in, uint32_t np) \
{ if (FN_CC(c, in)) { uint32_t a = FN_A(c, in), b = FN_B(c, in); (void)b; c->r[in->fd] = (EXPR); } return 0; } \
static FN_INL int fn_##NAME##_rud(C674x *c, const C6xInsn *in, uint32_t np) \
{ uint32_t a = c->r[in->fa], b = c->r[in->fb]; (void)b; c->r[in->fd] = (EXPR); return 0; } \
static FN_INL int fn_##NAME##_rcd(C674x *c, const C6xInsn *in, uint32_t np) \
{ if (FN_CC(c, in)) { uint32_t a = c->r[in->fa], b = c->r[in->fb]; (void)b; c->r[in->fd] = (EXPR); } return 0; }

#define FN_OPS(X) \
    X(ADD, a + b, 0) \
    X(ADDU, a + b, 0) \
    X(SUB, a - b, 0) \
    X(SUBU, a - b, 0) \
    X(AND, a & b, 0) \
    X(ANDN, a & ~b, 0) \
    X(OR, a | b, 0) \
    X(XOR, a ^ b, 0) \
    X(ADDSP, uf32(f32(a) + f32(b)), 3) \
    X(SUBSP, uf32(f32(a) - f32(b)), 3) \
    X(MPYSP, uf32(f32(a) * f32(b)), 3) \
    X(CMPEQ, a == b, 0) \
    X(CMPGT, (int32_t)a > (int32_t)b, 0) \
    X(CMPLT, (int32_t)a < (int32_t)b, 0) \
    X(CMPGTU, a > b, 0) \
    X(CMPLTU, a < b, 0) \
    X(CMPEQSP, f32(a) == f32(b), 0) \
    X(CMPGTSP, f32(a) > f32(b), 0) \
    X(CMPLTSP, f32(a) < f32(b), 0) \
    X(ABSSP, uf32(f32(a)) & 0x7fffffff, 0) \
    X(INTSP, uf32((float)(int32_t)a), 3) \
    X(INTSPU, uf32((float)a), 3) \
    X(SPTRUNC, to_int(trunc(f32(a))), 3) \
    X(SPINT, to_int(round_mode(c, f32(a), in->side)), 3) \
    X(RCPSP, rcp_approx(f32(a)), 0) \
    X(EXT, (uint32_t)((int32_t)(a << ((b >> 5) & 31)) >> (b & 31)), 0) \
    X(EXTU, (a << ((b >> 5) & 31)) >> (b & 31), 0) \
    X(SET, fn_setclr(a, b, 1), 0) \
    X(CLR, fn_setclr(a, b, 0), 0) \
    X(SHL, (b & 0x3f) > 31 ? 0 : a << (b & 0x3f), 0) \
    X(SHR, (uint32_t)((int32_t)a >> ((b & 0x3f) > 31 ? 31 : (b & 0x3f))), 0) \
    X(SHRU, (b & 0x3f) > 31 ? 0 : a >> (b & 0x3f), 0) \
    X(ROTL, (b & 31) ? (a << (b & 31)) | (a >> (32 - (b & 31))) : a, 1) \
    X(ADD2, PK16(HI16(a) + HI16(b), LO16(a) + LO16(b)), 0) \
    X(SUB2, PK16(HI16(a) - HI16(b), LO16(a) - LO16(b)), 0) \
    X(PACK2, PK16(a, b), 0) \
    X(PACKH2, PK16(a >> 16, b >> 16), 0) \
    X(PACKHL2, PK16(a >> 16, b), 0) \
    X(PACKLH2, PK16(a, b >> 16), 0) \
    X(MVD, a, 3) \
    X(MPY, (uint32_t)(LO16(a) * LO16(b)), 1) \
    X(MPYU, ULO16(a) * ULO16(b), 1) \
    X(MPYH, (uint32_t)(HI16(a) * HI16(b)), 1) \
    X(MPYHL, (uint32_t)(HI16(a) * LO16(b)), 1) \
    X(MPYLH, (uint32_t)(LO16(a) * HI16(b)), 1) \
    X(DOTP2, (uint32_t)(HI16(a) * HI16(b) + LO16(a) * LO16(b)), 3) \
    X(MPYI, a * b, 8)
FN_OPS(FN_OP)

typedef int (*C6xFn)(C674x *, const C6xInsn *, uint32_t);
static const struct { int mn, d; C6xFn f[8]; } fn_ops[] = {
    { MN_ADD, 0, { fn_ADD_gu, fn_ADD_gc, fn_ADD_ru, fn_ADD_rc, fn_ADD_gud, fn_ADD_gcd, fn_ADD_rud, fn_ADD_rcd } },
    { MN_ADDU, 0, { fn_ADDU_gu, fn_ADDU_gc, fn_ADDU_ru, fn_ADDU_rc, fn_ADDU_gud, fn_ADDU_gcd, fn_ADDU_rud, fn_ADDU_rcd } },
    { MN_SUB, 0, { fn_SUB_gu, fn_SUB_gc, fn_SUB_ru, fn_SUB_rc, fn_SUB_gud, fn_SUB_gcd, fn_SUB_rud, fn_SUB_rcd } },
    { MN_SUBU, 0, { fn_SUBU_gu, fn_SUBU_gc, fn_SUBU_ru, fn_SUBU_rc, fn_SUBU_gud, fn_SUBU_gcd, fn_SUBU_rud, fn_SUBU_rcd } },
    { MN_AND, 0, { fn_AND_gu, fn_AND_gc, fn_AND_ru, fn_AND_rc, fn_AND_gud, fn_AND_gcd, fn_AND_rud, fn_AND_rcd } },
    { MN_ANDN, 0, { fn_ANDN_gu, fn_ANDN_gc, fn_ANDN_ru, fn_ANDN_rc, fn_ANDN_gud, fn_ANDN_gcd, fn_ANDN_rud, fn_ANDN_rcd } },
    { MN_OR, 0, { fn_OR_gu, fn_OR_gc, fn_OR_ru, fn_OR_rc, fn_OR_gud, fn_OR_gcd, fn_OR_rud, fn_OR_rcd } },
    { MN_XOR, 0, { fn_XOR_gu, fn_XOR_gc, fn_XOR_ru, fn_XOR_rc, fn_XOR_gud, fn_XOR_gcd, fn_XOR_rud, fn_XOR_rcd } },
    { MN_ADDSP, 3, { fn_ADDSP_gu, fn_ADDSP_gc, fn_ADDSP_ru, fn_ADDSP_rc, fn_ADDSP_gud, fn_ADDSP_gcd, fn_ADDSP_rud, fn_ADDSP_rcd } },
    { MN_SUBSP, 3, { fn_SUBSP_gu, fn_SUBSP_gc, fn_SUBSP_ru, fn_SUBSP_rc, fn_SUBSP_gud, fn_SUBSP_gcd, fn_SUBSP_rud, fn_SUBSP_rcd } },
    { MN_MPYSP, 3, { fn_MPYSP_gu, fn_MPYSP_gc, fn_MPYSP_ru, fn_MPYSP_rc, fn_MPYSP_gud, fn_MPYSP_gcd, fn_MPYSP_rud, fn_MPYSP_rcd } },
    { MN_CMPEQ, 0, { fn_CMPEQ_gu, fn_CMPEQ_gc, fn_CMPEQ_ru, fn_CMPEQ_rc, fn_CMPEQ_gud, fn_CMPEQ_gcd, fn_CMPEQ_rud, fn_CMPEQ_rcd } },
    { MN_CMPGT, 0, { fn_CMPGT_gu, fn_CMPGT_gc, fn_CMPGT_ru, fn_CMPGT_rc, fn_CMPGT_gud, fn_CMPGT_gcd, fn_CMPGT_rud, fn_CMPGT_rcd } },
    { MN_CMPLT, 0, { fn_CMPLT_gu, fn_CMPLT_gc, fn_CMPLT_ru, fn_CMPLT_rc, fn_CMPLT_gud, fn_CMPLT_gcd, fn_CMPLT_rud, fn_CMPLT_rcd } },
    { MN_CMPGTU, 0, { fn_CMPGTU_gu, fn_CMPGTU_gc, fn_CMPGTU_ru, fn_CMPGTU_rc, fn_CMPGTU_gud, fn_CMPGTU_gcd, fn_CMPGTU_rud, fn_CMPGTU_rcd } },
    { MN_CMPLTU, 0, { fn_CMPLTU_gu, fn_CMPLTU_gc, fn_CMPLTU_ru, fn_CMPLTU_rc, fn_CMPLTU_gud, fn_CMPLTU_gcd, fn_CMPLTU_rud, fn_CMPLTU_rcd } },
    { MN_CMPEQSP, 0, { fn_CMPEQSP_gu, fn_CMPEQSP_gc, fn_CMPEQSP_ru, fn_CMPEQSP_rc, fn_CMPEQSP_gud, fn_CMPEQSP_gcd, fn_CMPEQSP_rud, fn_CMPEQSP_rcd } },
    { MN_CMPGTSP, 0, { fn_CMPGTSP_gu, fn_CMPGTSP_gc, fn_CMPGTSP_ru, fn_CMPGTSP_rc, fn_CMPGTSP_gud, fn_CMPGTSP_gcd, fn_CMPGTSP_rud, fn_CMPGTSP_rcd } },
    { MN_CMPLTSP, 0, { fn_CMPLTSP_gu, fn_CMPLTSP_gc, fn_CMPLTSP_ru, fn_CMPLTSP_rc, fn_CMPLTSP_gud, fn_CMPLTSP_gcd, fn_CMPLTSP_rud, fn_CMPLTSP_rcd } },
    { MN_ABSSP, 0, { fn_ABSSP_gu, fn_ABSSP_gc, fn_ABSSP_ru, fn_ABSSP_rc, fn_ABSSP_gud, fn_ABSSP_gcd, fn_ABSSP_rud, fn_ABSSP_rcd } },
    { MN_INTSP, 3, { fn_INTSP_gu, fn_INTSP_gc, fn_INTSP_ru, fn_INTSP_rc, fn_INTSP_gud, fn_INTSP_gcd, fn_INTSP_rud, fn_INTSP_rcd } },
    { MN_INTSPU, 3, { fn_INTSPU_gu, fn_INTSPU_gc, fn_INTSPU_ru, fn_INTSPU_rc, fn_INTSPU_gud, fn_INTSPU_gcd, fn_INTSPU_rud, fn_INTSPU_rcd } },
    { MN_SPTRUNC, 3, { fn_SPTRUNC_gu, fn_SPTRUNC_gc, fn_SPTRUNC_ru, fn_SPTRUNC_rc, fn_SPTRUNC_gud, fn_SPTRUNC_gcd, fn_SPTRUNC_rud, fn_SPTRUNC_rcd } },
    { MN_SPINT, 3, { fn_SPINT_gu, fn_SPINT_gc, fn_SPINT_ru, fn_SPINT_rc, fn_SPINT_gud, fn_SPINT_gcd, fn_SPINT_rud, fn_SPINT_rcd } },
    { MN_RCPSP, 0, { fn_RCPSP_gu, fn_RCPSP_gc, fn_RCPSP_ru, fn_RCPSP_rc, fn_RCPSP_gud, fn_RCPSP_gcd, fn_RCPSP_rud, fn_RCPSP_rcd } },
    { MN_EXT, 0, { fn_EXT_gu, fn_EXT_gc, fn_EXT_ru, fn_EXT_rc, fn_EXT_gud, fn_EXT_gcd, fn_EXT_rud, fn_EXT_rcd } },
    { MN_EXTU, 0, { fn_EXTU_gu, fn_EXTU_gc, fn_EXTU_ru, fn_EXTU_rc, fn_EXTU_gud, fn_EXTU_gcd, fn_EXTU_rud, fn_EXTU_rcd } },
    { MN_SET, 0, { fn_SET_gu, fn_SET_gc, fn_SET_ru, fn_SET_rc, fn_SET_gud, fn_SET_gcd, fn_SET_rud, fn_SET_rcd } },
    { MN_CLR, 0, { fn_CLR_gu, fn_CLR_gc, fn_CLR_ru, fn_CLR_rc, fn_CLR_gud, fn_CLR_gcd, fn_CLR_rud, fn_CLR_rcd } },
    { MN_SHL, 0, { fn_SHL_gu, fn_SHL_gc, fn_SHL_ru, fn_SHL_rc, fn_SHL_gud, fn_SHL_gcd, fn_SHL_rud, fn_SHL_rcd } },
    { MN_SHR, 0, { fn_SHR_gu, fn_SHR_gc, fn_SHR_ru, fn_SHR_rc, fn_SHR_gud, fn_SHR_gcd, fn_SHR_rud, fn_SHR_rcd } },
    { MN_SHRU, 0, { fn_SHRU_gu, fn_SHRU_gc, fn_SHRU_ru, fn_SHRU_rc, fn_SHRU_gud, fn_SHRU_gcd, fn_SHRU_rud, fn_SHRU_rcd } },
    { MN_ROTL, 1, { fn_ROTL_gu, fn_ROTL_gc, fn_ROTL_ru, fn_ROTL_rc, fn_ROTL_gud, fn_ROTL_gcd, fn_ROTL_rud, fn_ROTL_rcd } },
    { MN_ADD2, 0, { fn_ADD2_gu, fn_ADD2_gc, fn_ADD2_ru, fn_ADD2_rc, fn_ADD2_gud, fn_ADD2_gcd, fn_ADD2_rud, fn_ADD2_rcd } },
    { MN_SUB2, 0, { fn_SUB2_gu, fn_SUB2_gc, fn_SUB2_ru, fn_SUB2_rc, fn_SUB2_gud, fn_SUB2_gcd, fn_SUB2_rud, fn_SUB2_rcd } },
    { MN_PACK2, 0, { fn_PACK2_gu, fn_PACK2_gc, fn_PACK2_ru, fn_PACK2_rc, fn_PACK2_gud, fn_PACK2_gcd, fn_PACK2_rud, fn_PACK2_rcd } },
    { MN_PACKH2, 0, { fn_PACKH2_gu, fn_PACKH2_gc, fn_PACKH2_ru, fn_PACKH2_rc, fn_PACKH2_gud, fn_PACKH2_gcd, fn_PACKH2_rud, fn_PACKH2_rcd } },
    { MN_PACKHL2, 0, { fn_PACKHL2_gu, fn_PACKHL2_gc, fn_PACKHL2_ru, fn_PACKHL2_rc, fn_PACKHL2_gud, fn_PACKHL2_gcd, fn_PACKHL2_rud, fn_PACKHL2_rcd } },
    { MN_PACKLH2, 0, { fn_PACKLH2_gu, fn_PACKLH2_gc, fn_PACKLH2_ru, fn_PACKLH2_rc, fn_PACKLH2_gud, fn_PACKLH2_gcd, fn_PACKLH2_rud, fn_PACKLH2_rcd } },
    { MN_MVD, 3, { fn_MVD_gu, fn_MVD_gc, fn_MVD_ru, fn_MVD_rc, fn_MVD_gud, fn_MVD_gcd, fn_MVD_rud, fn_MVD_rcd } },
    { MN_MPY, 1, { fn_MPY_gu, fn_MPY_gc, fn_MPY_ru, fn_MPY_rc, fn_MPY_gud, fn_MPY_gcd, fn_MPY_rud, fn_MPY_rcd } },
    { MN_MPYU, 1, { fn_MPYU_gu, fn_MPYU_gc, fn_MPYU_ru, fn_MPYU_rc, fn_MPYU_gud, fn_MPYU_gcd, fn_MPYU_rud, fn_MPYU_rcd } },
    { MN_MPYH, 1, { fn_MPYH_gu, fn_MPYH_gc, fn_MPYH_ru, fn_MPYH_rc, fn_MPYH_gud, fn_MPYH_gcd, fn_MPYH_rud, fn_MPYH_rcd } },
    { MN_MPYHL, 1, { fn_MPYHL_gu, fn_MPYHL_gc, fn_MPYHL_ru, fn_MPYHL_rc, fn_MPYHL_gud, fn_MPYHL_gcd, fn_MPYHL_rud, fn_MPYHL_rcd } },
    { MN_MPYLH, 1, { fn_MPYLH_gu, fn_MPYLH_gc, fn_MPYLH_ru, fn_MPYLH_rc, fn_MPYLH_gud, fn_MPYLH_gcd, fn_MPYLH_rud, fn_MPYLH_rcd } },
    { MN_DOTP2, 3, { fn_DOTP2_gu, fn_DOTP2_gc, fn_DOTP2_ru, fn_DOTP2_rc, fn_DOTP2_gud, fn_DOTP2_gcd, fn_DOTP2_rud, fn_DOTP2_rcd } },
    { MN_MPYI, 8, { fn_MPYI_gu, fn_MPYI_gc, fn_MPYI_ru, fn_MPYI_rc, fn_MPYI_gud, fn_MPYI_gcd, fn_MPYI_rud, fn_MPYI_rcd } },
};
static C6xFn fn_by_mn[MN_COUNT][8];

#define FN_MEM(NAME, LD) \
static FN_INL int fn_m_##NAME##_u(C674x *c, const C6xInsn *in, uint32_t np) \
{ exec_mem_k(c, in, false, MN_##NAME, LD); return in->prot ? 4 : 0; } \
static FN_INL int fn_m_##NAME##_c(C674x *c, const C6xInsn *in, uint32_t np) \
{ if (FN_CC(c, in)) exec_mem_k(c, in, false, MN_##NAME, LD); return in->prot ? 4 : 0; } \
static FN_INL int fn_m_##NAME##_ud(C674x *c, const C6xInsn *in, uint32_t np) \
{ exec_mem_k(c, in, true, MN_##NAME, LD); return in->prot ? 4 : 0; } \
static FN_INL int fn_m_##NAME##_cd(C674x *c, const C6xInsn *in, uint32_t np) \
{ if (FN_CC(c, in)) exec_mem_k(c, in, true, MN_##NAME, LD); return in->prot ? 4 : 0; }
#define FN_MEMS(X) \
    X(LDB, 1) \
    X(LDBU, 1) \
    X(LDH, 1) \
    X(LDHU, 1) \
    X(LDW, 1) \
    X(LDNW, 1) \
    X(LDDW, 1) \
    X(LDNDW, 1) \
    X(STB, 0) \
    X(STH, 0) \
    X(STW, 0) \
    X(STNW, 0) \
    X(STDW, 0) \
    X(STNDW, 0)
FN_MEMS(FN_MEM)
static const struct { int mn; C6xFn f[4]; } fn_mems[] = {
    { MN_LDB, { fn_m_LDB_u, fn_m_LDB_c, fn_m_LDB_ud, fn_m_LDB_cd } },
    { MN_LDBU, { fn_m_LDBU_u, fn_m_LDBU_c, fn_m_LDBU_ud, fn_m_LDBU_cd } },
    { MN_LDH, { fn_m_LDH_u, fn_m_LDH_c, fn_m_LDH_ud, fn_m_LDH_cd } },
    { MN_LDHU, { fn_m_LDHU_u, fn_m_LDHU_c, fn_m_LDHU_ud, fn_m_LDHU_cd } },
    { MN_LDW, { fn_m_LDW_u, fn_m_LDW_c, fn_m_LDW_ud, fn_m_LDW_cd } },
    { MN_LDNW, { fn_m_LDNW_u, fn_m_LDNW_c, fn_m_LDNW_ud, fn_m_LDNW_cd } },
    { MN_LDDW, { fn_m_LDDW_u, fn_m_LDDW_c, fn_m_LDDW_ud, fn_m_LDDW_cd } },
    { MN_LDNDW, { fn_m_LDNDW_u, fn_m_LDNDW_c, fn_m_LDNDW_ud, fn_m_LDNDW_cd } },
    { MN_STB, { fn_m_STB_u, fn_m_STB_c, fn_m_STB_ud, fn_m_STB_cd } },
    { MN_STH, { fn_m_STH_u, fn_m_STH_c, fn_m_STH_ud, fn_m_STH_cd } },
    { MN_STW, { fn_m_STW_u, fn_m_STW_c, fn_m_STW_ud, fn_m_STW_cd } },
    { MN_STNW, { fn_m_STNW_u, fn_m_STNW_c, fn_m_STNW_ud, fn_m_STNW_cd } },
    { MN_STDW, { fn_m_STDW_u, fn_m_STDW_c, fn_m_STDW_ud, fn_m_STDW_cd } },
    { MN_STNDW, { fn_m_STNDW_u, fn_m_STNDW_c, fn_m_STNDW_ud, fn_m_STNDW_cd } },
};
static C6xFn fn_mem_by_mn[MN_COUNT][4];

static FN_INL int fn_xk(C674x *c, const C6xInsn *in, uint32_t np)
{
    return exec_xk(c, in, np);
}
static FN_INL int fn_nop(C674x *c, const C6xInsn *in, uint32_t np)
{
    return in->n - 1;
}
static FN_INL int fn_mem_u(C674x *c, const C6xInsn *in, uint32_t np)
{
    exec_mem(c, in, false);
    return in->prot ? 4 : 0;
}
static FN_INL int fn_mem_ud(C674x *c, const C6xInsn *in, uint32_t np)
{
    exec_mem(c, in, true);
    return in->prot ? 4 : 0;
}
static FN_INL int fn_mem_c(C674x *c, const C6xInsn *in, uint32_t np)
{
    if (FN_CC(c, in)) {
        exec_mem(c, in, false);
    }
    return in->prot ? 4 : 0;
}
static FN_INL int fn_mem_cd(C674x *c, const C6xInsn *in, uint32_t np)
{
    if (FN_CC(c, in)) {
        exec_mem(c, in, true);
    }
    return in->prot ? 4 : 0;
}
static FN_INL int fn_mvk_ud(C674x *c, const C6xInsn *in, uint32_t np)
{
    REG(in->dside, in->dst) = (uint32_t)in->cst;
    return 0;
}
static FN_INL int fn_mvkh_ud(C674x *c, const C6xInsn *in, uint32_t np)
{
    REG(in->dside, in->dst) = (REG(in->dside, in->dst) & 0xffff) | ((uint32_t)in->cst & 0xffff0000);
    return 0;
}
static FN_INL int fn_mvk_u(C674x *c, const C6xInsn *in, uint32_t np)
{
    wr32(c, in->dside, in->dst, (uint32_t)in->cst, 0);
    return 0;
}
static FN_INL int fn_mvkh_u(C674x *c, const C6xInsn *in, uint32_t np)
{
    wr32(c, in->dside, in->dst, (REG(in->dside, in->dst) & 0xffff) | ((uint32_t)in->cst & 0xffff0000), 0);
    return 0;
}


/* hand-decoded forms (exec_insn()'s own switch), condition tested here */
#define FN_GCOND if (!cond_ccr(c, in)) { return 0; }
static FN_INL int fn_g_bnop(C674x *c, const C6xInsn *in, uint32_t np)
{
    if (cond_ccr(c, in)) {
        branch(c, in->x == 0xff ? (in->addr & ~31u) + in->disp : REG(in->s2side, in->src2));
    }
    return in->n;
}
static FN_INL int fn_g_bdisp(C674x *c, const C6xInsn *in, uint32_t np)
{
    FN_GCOND
    branch(c, (in->addr & ~31u) + in->disp);
    return 0;
}
static FN_INL int fn_g_breg(C674x *c, const C6xInsn *in, uint32_t np)
{
    FN_GCOND
    branch(c, REG(in->s2side, in->src2));
    return 0;
}
static FN_INL int fn_g_callp(C674x *c, const C6xInsn *in, uint32_t np)
{
    FN_GCOND
    branch(c, (in->addr & ~31u) + in->disp);
    wr32(c, in->side, 3, np, 0);
    return 5;
}
static FN_INL int fn_g_bdec(C674x *c, const C6xInsn *in, uint32_t np)
{
    FN_GCOND
    int32_t v = (int32_t)REG(in->side, in->dst);
    if (v >= 0) {
        branch(c, (in->addr & ~31u) + in->disp);
        wr32(c, in->side, in->dst, (uint32_t)(v - 1), 0);
    }
    return 0;
}
static FN_INL int fn_g_bpos(C674x *c, const C6xInsn *in, uint32_t np)
{
    FN_GCOND
    if ((int32_t)REG(in->side, in->dst) >= 0) {
        branch(c, (in->addr & ~31u) + in->disp);
    }
    return 0;
}
static FN_INL int fn_g_addkpc(C674x *c, const C6xInsn *in, uint32_t np)
{
    FN_GCOND
    wr32(c, in->side, in->dst, (in->addr & ~31u) + in->disp, 0);
    return in->n;
}
static FN_INL int fn_g_addk(C674x *c, const C6xInsn *in, uint32_t np)
{
    FN_GCOND
    wr32(c, in->dside, in->dst, REG(in->dside, in->dst) + (uint32_t)in->cst, 0);
    return 0;
}
static FN_INL int fn_g_addal(C674x *c, const C6xInsn *in, uint32_t np)
{
    FN_GCOND
    int sh = in->mn == MN_ADDABL ? 0 : in->mn == MN_ADDAHL ? 1 : 2;
    wr32(c, in->dside, in->dst, REG(1, in->src2) + ((uint32_t)in->cst << sh), 0);
    return 0;
}
static FN_INL int fn_g_extk(C674x *c, const C6xInsn *in, uint32_t np)
{
    FN_GCOND
    wr32(c, in->dside, in->dst, (uint32_t)((int32_t)(REG(in->s2side, in->src2) << in->csta) >> in->cstb), 0);
    return 0;
}
static FN_INL int fn_g_extuk(C674x *c, const C6xInsn *in, uint32_t np)
{
    FN_GCOND
    wr32(c, in->dside, in->dst, (REG(in->s2side, in->src2) << in->csta) >> in->cstb, 0);
    return 0;
}
static FN_INL int fn_g_setclrk(C674x *c, const C6xInsn *in, uint32_t np)
{
    FN_GCOND
    uint32_t v = REG(in->s2side, in->src2);
    int a = in->csta, b = in->cstb;
    uint32_t mask = b >= a ? (uint32_t)(((uint64_t)1 << (b - a + 1)) - 1) << a : 0;
    wr32(c, in->dside, in->dst, in->mn == MN_SETK ? (v | mask) : (v & ~mask), 0);
    return 0;
}
static FN_INL int fn_g_none(C674x *c, const C6xInsn *in, uint32_t np)
{
    return 0;
}

static void init_fn(void)
{
    for (unsigned i = 0; i < sizeof(fn_mems) / sizeof(fn_mems[0]); i++) {
        memcpy(fn_mem_by_mn[fn_mems[i].mn], fn_mems[i].f, sizeof(fn_mems[i].f));
    }
    for (unsigned i = 0; i < sizeof(fn_ops) / sizeof(fn_ops[0]); i++) {
        if (fn_ops[i].d == mn_delay[fn_ops[i].mn]) {
            memcpy(fn_by_mn[fn_ops[i].mn], fn_ops[i].f, sizeof(fn_ops[i].f));
        }
    }
}


/* every handler, for the switch form (FN_SWITCH): one dispatch by index */
#define FN_NAMES8(N, E, D) FNX(fn_##N##_gu) FNX(fn_##N##_gc) FNX(fn_##N##_ru) FNX(fn_##N##_rc) \
    FNX(fn_##N##_gud) FNX(fn_##N##_gcd) FNX(fn_##N##_rud) FNX(fn_##N##_rcd)
#define FN_NAMES4(N, LD) FNX(fn_m_##N##_u) FNX(fn_m_##N##_c) FNX(fn_m_##N##_ud) FNX(fn_m_##N##_cd)
#define FN_ALL \
    FN_OPS(FN_NAMES8) FN_MEMS(FN_NAMES4) \
    FNX(fn_xk) \
    FNX(fn_nop) \
    FNX(fn_mem_u) \
    FNX(fn_mem_ud) \
    FNX(fn_mem_c) \
    FNX(fn_mem_cd) \
    FNX(fn_mvk_ud) \
    FNX(fn_mvkh_ud) \
    FNX(fn_mvk_u) \
    FNX(fn_mvkh_u) \
    FNX(fn_g_bnop) \
    FNX(fn_g_bdisp) \
    FNX(fn_g_breg) \
    FNX(fn_g_callp) \
    FNX(fn_g_bdec) \
    FNX(fn_g_bpos) \
    FNX(fn_g_addkpc) \
    FNX(fn_g_addk) \
    FNX(fn_g_addal) \
    FNX(fn_g_extk) \
    FNX(fn_g_extuk) \
    FNX(fn_g_setclrk) \
    FNX(fn_g_none)
#define FNX(n) FI_##n,
enum { FN_ALL FI_COUNT };
#undef FNX
#define FNX(n) n,
static const C6xFn fn_all[FI_COUNT] = { FN_ALL };
#undef FNX

static void set_fn0(C6xInsn *in);
static void set_fn(C6xInsn *in)
{
    set_fn0(in);
#ifdef FN_SWITCH
    for (int i = 0; i < FI_COUNT; i++) {
        if (fn_all[i] == in->fn) {
            in->fop = i;
            break;
        }
    }
#endif
}

static void set_fn0(C6xInsn *in)
{
    bool u = in->ccr == -1, cr = in->ccr >= 0;
    in->fn = fn_xk;
    if (!u && !cr) {
        return;
    }
    switch (in->xk) {
    case XK_FAST: case XK_FASTD: {
        if (in->mn >= MN_COUNT) {
            return;
        }
        int v = (u ? 0 : 1) + (in->fa < 64 && in->fb < 64 ? 2 : 0) + (in->xk == XK_FASTD ? 4 : 0);
        if (fn_by_mn[in->mn][v]) {
            in->fn = fn_by_mn[in->mn][v];
        }
        return;
    }
    case XK_NOP: in->fn = fn_nop; return;
    case XK_MEM: case XK_MEMD: {
        int v = (u ? 0 : 1) + (in->xk == XK_MEMD ? 2 : 0);
        if (in->mn < MN_COUNT && fn_mem_by_mn[in->mn][v]) {
            in->fn = fn_mem_by_mn[in->mn][v];
        } else {
            in->fn = in->xk == XK_MEMD ? (u ? fn_mem_ud : fn_mem_cd) : (u ? fn_mem_u : fn_mem_c);
        }
        return;
    }
    case XK_GEN:
        if (in->form || in->mn == MN_INVALID) {
            return;
        }
        switch (in->mn) {
        case MN_BNOP: in->fn = fn_g_bnop; return;
        case MN_B:
            in->fn = in->n == 0xff ? fn_g_bdisp : in->n == 0xfe ? fn_xk : fn_g_breg;
            return;
        case MN_CALLP: in->fn = fn_g_callp; return;
        case MN_BDEC: in->fn = fn_g_bdec; return;
        case MN_BPOS: in->fn = fn_g_bpos; return;
        case MN_ADDKPC: in->fn = fn_g_addkpc; return;
        case MN_ADDK: in->fn = fn_g_addk; return;
        case MN_ADDABL: case MN_ADDAHL: case MN_ADDAWL: in->fn = fn_g_addal; return;
        case MN_EXTK: in->fn = fn_g_extk; return;
        case MN_EXTUK: in->fn = fn_g_extuk; return;
        case MN_SETK: case MN_CLRK: in->fn = fn_g_setclrk; return;
        case MN_SPLOOP: case MN_SPLOOPD: case MN_SPLOOPW: case MN_SPKERNEL: case MN_SPKERNELR:
        case MN_SPMASK: case MN_SPMASKR: case MN_MARK: case MN_DDBG: case MN_EDBG:
            in->fn = fn_g_none;
            return;
        default: return;
        }
    case XK_MVK: if (u) in->fn = fn_mvk_u; return;
    case XK_MVKH: if (u) in->fn = fn_mvkh_u; return;
    case XK_MVKD: if (u) in->fn = fn_mvk_ud; return;
    case XK_MVKHD: if (u) in->fn = fn_mvkh_ud; return;
    default: return;
    }
}

#else
static void set_fn(C6xInsn *in)
{
    (void)in;
}
static void init_fn(void)
{
}
#endif

static inline __attribute__((always_inline)) int exec_one(C674x *c, const C6xInsn *in, uint32_t next_pc)
{
#ifdef NO_FN
    return exec_xk(c, in, next_pc);
#elif defined(FN_SWITCH)
    switch (in->fop) {
#define FNX(n) case FI_##n: return n(c, in, next_pc);
    FN_ALL
#undef FNX
    default: __builtin_unreachable();
    }
#else
    return in->fn(c, in, next_pc);
#endif
}

static void exec_table(C674x *c, const C6xInsn *in, const uint32_t *dlo)
{
    const C6xForm *f = &c6x_forms[in->form];
    Ops o = { 0 };
    int d = mn_delay[in->mn];
    int ds = in->dside, dr = in->dst;
    uint32_t a, b, r = 0;
    bool w32 = true;

    get_ops(c, in, f, &o);
    if (dlo) {
        /* deferred DP op: low halves (and single registers) as read at E1 */
        for (int i = 0; i < o.n; i++) {
            if (o.pair[i]) {
                o.w[i] = (o.w[i] & 0xffffffff00000000ull) | dlo[i];
            } else if (f->k[i] == K_R1 || f->k[i] == K_R2) {
                o.v[i] = dlo[i];
            }
            o.v[i] = (uint32_t)(o.pair[i] ? o.w[i] : o.v[i]);
        }
    }
    a = o.v[0];
    b = o.n > 1 ? o.v[1] : 0;

#define W64(v) do { uint64_t v_ = (v);                                            \
        if (mn_split[in->mn]) {                                                     \
            wr32(c, ds, dr & ~1, (uint32_t)v_, d - 1);                              \
            wr32(c, ds, dr | 1, (uint32_t)(v_ >> 32), d);                           \
        } else {                                                                    \
            wr64(c, ds, dr, v_, d);                                                 \
        }                                                                           \
        w32 = false; } while (0)
#define W40(v) do { wr40(c, ds, dr, (v), d); w32 = false; } while (0)
#define DPAIR (o.dkind == K_PD)

    switch (in->mn) {
    /* ---- add / subtract ---- */
    case MN_ADD:
        if (DPAIR) {
            W40(sl(&o, 0) + sl(&o, 1));
        } else {
            r = a + b;
        }
        break;
    case MN_ADDU:
        if (DPAIR) {
            W40((int64_t)((ul(&o, 0) + ul(&o, 1)) & 0xffffffffffull));
        } else {
            r = a + b;
        }
        break;
    case MN_SUB:
        if (DPAIR) {
            W40(sl(&o, 0) - sl(&o, 1));
        } else {
            r = a - b;
        }
        break;
    case MN_SUBU:
        if (DPAIR) {
            W40((int64_t)((ul(&o, 0) - ul(&o, 1)) & 0xffffffffffull));
        } else {
            r = a - b;
        }
        break;
    case MN_SADD:
        if (DPAIR) {
            W40(sat40(c, sl(&o, 0) + sl(&o, 1)));
        } else {
            r = (uint32_t)sat32(c, (int64_t)(int32_t)a + (int32_t)b);
        }
        break;
    case MN_SSUB:
        if (DPAIR) {
            W40(sat40(c, sl(&o, 0) - sl(&o, 1)));
        } else {
            r = (uint32_t)sat32(c, (int64_t)(int32_t)a - (int32_t)b);
        }
        break;
    case MN_ADDAB: case MN_ADDAH: case MN_ADDAW: case MN_ADDAD:
    case MN_SUBAB: case MN_SUBAH: case MN_SUBAW: {
        int sh = (in->mn == MN_ADDAB || in->mn == MN_SUBAB) ? 0 :
                 (in->mn == MN_ADDAH || in->mn == MN_SUBAH) ? 1 :
                 in->mn == MN_ADDAD ? 3 : 2;
        int32_t off = (int32_t)(b << sh);
        if (in->mn == MN_SUBAB || in->mn == MN_SUBAH || in->mn == MN_SUBAW) {
            off = -off;
        }
        /* first operand is the base register (src2 field) */
        r = f->k[0] == K_R2 ? amr_add(c, in->s2side, in->src2, a, off) : a + off;
        break;
    }
    case MN_ADD2: r = PK16(HI16(a) + HI16(b), LO16(a) + LO16(b)); break;
    case MN_SUB2: r = PK16(HI16(a) - HI16(b), LO16(a) - LO16(b)); break;
    case MN_ADD4: case MN_SUB4:
        for (int i = 0; i < 4; i++) {
            uint32_t x = in->mn == MN_ADD4 ? UB(a, i) + UB(b, i) : UB(a, i) - UB(b, i);
            r |= (x & 0xff) << (8 * i);
        }
        break;
    case MN_SADD2: r = PK16(sat16(c, HI16(a) + HI16(b)), sat16(c, LO16(a) + LO16(b))); break;
    case MN_SSUB2: r = PK16(sat16(c, HI16(a) - HI16(b)), sat16(c, LO16(a) - LO16(b))); break;
    case MN_SADDU4:
        for (int i = 0; i < 4; i++) {
            uint32_t x = UB(a, i) + UB(b, i);
            r |= (x > 255 ? 255 : x) << (8 * i);
        }
        break;
    case MN_SADDUS2: {                          /* unsigned src1 + signed src2 -> unsigned */
        int32_t h = (int32_t)UHI16(a) + HI16(b), l = (int32_t)ULO16(a) + LO16(b);
        h = h < 0 ? 0 : h > 65535 ? 65535 : h;
        l = l < 0 ? 0 : l > 65535 ? 65535 : l;
        r = PK16(h, l);
        break;
    }
    case MN_ADDSUB:
        W64(((uint64_t)(a + b) << 32) | (uint32_t)(a - b));
        break;
    case MN_SADDSUB:
        W64(((uint64_t)(uint32_t)sat32(c, (int64_t)(int32_t)a + (int32_t)b) << 32) |
            (uint32_t)sat32(c, (int64_t)(int32_t)a - (int32_t)b));
        break;
    case MN_ADDSUB2:
        W64(((uint64_t)PK16(HI16(a) + HI16(b), LO16(a) + LO16(b)) << 32) |
            PK16(HI16(a) - HI16(b), LO16(a) - LO16(b)));
        break;
    case MN_SADDSUB2:
        W64(((uint64_t)PK16(sat16(c, HI16(a) + HI16(b)), sat16(c, LO16(a) + LO16(b))) << 32) |
            PK16(sat16(c, HI16(a) - HI16(b)), sat16(c, LO16(a) - LO16(b))));
        break;
    case MN_SUBC:
        r = a >= b ? ((a - b) << 1) + 1 : a << 1;
        break;
    case MN_ABS:
        if (DPAIR) {
            int64_t v = sl(&o, 0);
            W40(v == -((int64_t)1 << 39) ? ((int64_t)1 << 39) - 1 : (v < 0 ? -v : v));
        } else {
            int32_t v = (int32_t)a;
            r = v == INT32_MIN ? INT32_MAX : (uint32_t)(v < 0 ? -v : v);
        }
        break;
    case MN_ABS2: {
        int32_t h = HI16(a), l = LO16(a);
        h = h == -32768 ? 32767 : (h < 0 ? -h : h);
        l = l == -32768 ? 32767 : (l < 0 ? -l : l);
        r = PK16(h, l);
        break;
    }
    case MN_AVG2: r = PK16((HI16(a) + HI16(b) + 1) >> 1, (LO16(a) + LO16(b) + 1) >> 1); break;
    case MN_AVGU4:
        for (int i = 0; i < 4; i++) {
            r |= (((UB(a, i) + UB(b, i) + 1) >> 1) & 0xff) << (8 * i);
        }
        break;
    case MN_SUBABS4:
        for (int i = 0; i < 4; i++) {
            int32_t x = (int32_t)UB(a, i) - (int32_t)UB(b, i);
            r |= (uint32_t)(x < 0 ? -x : x) << (8 * i);
        }
        break;
    /* ---- logical ---- */
    case MN_AND: r = a & b; break;
    case MN_ANDN: r = a & ~b; break;
    case MN_OR: r = a | b; break;
    case MN_XOR: r = a ^ b; break;
    /* ---- compare ---- */
    case MN_CMPEQ:
        r = o.pair[1] || o.pair[0] ? sl(&o, 0) == sl(&o, 1) : a == b;
        break;
    case MN_CMPGT: r = sl(&o, 0) > sl(&o, 1); break;
    case MN_CMPLT: r = sl(&o, 0) < sl(&o, 1); break;
    case MN_CMPGTU: r = ul(&o, 0) > ul(&o, 1); break;
    case MN_CMPLTU: r = ul(&o, 0) < ul(&o, 1); break;
    case MN_CMPEQ2: r = (HI16(a) == HI16(b)) << 1 | (LO16(a) == LO16(b)); break;
    case MN_CMPGT2: r = (HI16(a) > HI16(b)) << 1 | (LO16(a) > LO16(b)); break;
    case MN_CMPEQ4:
        for (int i = 0; i < 4; i++) {
            r |= (uint32_t)(UB(a, i) == UB(b, i)) << i;
        }
        break;
    case MN_CMPGTU4:
        for (int i = 0; i < 4; i++) {
            r |= (uint32_t)(UB(a, i) > UB(b, i)) << i;
        }
        break;
    case MN_MAX2: r = PK16(HI16(a) > HI16(b) ? HI16(a) : HI16(b), LO16(a) > LO16(b) ? LO16(a) : LO16(b)); break;
    case MN_MIN2: r = PK16(HI16(a) < HI16(b) ? HI16(a) : HI16(b), LO16(a) < LO16(b) ? LO16(a) : LO16(b)); break;
    case MN_MAXU4: case MN_MINU4:
        for (int i = 0; i < 4; i++) {
            uint32_t x = UB(a, i), y = UB(b, i);
            r |= ((in->mn == MN_MAXU4) == (x > y) ? x : y) << (8 * i);
        }
        break;
    /* ---- bit counts / fields ---- */
    case MN_LMBD: {
        uint32_t v = (a & 1) ? b : ~b;
        r = v ? (uint32_t)__builtin_clz(v) : 32;
        break;
    }
    case MN_NORM: r = o.pair[0] ? norm40(sl(&o, 0)) : norm32((int32_t)a); break;
    case MN_SAT: r = (uint32_t)sat32(c, sl(&o, 0)); break;
    case MN_EXT: r = (uint32_t)((int32_t)(a << ((b >> 5) & 31)) >> (b & 31)); break;
    case MN_EXTU: r = (a << ((b >> 5) & 31)) >> (b & 31); break;
    case MN_SET: case MN_CLR: {
        int lo = (b >> 5) & 31, hi = b & 31;
        uint32_t mask = hi >= lo ? (uint32_t)(((uint64_t)1 << (hi - lo + 1)) - 1) << lo : 0;
        r = in->mn == MN_SET ? (a | mask) : (a & ~mask);
        break;
    }
    case MN_BITC4:
        for (int i = 0; i < 4; i++) {
            r |= (uint32_t)__builtin_popcount(UB(a, i)) << (8 * i);
        }
        break;
    case MN_BITR:
        for (int i = 0; i < 32; i++) {
            r |= ((a >> i) & 1) << (31 - i);
        }
        break;
    case MN_DEAL:
        for (int i = 0; i < 16; i++) {
            r |= ((a >> (2 * i + 1)) & 1) << (16 + i);
            r |= ((a >> (2 * i)) & 1) << i;
        }
        break;
    case MN_SHFL:
        for (int i = 0; i < 16; i++) {
            r |= ((a >> (16 + i)) & 1) << (2 * i + 1);
            r |= ((a >> i) & 1) << (2 * i);
        }
        break;
    case MN_SHFL3: {
        uint64_t res = 0;
        for (int i = 0; i < 16; i++) {
            res |= (uint64_t)((b >> i) & 1) << (3 * i);
            res |= (uint64_t)((a >> i) & 1) << (3 * i + 1);
            res |= (uint64_t)((a >> (16 + i)) & 1) << (3 * i + 2);
        }
        W64(res);
        break;
    }
    case MN_XPND2: r = ((a & 2) ? 0xffff0000 : 0) | ((a & 1) ? 0xffff : 0); break;
    case MN_XPND4:
        for (int i = 0; i < 4; i++) {
            r |= ((a >> i) & 1) ? 0xffu << (8 * i) : 0;
        }
        break;
    /* ---- shifts (operand order: value, amount) ---- */
    case MN_SHL: {
        unsigned n = b & 0x3f;
        if (DPAIR) {
            W40(n > 39 ? 0 : (int64_t)((uint64_t)sl(&o, 0) << n));
        } else {
            r = n > 31 ? 0 : a << n;
        }
        break;
    }
    case MN_SHR: {
        unsigned n = b & 0x3f;
        if (DPAIR) {
            W40(sl(&o, 0) >> (n > 39 ? 39 : n));
        } else {
            r = (uint32_t)((int32_t)a >> (n > 31 ? 31 : n));
        }
        break;
    }
    case MN_SHRU: {
        unsigned n = b & 0x3f;
        if (DPAIR) {
            W40(n > 39 ? 0 : (int64_t)(ul(&o, 0) >> n));
        } else {
            r = n > 31 ? 0 : a >> n;
        }
        break;
    }
    case MN_SSHL: {
        unsigned n = b & 0x3f;
        int64_t v = (int64_t)(int32_t)a << (n > 31 ? 31 : n);
        r = (uint32_t)sat32(c, n > 31 && a ? ((int32_t)a < 0 ? INT64_MIN / 2 : INT64_MAX / 2) : v);
        break;
    }
    case MN_SSHVL: case MN_SSHVR: {
        int32_t n = (int32_t)b;
        bool left = (in->mn == MN_SSHVL) == (n >= 0);
        int k = n < 0 ? -n : n;
        if (k > 31) {
            k = 31;
        }
        r = left ? (uint32_t)sat32(c, (int64_t)(int32_t)a << k) : (uint32_t)((int32_t)a >> k);
        break;
    }
    case MN_SHR2: {
        unsigned n = b & 31;
        if (n > 15) {
            n = 15;
        }
        r = PK16(HI16(a) >> n, LO16(a) >> n);
        break;
    }
    case MN_SHRU2: {
        unsigned n = b & 31;
        r = n > 15 ? 0 : PK16(UHI16(a) >> n, ULO16(a) >> n);
        break;
    }
    case MN_SHLMB: r = (b << 8) | (a >> 24); break;
    case MN_SHRMB: r = (b >> 8) | (a << 24); break;
    case MN_ROTL: {
        unsigned n = b & 31;
        r = n ? (a << n) | (a >> (32 - n)) : a;
        break;
    }
    /* ---- packing ---- */
    case MN_PACK2: r = PK16(a, b); break;
    case MN_PACKH2: r = PK16(a >> 16, b >> 16); break;
    case MN_PACKHL2: r = PK16(a >> 16, b); break;
    case MN_PACKLH2: r = PK16(a, b >> 16); break;
    case MN_PACKH4: r = UB(a, 3) << 24 | UB(a, 1) << 16 | UB(b, 3) << 8 | UB(b, 1); break;
    case MN_PACKL4: r = UB(a, 2) << 24 | UB(a, 0) << 16 | UB(b, 2) << 8 | UB(b, 0); break;
    case MN_SPACK2: r = PK16(sat16(c, (int32_t)a > 32767 ? 32768 : (int32_t)a < -32768 ? -32769 : (int32_t)a),
                             sat16(c, (int32_t)b > 32767 ? 32768 : (int32_t)b < -32768 ? -32769 : (int32_t)b));
        break;
    case MN_SPACKU4: {
        int32_t v[4] = { HI16(a), LO16(a), HI16(b), LO16(b) };
        for (int i = 0; i < 4; i++) {
            int32_t x = v[i] < 0 ? 0 : v[i] > 255 ? 255 : v[i];
            r |= (uint32_t)x << (8 * (3 - i));
        }
        break;
    }
    case MN_SWAP4: r = ((a & 0x00ff00ff) << 8) | ((a >> 8) & 0x00ff00ff); break;
    case MN_UNPKHU4: r = UB(a, 3) << 16 | UB(a, 2); break;
    case MN_UNPKLU4: r = UB(a, 1) << 16 | UB(a, 0); break;
    case MN_DPACK2: W64(((uint64_t)PK16(a >> 16, b >> 16) << 32) | PK16(a, b)); break;
    case MN_DPACKX2: W64(((uint64_t)PK16(b, a >> 16) << 32) | PK16(a, b >> 16)); break;
    case MN_DMV: W64(((uint64_t)a << 32) | b); break;
    case MN_MVD: r = a; break;
    /* ---- 16 x 16 multiplies ---- */
    case MN_MPY: r = (uint32_t)(LO16(a) * LO16(b)); break;
    case MN_MPYU: r = ULO16(a) * ULO16(b); break;
    case MN_MPYUS: r = (uint32_t)((int32_t)ULO16(a) * LO16(b)); break;
    case MN_MPYSU: r = (uint32_t)(LO16(a) * (int32_t)ULO16(b)); break;
    case MN_MPYH: r = (uint32_t)(HI16(a) * HI16(b)); break;
    case MN_MPYHU: r = UHI16(a) * UHI16(b); break;
    case MN_MPYHUS: r = (uint32_t)((int32_t)UHI16(a) * HI16(b)); break;
    case MN_MPYHSU: r = (uint32_t)(HI16(a) * (int32_t)UHI16(b)); break;
    case MN_MPYHL: r = (uint32_t)(HI16(a) * LO16(b)); break;
    case MN_MPYHLU: r = UHI16(a) * ULO16(b); break;
    case MN_MPYHULS: r = (uint32_t)((int32_t)UHI16(a) * LO16(b)); break;
    case MN_MPYHSLU: r = (uint32_t)(HI16(a) * (int32_t)ULO16(b)); break;
    case MN_MPYLH: r = (uint32_t)(LO16(a) * HI16(b)); break;
    case MN_MPYLHU: r = ULO16(a) * UHI16(b); break;
    case MN_MPYLUHS: r = (uint32_t)((int32_t)ULO16(a) * HI16(b)); break;
    case MN_MPYLSHU: r = (uint32_t)(LO16(a) * (int32_t)UHI16(b)); break;
    case MN_SMPY: case MN_SMPYH: case MN_SMPYHL: case MN_SMPYLH: {
        int32_t x = in->mn == MN_SMPY || in->mn == MN_SMPYLH ? LO16(a) : HI16(a);
        int32_t y = in->mn == MN_SMPY || in->mn == MN_SMPYHL ? LO16(b) : HI16(b);
        int32_t p = x * y;
        if (p == 0x40000000) {
            c->cr[CR_CSR] |= CSR_SAT;
            r = 0x7fffffff;
        } else {
            r = (uint32_t)p << 1;
        }
        break;
    }
    case MN_MPY2: W64(((uint64_t)(uint32_t)(HI16(a) * HI16(b)) << 32) | (uint32_t)(LO16(a) * LO16(b))); break;
    case MN_SMPY2: {
        int32_t h = HI16(a) * HI16(b), l = LO16(a) * LO16(b);
        uint32_t rh = h == 0x40000000 ? 0x7fffffff : (uint32_t)h << 1;
        uint32_t rl = l == 0x40000000 ? 0x7fffffff : (uint32_t)l << 1;
        W64(((uint64_t)rh << 32) | rl);
        break;
    }
    case MN_MPYSU4: case MN_MPYU4: {
        uint32_t lo = 0, hi = 0;
        for (int i = 0; i < 4; i++) {
            int32_t x = in->mn == MN_MPYSU4 ? SB(a, i) : (int32_t)UB(a, i);
            int32_t y = (int32_t)UB(b, i);
            uint32_t p = (uint32_t)(x * y) & 0xffff;
            if (i < 2) {
                lo |= p << (16 * i);
            } else {
                hi |= p << (16 * (i - 2));
            }
        }
        W64(((uint64_t)hi << 32) | lo);
        break;
    }
    case MN_DOTP2:
        if (DPAIR) {
            W40((int64_t)HI16(a) * HI16(b) + (int64_t)LO16(a) * LO16(b));
        } else {
            r = (uint32_t)(HI16(a) * HI16(b) + LO16(a) * LO16(b));
        }
        break;
    case MN_DOTPN2: r = (uint32_t)(HI16(a) * HI16(b) - LO16(a) * LO16(b)); break;
    case MN_DOTPRSU2:
        r = (uint32_t)(((int64_t)HI16(a) * UHI16(b) + (int64_t)LO16(a) * ULO16(b) + 0x8000) >> 16);
        break;
    case MN_DOTPNRSU2:
        r = (uint32_t)(((int64_t)HI16(a) * UHI16(b) - (int64_t)LO16(a) * ULO16(b) + 0x8000) >> 16);
        break;
    case MN_DOTPU4:
        for (int i = 0; i < 4; i++) {
            r += UB(a, i) * UB(b, i);
        }
        break;
    case MN_DOTPSU4: {
        int32_t acc = 0;
        for (int i = 0; i < 4; i++) {
            acc += SB(a, i) * (int32_t)UB(b, i);
        }
        r = (uint32_t)acc;
        break;
    }
    case MN_CMPY: {
        int64_t e = (int64_t)LO16(a) * HI16(b) + (int64_t)HI16(a) * LO16(b);
        int32_t od = HI16(a) * HI16(b) - LO16(a) * LO16(b);
        W64(((uint64_t)(uint32_t)od << 32) | (uint32_t)sat32(c, e));
        break;
    }
    case MN_CMPYR: case MN_CMPYR1: {
        int64_t e = sat32(c, (int64_t)LO16(a) * HI16(b) + (int64_t)HI16(a) * LO16(b));
        int64_t od = sat32(c, (int64_t)HI16(a) * HI16(b) - (int64_t)LO16(a) * LO16(b));
        if (in->mn == MN_CMPYR) {
            e = sat32(c, e + 0x8000);
            od = sat32(c, od + 0x8000);
        } else {
            e = sat32(c, (e + 0x4000) << 1);
            od = sat32(c, (od + 0x4000) << 1);
        }
        r = PK16((uint32_t)od >> 16, (uint32_t)e >> 16);
        break;
    }
    case MN_DDOTP4: {
        uint32_t lo = ULO16(b), hi = UHI16(b);
        int32_t e = HI16(a) * (int32_t)(int8_t)(lo >> 8) + LO16(a) * (int32_t)(int8_t)lo;
        int32_t od = HI16(a) * (int32_t)(int8_t)(hi >> 8) + LO16(a) * (int32_t)(int8_t)hi;
        W64(((uint64_t)(uint32_t)od << 32) | (uint32_t)e);
        break;
    }
    case MN_DDOTPH2: case MN_DDOTPL2: case MN_DDOTPH2R: case MN_DDOTPL2R: {
        uint32_t so = (uint32_t)(o.w[0] >> 32), se = (uint32_t)o.w[0];
        int64_t x, y;
        if (in->mn == MN_DDOTPH2 || in->mn == MN_DDOTPH2R) {
            x = (int64_t)HI16(so) * HI16(b) + (int64_t)LO16(so) * LO16(b);   /* -> odd / msb */
            y = (int64_t)LO16(so) * HI16(b) + (int64_t)HI16(se) * LO16(b);   /* -> even / lsb */
        } else {
            y = (int64_t)HI16(se) * HI16(b) + (int64_t)LO16(se) * LO16(b);   /* -> even / lsb */
            x = (int64_t)LO16(so) * HI16(b) + (int64_t)HI16(se) * LO16(b);   /* -> odd / msb */
        }
        if (in->mn == MN_DDOTPH2 || in->mn == MN_DDOTPL2) {
            W64(((uint64_t)(uint32_t)sat32(c, x) << 32) | (uint32_t)sat32(c, y));
        } else {
            r = PK16((uint32_t)sat32(c, x + 0x8000) >> 16, (uint32_t)sat32(c, y + 0x8000) >> 16);
        }
        break;
    }
    /* ---- 16 x 32 and 32 x 32 multiplies ---- */
    case MN_MPYHI: W64((uint64_t)((int64_t)HI16(a) * (int32_t)b)); break;
    case MN_MPYLI: W64((uint64_t)((int64_t)LO16(a) * (int32_t)b)); break;
    case MN_MPYHIR: r = (uint32_t)(((int64_t)HI16(a) * (int32_t)b + 0x4000) >> 15); break;
    case MN_MPYLIR: r = (uint32_t)(((int64_t)LO16(a) * (int32_t)b + 0x4000) >> 15); break;
    case MN_MPY2IR: {
        uint32_t h = (HI16(a) == -32768 && b == 0x80000000) ? 0x7fffffff :
                     (uint32_t)(((int64_t)HI16(a) * (int32_t)b + 0x4000) >> 15);
        uint32_t l = (LO16(a) == -32768 && b == 0x80000000) ? 0x7fffffff :
                     (uint32_t)(((int64_t)LO16(a) * (int32_t)b + 0x4000) >> 15);
        W64(((uint64_t)h << 32) | l);
        break;
    }
    case MN_MPY32:
        if (DPAIR) {
            W64((uint64_t)((int64_t)(int32_t)a * (int32_t)b));
        } else {
            r = a * b;
        }
        break;
    case MN_MPY32U: W64((uint64_t)a * b); break;
    case MN_MPY32SU: W64((uint64_t)((int64_t)(int32_t)a * (int64_t)(uint64_t)b)); break;
    case MN_MPY32US: W64((uint64_t)((int64_t)(uint64_t)a * (int32_t)b)); break;
    case MN_SMPY32: {
        int64_t p = (int64_t)(int32_t)a * (int32_t)b;
        r = (a == 0x80000000 && b == 0x80000000) ? (c->cr[CR_CSR] |= CSR_SAT, 0x7fffffff) :
            (uint32_t)((p << 1) >> 32);
        break;
    }
    case MN_MPYI: r = a * b; break;
    case MN_MPYID: W64((uint64_t)((int64_t)(int32_t)a * (int32_t)b)); break;
    case MN_GMPY4:
        for (int i = 0; i < 4; i++) {
            r |= (uint32_t)gmpy8(UB(a, i), UB(b, i), c->cr[CR_GFPGFR]) << (8 * i);
        }
        break;
    case MN_GMPY:
        r = gmpy(a, b & 0x1ff, c->cr[in->unit == U_M && in->side ? CR_GPLYB : CR_GPLYA], 32);
        break;
    case MN_XORMPY: r = gmpy(a, b & 0x1ff, 0, 32); break;
    /* ---- single precision ---- */
    case MN_ADDSP: r = uf32(f32(a) + f32(b)); break;
    case MN_SUBSP: r = uf32(f32(a) - f32(b)); break;
    case MN_MPYSP: r = uf32(f32(a) * f32(b)); break;
    case MN_ABSSP: r = uf32(f32(a)) & 0x7fffffff; break;
    case MN_CMPEQSP: r = f32(a) == f32(b); break;
    case MN_CMPGTSP: r = f32(a) > f32(b); break;
    case MN_CMPLTSP: r = f32(a) < f32(b); break;
    case MN_RCPSP: r = rcp_approx(f32(a)); break;
    case MN_RSQRSP: r = uf32(1.0f / sqrtf(f32(a))) & 0xffff8000; break;
    case MN_INTSP: r = uf32((float)(int32_t)a); break;
    case MN_INTSPU: r = uf32((float)a); break;
    case MN_SPINT: r = to_int(round_mode(c, f32(a), in->side)); break;
    case MN_SPTRUNC: r = to_int(trunc(f32(a))); break;
    case MN_SPDP: W64(uf64((double)f32(a))); break;
    /* ---- double precision ---- */
    case MN_DPSP: r = uf32((float)f64(o.w[0])); break;
    case MN_DPINT: r = to_int(round_mode(c, f64(o.w[0]), in->side)); break;
    case MN_DPTRUNC: r = to_int(trunc(f64(o.w[0]))); break;
    case MN_INTDP: W64(uf64((double)(int32_t)a)); break;
    case MN_INTDPU: W64(uf64((double)a)); break;
    case MN_ADDDP: W64(uf64(f64(o.w[0]) + f64(o.w[1]))); break;
    case MN_SUBDP: W64(uf64(f64(o.w[0]) - f64(o.w[1]))); break;
    case MN_MPYDP: W64(uf64(f64(o.w[0]) * f64(o.w[1]))); break;
    case MN_MPYSPDP: W64(uf64((double)f32(a) * f64(o.w[1]))); break;
    case MN_MPYSP2DP: W64(uf64((double)f32(a) * (double)f32(b))); break;
    case MN_ABSDP: W64(uf64(f64(o.w[0])) & 0x7fffffffffffffffull); break;
    case MN_CMPEQDP: r = f64(o.w[0]) == f64(o.w[1]); break;
    case MN_CMPGTDP: r = f64(o.w[0]) > f64(o.w[1]); break;
    case MN_CMPLTDP: r = f64(o.w[0]) < f64(o.w[1]); break;
    case MN_RCPDP: {
        uint64_t u = uf64(1.0 / f64(o.w[0]));
        W64(u & 0xffffffff00000000ull);
        break;
    }
    case MN_RSQRDP: {
        uint64_t u = uf64(1.0 / sqrt(f64(o.w[0])));
        W64(u & 0xffffffff00000000ull);
        break;
    }
    default:
        halt(c, in, "unimplemented instruction");
        return;
    }
    if (w32) {
        if (DPAIR) {
            wr32(c, ds, dr & ~1, r, d);         /* 32-bit result into a pair form */
        } else {
            wr32(c, ds, dr, r, d);
        }
    }
#undef W64
#undef W40
#undef DPAIR
}

/* --------------------------------------------------------- fetch packets */

static const C6xFP *get_fp(C674x *c, uint32_t fp)
{
    C6xFP *e = &c->fpcache[(fp >> 5) & c->fpcache_mask];
    if (e->addr != fp) {
        int i = 0;
        e->addr = fp;
        e->n = c674x_decode_fp(c, fp, e->insn, 14);
        for (int h = 0; h < 16; h++) {
            while (i < e->n && e->insn[i].addr < fp + 2 * h) {
                i++;
            }
            e->at[h] = i;
        }
        memset(e->epn, 0, sizeof(e->epn));
    }
    return e;
}

static void c674x_flush_epc(C674x *c)
{
    for (uint32_t i = 0; i < C6X_EPC_SIZE; i++) {
        c->eptab[i].pc = 1;
    }
    c->epa_used = 0;
    c->epa_resets++;
    c->epa_gen++;
}

void c674x_flush_decode(C674x *c)
{
    for (uint32_t i = 0; i <= c->fpcache_mask; i++) {
        c->fpcache[i].addr = 1;
    }
    c674x_flush_epc(c);
    c->epa_resets--;
}

/*
 * gather the execute packet at pc; returns count, sets *next, its SPMASK unit
 * bits and its EPF_* flags. The result is kept in the fetch packet; a packet
 * that runs into the next fetch packet is used from there only while that one
 * is still in the decode cache.
 */
static int fetch_ep(C674x *c, uint32_t pc, const C6xInsn **out, uint32_t *next,
                    unsigned *mask, unsigned *flags)
{
    C6xFP *fp0 = (C6xFP *)get_fp(c, pc & ~31u);
    const C6xFP *fp = fp0;
    int n = 0, i = fp0->at[(pc & 31) >> 1], i0 = i, k = i < fp0->n ? fp0->epn[i] : 0;

    if (k) {
        int n1 = fp0->n - i;
        const C6xFP *f2 = NULL;
        if (k > n1) {
            f2 = &c->fpcache[((fp0->addr + 32) >> 5) & c->fpcache_mask];
            if (f2->addr != fp0->addr + 32) {
                goto slow;
            }
        } else {
            n1 = k;
        }
        for (int j = 0; j < n1; j++) {
            out[j] = &fp0->insn[i + j];
        }
        if (f2) {
            for (int j = 0; j < k - n1; j++) {
                out[n1 + j] = &f2->insn[j];
            }
            *next = k - n1 < f2->n ? f2->insn[k - n1].addr : f2->addr + 32;
        } else {
            *next = i + k < fp0->n ? fp0->insn[i + k].addr : fp0->addr + 32;
        }
        *mask = fp0->epmask[i];
        *flags = fp0->epflags[i];
        return k;
    }
slow:
    for (;;) {
        if (i >= fp->n) {
            fp = get_fp(c, (fp->addr + 32) & ~31u);
            i = 0;
            if (!fp->n) {
                break;
            }
        }
        out[n++] = &fp->insn[i];
        if (!fp->insn[i].p || n >= C6X_EP_MAX) {
            i++;
            break;
        }
        i++;
    }
    if (i < fp->n) {
        *next = fp->insn[i].addr;
    } else {
        *next = fp->addr + 32;
    }
    *mask = 0;
    *flags = 0;
    for (int j = 0; j < n; j++) {
        int mn = out[j]->mn;
        if (mn == MN_SPMASK || mn == MN_SPMASKR) {
            *mask |= out[j]->cst;
        } else if (mn == MN_SPLOOP || mn == MN_SPLOOPD || mn == MN_SPLOOPW) {
            *flags |= EPF_SPLOOP;
        } else if (mn == MN_SPKERNEL || mn == MN_SPKERNELR) {
            *flags |= EPF_SPKERNEL;
        }
    }
    /* keep it if it starts in this fetch packet and ends in it or the next */
    if (n && i0 < fp0->n && (fp == fp0 || (fp->addr == fp0->addr + 32 && fp->n))) {
        fp0->epn[i0] = n;
        fp0->epmask[i0] = *mask;
        fp0->epflags[i0] = *flags;
    }
    return n;
}

/* ---------------------------------------------------------------- SPLOOP */


static int sp_delay(int field, int ii)
{
    int cb = ii <= 1 ? 0 : ii <= 2 ? 1 : ii <= 4 ? 2 : ii <= 8 ? 3 : 4;
    int stg = 0, sb = 6 - cb;
    int cyc = field & ((1 << cb) - 1);
    for (int i = 0; i < sb; i++) {
        stg |= ((field >> (5 - i)) & 1) << i;
    }
    return stg * ii + cyc;
}

static void lrec_abort(C674x *c);

static void sp_start(C674x *c, const C6xInsn *in)
{
    /* clear the state, not the instruction buffer (refilled while loading) */
    memset(&c->sp, 0, offsetof(typeof(c->sp), buf));
    lrec_abort(c);                              /* a recording belongs to one invocation */
    memset(c->sp.nslot, 0, sizeof(c->sp.nslot));
    c->sp.active = true;
    c->sp.fresh = true;
    c->sp.loading = true;
    c->sp.fetch = true;
    c->sp.kind = in->mn == MN_SPLOOP ? 0 : in->mn == MN_SPLOOPD ? 1 : 2;
    c->sp.ii = in->n < 1 ? 1 : in->n > C6X_MAXII ? C6X_MAXII : in->n;
    c->sp.creg = in->creg;
    c->sp.z = in->z;
    c->sp.started = 1;
    if (c->sp.creg && c->sp.kind != 2) {
        /* a conditional SPLOOP(D) may reload: its condition 4 cycles before
         * the last kernel stage boundary decides (before k = 3: this one) */
        memset(c->sp.cond, cond_true(c, c->sp.creg, c->sp.z), sizeof(c->sp.cond));
    }
    if (c->sp.kind == 0) {
        if (c->cr[CR_ILC] == 0) {
            c->sp.zero = true;
            c->sp.started = 0;
            c->sp.terminated = true;
            c->sp.term_k = 0;
        } else {
            c->cr[CR_ILC]--;
        }
    }
}

/* end of a loop invocation: the cycle after its last instruction from the buffer */
static int sp_inv_end(const C674x *c, int base, int started, bool zero)
{
    int ii = c->sp.ii;
    return base + (zero ? ((c->sp.dynlen + ii - 1) / ii) * ii : (started - 1) * ii + c->sp.dynlen);
}

/*
 * Reload (nested loops, SPRUFE8B 7.9.6): the buffer re-enables its
 * instructions in load order from loop cycle k on, while the previous
 * invocation drains. ILC = RILC - 1; RILC = 0 skips the invocation (its
 * instructions run as NOPs to the last reloading stage boundary, where the
 * reload condition is tested again).
 */
static void sp_reload(C674x *c, int k)
{
    if (c->sp.started) {
        c->sp.old.on = true;
        c->sp.old.base = c->sp.base;
        c->sp.old.started = c->sp.started;
        c->sp.old.first = c->sp.reloaded ? 0 : 1;
        c->sp.old.end = sp_inv_end(c, c->sp.base, c->sp.started, false);
    }
    c->sp.base = k;
    c->sp.reloaded = true;
    c->sp.reload_ok = false;
    c->sp.reload_go = false;
    c->sp.zero = false;
    if (c->cr[CR_RILC] == 0) {
        c->sp.started = 0;
        c->sp.terminated = false;               /* tested at the last reloading stage boundary */
        c->sp.zero = true;
    } else {
        c->cr[CR_ILC] = c->cr[CR_RILC] - 1;
        c->sp.started = 1;
        c->sp.terminated = false;
    }
}

/* the reload condition at the current invocation's last kernel stage boundary k */
static void sp_reload_test(C674x *c, int k)
{
    if (c->sp.creg && c->sp.kind != 2 && c->sp.cond[(k - 3) & 3]) {
        c->sp.reload_ok = true;
        if (c->sp.kernelr) {
            sp_reload(c, k);                    /* SPKERNELR: prolog overlaps the whole epilog */
        }
    }
}

/* one loop cycle after the packet's instructions ran */
static void sp_end_cycle(C674x *c)
{
    int ii = c->sp.ii;

    c->sp.k++;
    if (++c->sp.kr == ii) {
        c->sp.kr = 0;
    }
    int k = c->sp.k, rel = k - c->sp.base;
    if (c->sp.reload_go) {
        sp_reload(c, k);                        /* SPMASKR issued last cycle */
        rel = 0;
    }
    if (c->sp.old.on && k >= c->sp.old.end) {
        c->sp.old.on = false;
    }
    bool boundary = c->sp.reloaded ? rel > 0 && rel % ii == 0 : c->sp.kr == 0;
    if (boundary && !c->sp.terminated) {
        if (c->sp.reloaded && c->sp.zero) {
            /* skipped invocation (RILC = 0) */
            if (k >= sp_inv_end(c, c->sp.base, 0, true)) {
                c->sp.terminated = true;
                c->sp.term_k = k;
                sp_reload_test(c, k);
            }
        } else {
            bool forced = c->sp.kind != 0 && !c->sp.reloaded && rel <= 3;
            if (forced) {
                c->sp.started++;
            } else if (c->sp.kind == 2) {
                if (!c->sp.cond[(k - 3) & 3]) {
                    /* SPLOOPW: exit abruptly, no epilog */
                    c->sp.active = false;
                    c->sp.fetch = true;
                    return;
                }
                c->sp.started++;
            } else if (c->cr[CR_ILC] == 0) {
                c->sp.terminated = true;
                c->sp.term_k = k;
                if (!c->sp.loading) {
                    sp_reload_test(c, k);
                } else if (c->sp.creg && c->sp.kind != 2 && c->sp.cond[(k - 3) & 3]) {
                    /* the count ran out while the first iteration is still loading
                     * (body longer than ILC * ii; Dp1.01 FIR kernel 0x1181CF60, D30):
                     * the reload condition is decided here all the same; the reload
                     * itself waits for SPMASKR in the post-loop code */
                    c->sp.reload_ok = true;
                }
            } else {
                c->cr[CR_ILC]--;
                c->sp.started++;
            }
        }
        rel = k - c->sp.base;                   /* an SPKERNELR reload restarts the count */
    }
    if (!c->sp.loading) {
        if (c->sp.reloaded && !c->sp.terminated && c->sp.fetch && rel == c->sp.dynlen) {
            c->sp.fetch = false;                /* reload complete without an outer branch */
        }
        int end = sp_inv_end(c, c->sp.base, c->sp.started, c->sp.zero);
        if (c->sp.terminated && k >= end && !c->sp.old.on) {
            if (c->sp.reload_ok) {
                c->sp.fetch = true;             /* drained; the reload waits for SPMASKR */
            } else {
                c->sp.active = false;
                c->sp.fetch = true;
                return;
            }
        }
        if (c->sp.terminated && !c->sp.fetch && k - c->sp.term_k >= c->sp.delay) {
            c->sp.fetch = true;
        }
    }
}

/* ---------------------------------------------------------------- cycle */

static void run_deferred(C674x *c, bool all)
{
    for (int i = 0; i < c->ndfr; i++) {
        if (all || c->dfr[i].when <= c->cycle) {
            uint64_t now = c->cycle;
            typeof(c->dfr[0]) d = c->dfr[i];
            c->dfr[i] = c->dfr[--c->ndfr];
            i--;
            c->cycle = d.issue;                 /* writes are timed from issue */
            exec_table(c, &d.insn, d.lo);
            c->cycle = now;
        }
    }
}

static void take_interrupt(C674x *c, int n)
{
    run_deferred(c, true);
    commit(c, UINT64_MAX);
    c->nop_left = 0;
    if (n == 1) {
        c->cr[CR_NRP] = c->pc;
        c->cr[CR_NTSR] = c->cr[CR_TSR];
    } else {
        c->cr[CR_IRP] = c->pc;
        c->cr[CR_ITSR] = c->cr[CR_TSR];
        c->cr[CR_CSR] = (c->cr[CR_CSR] & ~CSR_PGIE) | ((c->cr[CR_TSR] & TSR_GIE) << 1);
    }
    c->cr[CR_CSR] &= ~CSR_GIE;
    c->cr[CR_TSR] &= ~(TSR_GIE | TSR_SPLX);
    c->cr[CR_IFR] &= ~(1u << n);
    c->cr[CR_ISTP] = (c->cr[CR_ISTP] & ~0x3e0u) | ((uint32_t)n << 5);
    c->pc = (c->cr[CR_ISTP] & ~0x3ffu) + 32 * n;
    c->idle = false;
    c->cycle += 6;                              /* interrupt entry overhead */
    c->ints_taken++;
}

static inline int pending_irq(C674x *c)
{
    uint32_t p = c->cr[CR_IFR] & c->cr[CR_IER];
    if (!(p & 0xfff2)) {
        return 0;
    }
    if ((p & 2) && (c->cr[CR_IER] & 2)) {
        return 1;                               /* NMI */
    }
    if (!(c->cr[CR_TSR] & TSR_GIE) || !(c->cr[CR_IER] & 2)) {
        return 0;
    }
    p &= 0xfff0;
    return p ? __builtin_ctz(p) : 0;
}

/* ------------------------------------------------- SPLOOP loading replay */

/*
 * The first iteration of a software-pipelined loop (loading) runs through
 * step(): the body comes from memory while earlier stages issue from the
 * buffer. The same loop loads the same way every invocation, so the first
 * time step() records each loading cycle (the memory packet's instructions,
 * the issue order of the packet with the buffer entries, the entries it
 * adds) and run_loading() replays it while every condition step() would test
 * holds: no branch in flight, no idle, no zero-trip or reload, the same
 * nop_left state, every buffer entry still inside its iterations. Anything
 * else falls back to step() for the rest of that loading.
 */
#define C6X_LREC_CYC 48
#ifdef LRSTAT
static unsigned long lrs[8];
#define LRS(i) (lrs[i]++)
static void __attribute__((destructor)) lrs_print(void)
{
    fprintf(stderr, "lrstat: replay_cyc %lu step_load_cyc %lu rec_start %lu rec_done %lu rec_abort %lu find_miss %lu bail %lu copy %lu\n",
            lrs[0], lrs[1], lrs[2], lrs[3], lrs[4], lrs[5], lrs[6], lrs[7]);
}
#else
#define LRS(i) ((void)0)
#endif
#define C6X_LREC_TAB 1024
typedef struct C6xLCyc {
    uint32_t pc, next;
    uint8_t mem;                /* a memory packet issued (nop_left was 0) */
    uint8_t nmem, n;            /* memory instructions, all instructions */
    uint8_t nadd, r;            /* buffer entries added, their slot (k % ii) */
    uint8_t ninsn, nslot;       /* buffer counts after the cycle */
    uint8_t addi[C6X_EP_MAX];   /* memory instruction index of each added entry */
    uint16_t moff;              /* its memory instructions: pool[moff ...] */
    uint8_t ord[C6X_EP_MAX + C6X_LOOPBUF]; /* issue order: < 16 memory, else 16 + buffer index */
} C6xLCyc;
typedef struct C6xLRec {
    uint32_t pc, gen;
    uint8_t ii, kind, creg, z;
    bool on;                    /* the scratch record: recording */
    int ncyc;
    int spk_mn, spk_n;          /* the SPKERNEL(R) of the last cycle */
    uint32_t pool_off, npool;   /* byte offset of the instruction copies, their count */
    C6xLCyc cyc[];
} C6xLRec;
#define LREC_POOL(r) ((C6xInsn *)((char *)(r) + (r)->pool_off))
#define LREC_SCRATCH (sizeof(C6xLRec) + C6X_LREC_CYC * sizeof(C6xLCyc) + C6X_LREC_CYC * C6X_EP_MAX * sizeof(C6xInsn))

static unsigned lrec_hash(uint32_t pc)
{
    return (pc * 0x9e3779b1u) >> 22;            /* C6X_LREC_TAB = 2^10 */
}

static C6xLRec *lrec_find(C674x *c, uint32_t pc)
{
    C6xLRec *r = c->lrtab ? c->lrtab[lrec_hash(pc)] : NULL;
    if (r && r->pc == pc && r->gen == c->epa_gen && r->ii == c->sp.ii &&
        r->kind == c->sp.kind && r->creg == c->sp.creg && r->z == c->sp.z) {
        return r;
    }
#ifdef LRSTAT
    if (c->sp.k == 0) {
        static unsigned long why[4]; static uint32_t pcs[64]; static int npcs;
        why[!r ? 0 : r->pc != pc ? 1 : r->gen != c->epa_gen ? 2 : 3]++;
        int f = 0;
        for (int i = 0; i < npcs; i++) f |= pcs[i] == pc;
        if (!f && npcs < 64) pcs[npcs++] = pc;
        if (((why[0] + why[1] + why[2] + why[3]) & 0x3ffff) == 0)
            fprintf(stderr, "lrfind: empty %lu pc %lu gen %lu other %lu loops %d gen %u\n", why[0], why[1], why[2], why[3], npcs, c->epa_gen);
    }
#endif
    return NULL;
}

static void lrec_abort(C674x *c)
{
    if (c->lrcur && c->lrcur->on) {
        LRS(4);
        c->lrcur->on = false;
    }
}

/* step(): one loading cycle k ran (ep[0..n), nmem from memory), ninsn0 entries before it */
static void lrec_cycle(C674x *c, int k, uint32_t pc, uint32_t next, bool mem_ok,
                       const C6xInsn *const *ep, int n, int nmem, unsigned mask,
                       int ninsn0, bool last)
{
    C6xLRec *rec = c->lrcur;
    if (k == 0) {
        lrec_abort(c);
        if (!c->lrtab || lrec_find(c, pc)) {
            return;
        }
        LRS(2);
        if (!c->lrcur) {
            c->lrcur = malloc(LREC_SCRATCH);
        }
        rec = c->lrcur;
        rec->on = true;
        rec->pool_off = sizeof(C6xLRec) + C6X_LREC_CYC * sizeof(C6xLCyc);
        rec->npool = 0;
        rec->pc = pc;
        rec->gen = c->epa_gen;
        rec->ii = c->sp.ii;
        rec->kind = c->sp.kind;
        rec->creg = c->sp.creg;
        rec->z = c->sp.z;
        rec->ncyc = 0;
    }
    if (!rec || !rec->on) {
        return;
    }
    if (rec->ncyc != k || k >= C6X_LREC_CYC || c->nbr || c->idle || c->sp.zero ||
        c->sp.reloaded || c->sp.reload_ok || c->sp.old.on || rec->gen != c->epa_gen ||
        c->sp.ninsn >= C6X_LOOPBUF) {
#ifdef LRSTAT
        static unsigned long ab[12];
        ab[rec->ncyc != k ? 0 : k >= C6X_LREC_CYC ? 1 : c->nbr ? 3 : c->idle ? 4 : c->sp.zero ? 5 :
           c->sp.reloaded ? 6 : c->sp.reload_ok ? 7 : c->sp.old.on ? 8 : rec->gen != c->epa_gen ? 9 : 10]++;
        if ((++ab[11] & 0xffff) == 0)
            fprintf(stderr, "lrabort: ncyc %lu cap %lu skipped %lu nbr %lu idle %lu zero %lu rel %lu rok %lu old %lu gen %lu full %lu pc %x k %d\n",
                    ab[0], ab[1], ab[2], ab[3], ab[4], ab[5], ab[6], ab[7], ab[8], ab[9], ab[10], rec->pc, k);
#endif
        lrec_abort(c);
        return;
    }
    C6xLCyc *cy = &rec->cyc[k];
    cy->pc = pc;
    cy->next = next;
    cy->mem = mem_ok;
    cy->nmem = nmem;
    cy->moff = rec->npool;
    for (int i = 0; i < nmem; i++) {
        LREC_POOL(rec)[rec->npool++] = *ep[i];
    }
    /* the buffer entries step() considers this cycle, before the iteration
     * limit (k - lc < started * ii, tested again at replay): those loaded
     * in earlier cycles of this slot that SPMASK does not mask */
    uint8_t cand[C6X_LOOPBUF];
    int nc = 0, r = c->sp.kr;
    for (int j = 0; j < c->sp.nslot[r]; j++) {
        const C6xLoopInsn *e = &c->sp.buf[c->sp.slot[r][j]];
        if (k - e->lc > 0 && !(mask & e->insn.umask)) {
            cand[nc++] = c->sp.slot[r][j];
        }
    }
    int m = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < nmem; i++) {
            if (ep[i]->st == pass) {
                cy->ord[m++] = i;
            }
        }
        for (int j = 0; j < nc; j++) {
            if (c->sp.buf[cand[j]].insn.st == pass) {
                cy->ord[m++] = 16 + cand[j];
            }
        }
    }
    cy->n = m;
    cy->nadd = 0;
    for (int i = 0; mem_ok && i < nmem; i++) {
        const C6xInsn *in = ep[i];
        if (in->unit == U_N || (mask & in->umask) || (in->mn == MN_BNOP && in->x == 0xff)) {
            continue;
        }
        cy->addi[cy->nadd++] = i;
    }
    if (ninsn0 + cy->nadd != c->sp.ninsn) {
        lrec_abort(c);
        return;
    }
    cy->r = c->sp.kr;
    cy->ninsn = c->sp.ninsn;
    cy->nslot = c->sp.nslot[c->sp.kr];
    rec->ncyc = k + 1;
    if (last) {
        rec->spk_mn = -1;
        for (int i = 0; i < nmem; i++) {
            if (ep[i]->mn == MN_SPKERNEL || ep[i]->mn == MN_SPKERNELR) {
                rec->spk_mn = ep[i]->mn;
                rec->spk_n = ep[i]->n;
            }
        }
        unsigned h = lrec_hash(rec->pc);
        size_t sc = sizeof(C6xLRec) + rec->ncyc * sizeof(C6xLCyc);
        C6xLRec *f = malloc(sc + rec->npool * sizeof(C6xInsn));
        memcpy(f, rec, sc);
        memcpy((char *)f + sc, LREC_POOL(rec), rec->npool * sizeof(C6xInsn));
        f->pool_off = sc;
        f->on = false;
        free(c->lrtab[h]);
        c->lrtab[h] = f;
        rec->on = false;
        c->sp.btag = c->lrtab[h];
        LRS(3);
    }
}

/* replay loading cycles while step() would do exactly what was recorded */
static void run_loading(C674x *c, uint64_t end)
{
    C6xLRec *rec = c->sp.lrec;
    if (c->sp.k == 0) {
        rec = c->sp.lrec = lrec_find(c, c->pc);
    }
    if (!rec) {
        LRS(5);
        return;
    }
    bool copy = c->sp.btag != rec;
    while (c->cycle < end) {
        int k = c->sp.k;
        if (k >= rec->ncyc || !c->sp.active || !c->sp.loading || c->sp.fresh || c->sp.reloaded ||
            c->sp.zero || c->sp.reload_ok || c->sp.old.on || c->nbr || c->idle || c->halted ||
            rec->gen != c->epa_gen) {
            break;
        }
        const C6xLCyc *cy = &rec->cyc[k];
        const C6xInsn *min = LREC_POOL(rec) + cy->moff;
        if (cy->mem != (c->nop_left == 0) || (cy->mem && cy->pc != c->pc)) {
            LRS(6);
            break;
        }
        LRS(0);
        c->sp.kvalid = 0;
        if (c->npend) {
            commit(c, c->cycle);
        }
        if (c->ndfr) {
            run_deferred(c, false);
        }
        if (!cy->mem) {
            c->nop_left--;
            c->nop_cycles++;
        }
        if (c->sp.creg) {
            c->sp.cond[k & 3] = cond_true(c, c->sp.creg, c->sp.z);
        }
        int nops = 0;
        if (cy->n) {
            uint32_t next = cy->next;
            int lim = c->sp.started * c->sp.ii, m = 0;
            for (int i = 0; i < cy->n; i++) {
                int o = cy->ord[i];
                if (o < 16) {
                    int nn = exec_one(c, &min[o], next);
                    nops = nn > nops ? nn : nops;
                    m++;
                } else if (k - c->sp.buf[o - 16].lc < lim) {
                    exec_one(c, &c->sp.buf[o - 16].insn, next);
                    m++;
                }
            }
            c->insns += m;
            c->packets += m != 0;
        }
        if (copy) {
            LRS(7);
            c->sp.btag = NULL;
            for (int i = 0; i < cy->nadd; i++) {
                C6xLoopInsn *e = &c->sp.buf[cy->ninsn - cy->nadd + i];
                e->insn = min[cy->addi[i]];
                e->lc = k;
                c->sp.slot[cy->r][cy->nslot - cy->nadd + i] = cy->ninsn - cy->nadd + i;
            }
        }
        c->sp.ninsn = cy->ninsn;
        c->sp.nslot[cy->r] = cy->nslot;
        if (k == rec->ncyc - 1) {
            c->sp.loading = false;
            c->sp.dynlen = k + 1;
            c->sp.delay = rec->spk_mn == MN_SPKERNEL ? sp_delay(rec->spk_n, c->sp.ii) : 0;
            c->sp.kernelr = rec->spk_mn == MN_SPKERNELR;
            c->sp.fetch = false;
            c->sp.btag = rec;
        }
        if (cy->mem) {
            c->pc = cy->next;
            c->nop_left = nops;
        }
        sp_end_cycle(c);
        c->cycle++;
    }
}

static void step(C674x *c)
{
    const C6xInsn **ep = c->ep;
    int n = 0, nmem = 0, nops = 0;
    uint32_t next = c->pc;
    unsigned mask = 0, epf = 0;
    bool mem_ok;

    PC_COUNT(c, c->pc);

    if (c->sp.loading || c->sp.reloaded || !c->sp.active) {
        c->sp.kvalid = 0;                       /* run_kernel()'s lists may change */
    }
    if (c->npend) {
        commit(c, c->cycle);
    }
    if (c->ndfr) {
        run_deferred(c, false);
    }

    /* a taken branch reaches E1 */
    for (int i = 0; i < c->nbr; i++) {
        if (c->br[i].due <= c->cycle) {
            c->pc = c->br[i].to;
            c->nop_left = 0;
            c->idle = false;
            /* also while a reloaded invocation whose count ran out inside its first
             * iteration still drains (D30: Dp1.01 FIR 0x1181CF60, ILC 5, ii 3, body 16) */
            if (c->sp.active && c->sp.reloaded &&
                (c->sp.terminated ? c->sp.k < sp_inv_end(c, c->sp.base, c->sp.started, c->sp.zero)
                                  : c->sp.k - c->sp.base < c->sp.dynlen)) {
                c->sp.fetch = false;            /* outer-loop branch of a reload: PC waits at the target */
            } else {
                c->sp.active = false;
            }
            c->br[i] = c->br[--c->nbr];
            i--;
        }
    }

    if (c->idle) {
        int irq = pending_irq(c);
        if (irq) {
            take_interrupt(c, irq);
        } else if (c->cr[CR_IFR] & c->cr[CR_IER] & 0xfff2) {
            c->idle = false;                    /* enabled but GIE off: resume */
        } else {
            c->idle_cycles++;
            c->cycle++;
            return;
        }
    }

    mem_ok = c->nop_left == 0 && (!c->sp.active || c->sp.fetch);
    if (c->nop_left > 0) {
        c->nop_left--;
        c->nop_cycles++;
    }
    if (mem_ok && !c->nbr && !c->sp.active) {
        int irq = pending_irq(c);
        if (irq) {
            take_interrupt(c, irq);
        }
    }
    if (mem_ok && c->nbp && !c->bp_skip) {
        for (int i = 0; i < c->nbp; i++) {
            if (c->bp[i] == c->pc) {
                c->bp_hit = true;
                return;                         /* cycle not consumed */
            }
        }
    }
    c->bp_skip = false;
    if (mem_ok) {
        nmem = fetch_ep(c, c->pc, ep, &next, &mask, &epf);
        if (c->cache) {
            cache_fetch(c, c->pc);
            if (nmem && (ep[nmem - 1]->addr ^ c->pc) & ~31u) {
                cache_fetch(c, ep[nmem - 1]->addr);    /* packet spans two fetch packets */
            }
        }
        n = nmem;
    }

    /* SPLOOPW (and a conditional SPLOOP(D), for reload) records its
     * condition at the start of each loop cycle */
    if (c->sp.active && !c->sp.fresh && c->sp.creg) {
        c->sp.cond[c->sp.k & 3] = cond_true(c, c->sp.creg, c->sp.z);
    }

    /* instructions from the loop buffer for this loop cycle: the current
     * invocation's, and a draining one's after a reload */
    if (c->sp.active && !c->sp.fresh && !c->sp.reloaded) {
        int k = c->sp.k, r = c->sp.kr, lim = c->sp.started * c->sp.ii;
        int ns = c->sp.nslot[r];
        const uint8_t *slot = c->sp.slot[r];
        const C6xLoopInsn *buf = c->sp.buf;
        for (int j = 0; j < ns; j++) {
            const C6xLoopInsn *e = &buf[slot[j]];
            int dk = k - e->lc;
            if (dk <= 0 || dk >= lim) {
                continue;               /* not loaded yet, or its iterations are over */
            }
            if (mask & e->insn.umask) {
                continue;
            }
            ep[n++] = &e->insn;
        }
    } else if (c->sp.active && !c->sp.fresh) {
        const C6xLoopInsn *buf = c->sp.buf;
        for (int v = 0; v < 2; v++) {
            int base, lim, first;
            if (v == 0) {
                base = c->sp.base;
                lim = c->sp.started * c->sp.ii;
                first = c->sp.reloaded ? 0 : 1;     /* iteration 0 of the first came from memory */
            } else if (c->sp.old.on) {
                base = c->sp.old.base;
                lim = c->sp.old.started * c->sp.ii;
                first = c->sp.old.first;
            } else {
                break;
            }
            int rel = c->sp.k - base;
            if (rel < 0) {
                continue;
            }
            int r = rel % c->sp.ii, ns = c->sp.nslot[r];
            const uint8_t *slot = c->sp.slot[r];
            for (int j = 0; j < ns && n < C6X_EP_MAX + C6X_LOOPBUF; j++) {
                const C6xLoopInsn *e = &buf[slot[j]];
                int dk = rel - e->lc;
                if (dk < first || dk >= lim) {
                    continue;           /* not loaded yet, or its iterations are over */
                }
                if (mask & e->insn.umask) {
                    continue;
                }
                ep[n++] = &e->insn;
            }
        }
    }

    if (n) {
        if (c->trace) {
            c->trace(c, ep, n);
        }
        c->packets++;
        /* loads (and everything else) first, then stores */
        int nst = 0;
        for (int pass = 0; pass < 2; pass++) {
            if (pass == 1 && !nst) {
                break;
            }
            for (int i = 0; i < n; i++) {
                const C6xInsn *in = ep[i];
                int nn;
                if (in->st != (pass == 1)) {
                    nst += in->st;
                    continue;
                }
                if (i < nmem && c->sp.active && c->sp.loading && c->sp.zero &&
                    !(mask & in->umask)) {
                    continue;                   /* zero-trip SPLOOP: body as NOPs */
                }
                nn = exec_one(c, in, next);
                c->insns++;
                if (i < nmem && nn > nops) {
                    nops = nn;
                }
            }
        }
    }

    /* SPLOOP bookkeeping */
    if (c->sp.active && !c->sp.fresh) {
        bool was_loading = c->sp.loading;
        int ninsn0 = c->sp.ninsn;
        if (was_loading) {
            LRS(1);
            c->sp.lrec = NULL;                  /* this loading no longer follows its record */
        }
        if (c->sp.loading && mem_ok) {
            c->sp.btag = NULL;
            for (int i = 0; i < nmem; i++) {
                const C6xInsn *in = ep[i];
                if (in->unit == U_N || (mask & in->umask) ||
                    (in->mn == MN_BNOP && in->x == 0xff)) {
                    continue;
                }
                if (c->sp.ninsn < C6X_LOOPBUF) {
                    int r = c->sp.kr;
                    c->sp.buf[c->sp.ninsn].insn = *in;
                    c->sp.buf[c->sp.ninsn].lc = c->sp.k;
                    c->sp.slot[r][c->sp.nslot[r]++] = c->sp.ninsn;
                    c->sp.ninsn++;
                }
            }
            for (int i = 0; (epf & EPF_SPKERNEL) && i < nmem; i++) {
                if (ep[i]->mn == MN_SPKERNEL || ep[i]->mn == MN_SPKERNELR) {
                    c->sp.loading = false;
                    c->sp.dynlen = c->sp.k + 1;
                    c->sp.delay = ep[i]->mn == MN_SPKERNEL ? sp_delay(ep[i]->n, c->sp.ii) : 0;
                    c->sp.kernelr = ep[i]->mn == MN_SPKERNELR;
                    c->sp.fetch = false;
                }
            }
        }
        if (was_loading && !c->sp.reloaded && ((c->lrcur && c->lrcur->on) || c->sp.k == 0)) {
            lrec_cycle(c, c->sp.k, c->pc, next, mem_ok, ep, n, nmem, mask, ninsn0,
                       !c->sp.loading);
        }
        /* SPMASKR in the post-SPLOOP code: the reload point */
        if (mem_ok && c->sp.reload_ok && !c->sp.loading) {
            for (int i = 0; i < nmem; i++) {
                if (ep[i]->mn == MN_SPMASKR) {
                    c->sp.reload_go = true;
                }
            }
        }
        if (mem_ok) {
            c->pc = next;
            c->nop_left = nops;
        }
        /* a NOP n (or BNOP) fetched after the loop keeps its count when the
         * epilog drains; only a taken branch cuts it short */
        sp_end_cycle(c);
    } else {
        if (mem_ok) {
            c->pc = next;
            if (nops) {
                c->nop_left = nops;
            }
        }
        for (int i = 0; (epf & EPF_SPLOOP) && i < nmem; i++) {
            if (ep[i]->mn == MN_SPLOOP || ep[i]->mn == MN_SPLOOPD || ep[i]->mn == MN_SPLOOPW) {
                sp_start(c, ep[i]);
            }
        }
        c->sp.fresh = false;
    }
    c->cycle++;
}

/* ------------------------------------------------------------------ API */

void c674x_init(C674x *c, const C6xMem *mem)
{
    static bool once;
    if (!once) {
        init_delays();
        init_fn();
        once = true;
    }
    memset(c, 0, sizeof(*c));
    c->mem = *mem;
    c->fpcache_mask = 8191;
    c->fpcache = calloc(c->fpcache_mask + 1, sizeof(C6xFP));
    c->eptab = calloc(C6X_EPC_SIZE, sizeof(C6xEPSlot));
    c->eparena = malloc(C6X_EPA_SIZE);
    c->pg = calloc(1 << 16, sizeof(uintptr_t));
    c->lrtab = calloc(C6X_LREC_TAB, sizeof(C6xLRec *));
    for (int i = 0; i < c->mem.nram; i++) {
        uint32_t b = c->mem.ram[i].base, sz = c->mem.ram[i].size;
        for (uint32_t a = (b + 0xffff) & ~0xffffu; a >= b && a - b + 0x10000 <= sz && a - b + 0x10000 > a - b; a += 0x10000) {
            if (!c->pg[a >> 16]) {                  /* the first range wins, as in the scan */
                c->pg[a >> 16] = (uintptr_t)c->mem.ram[i].host + (a - b) - a;
            }
            if (a == 0xffff0000u) {
                break;
            }
        }
    }
    c674x_flush_decode(c);
}

void c674x_free(C674x *c)
{
    free(c->fpcache);
    c->fpcache = NULL;
    free(c->eptab);
    c->eptab = NULL;
    free(c->eparena);
    c->eparena = NULL;
    for (int i = 0; c->lrtab && i < C6X_LREC_TAB; i++) {
        free(c->lrtab[i]);
    }
    free(c->lrtab);
    c->lrtab = NULL;
    free(c->lrcur);
    c->lrcur = NULL;
}

void c674x_reset(C674x *c, uint32_t pc)
{
    memset(c->r, 0, sizeof(c->r));
    memset(c->cr, 0, sizeof(c->cr));
    c->cr[CR_CSR] = 0x14010100;                 /* C674x CPU ID, little endian */
    c->cr[CR_IER] = 1;
    c->pc = pc;
    c->npend = 0;
    memset(c->pwn, 0, sizeof(c->pwn));
    c->pend_done = c->cycle;
    c->nbr = 0;
    c->nop_left = 0;
    c->idle = false;
    c->halted = false;
    c->halt_reason[0] = 0;
    memset(&c->sp, 0, sizeof(c->sp));
    c674x_flush_decode(c);
}

void c674x_set_irq(C674x *c, int n, int level)
{
    if (level && (n == 1 || (n >= 4 && n <= 15))) {
        c->cr[CR_IFR] |= 1u << n;
    }
}

/*
 * Run the cycles of a multi-cycle NOP at once, outside SPLOOP: the same as
 * stepping them, since nothing issues and interrupts wait for the NOP's end.
 * Pending writes and deferred operations still happen at their own cycles
 * (commit order matters for two writes to one register); stops before a
 * branch reaches E1 and leaves the NOP's last cycle to step().
 */
#ifndef SKIP_LAST
#define SKIP_LAST 0
#endif
static void skip_nops(C674x *c, uint64_t end)
{
    uint64_t t1 = c->cycle + c->nop_left - SKIP_LAST, n;

    if (t1 > end) {
        t1 = end;
    }
    for (int i = 0; i < c->nbr; i++) {
        if (c->br[i].due < t1) {
            t1 = c->br[i].due;
        }
    }
    if (t1 <= c->cycle) {
        return;
    }
    n = t1 - c->cycle;
    for (;;) {
        uint64_t nx = t1;
        if (c->npend) {
            /* the first cycle from now with writes due (none due before
             * pend_done + 1) */
            uint64_t d = c->pend_done + 1 > c->cycle ? c->pend_done + 1 : c->cycle;
            for (; d < nx && d <= c->pend_done + C6X_PW; d++) {
                if (c->pwn[d & (C6X_PW - 1)]) {
                    nx = d;
                    break;
                }
            }
        }
        for (int i = 0; i < c->ndfr; i++) {
            if (c->dfr[i].when >= c->cycle && c->dfr[i].when < nx) {
                nx = c->dfr[i].when;
            }
        }
        if (nx >= t1) {
            break;
        }
        c->cycle = nx;
        commit(c, nx);
        run_deferred(c, false);
        c->cycle = nx + 1;
    }
    c->cycle = t1;
    c->nop_left -= n;
    c->nop_cycles += n;
}

/*
 * Straight-line code (no SPLOOP, no breakpoints, trace or cache model): the
 * cycles step() would run, without its general case. Most busy cycles of the
 * radio's DSP program are single-instruction packets outside SPLOOP, so the
 * per-packet work is what costs. Returns at once (nothing done this cycle)
 * whenever the packet or the state needs step(): a pending interrupt, a
 * packet that is not in the decode cache yet or spans two fetch packets, an
 * SPLOOP or SPMASK packet, deferred DP stages, IDLE, a multi-cycle NOP.
 */
/* run_plain()'s packet cache slot (C6X_EPC_SIZE slots of 8 bytes) */
static inline uint32_t epc_hash(uint32_t pc)
{
    /*
     * halfword index, the 256 KB of L2 RAM (where the radio's DSP code
     * runs) without collisions; the top nibble moves other regions (shared
     * RAM, DDR) elsewhere. The earlier hash cancelled bit 1 against bit 14:
     * pc and pc ^ 0x4002 always collided and evicted each other, 5.8 M
     * refills per 10 s of the live benchmark (now 0.13 M).
     */
    return ((pc >> 1) ^ ((pc >> 28) << 13)) & (C6X_EPC_SIZE - 1);
}

/*
 * A record's delay-0 results that may go straight to the register file:
 * writes become visible at the start of the next cycle, so a direct write
 * at issue is the same unless another instruction of the packet reads that
 * register (or writes it: not allowed by the ISA, left alone all the same).
 * The other instructions of the packet count with every register field
 * they have (exec_insn()'s forms: more than they read). Nothing else runs
 * between the issue and the next cycle's commit in run_plain() (a deferred
 * DP stage or a pending interrupt makes it return first).
 */
static int epc_reads(const C6xInsn *in, uint8_t *rd)
{
    int n = 0;
    if (in->ccr >= 0) {
        rd[n++] = in->ccr;
    }
    switch (in->xk) {
    case XK_FAST:
        if (in->fa < 64) rd[n++] = in->fa;
        if (in->fb < 64) rd[n++] = in->fb;
        break;
    case XK_MVKH:
        rd[n++] = (in->dside << 5) | (in->dst & 31);
        break;
    case XK_MVK: case XK_NOP:
        break;
    case XK_MEM:
        rd[n++] = (in->s2side << 5) | (in->src2 & 31);
        rd[n++] = (in->s2side << 5) | (in->src1 & 31);
        if (!in->ld) {
            rd[n++] = (in->tside << 5) | (in->dst & 31);
            rd[n++] = (in->tside << 5) | ((in->dst & 31) ^ 1);
        }
        break;
    default:
        /* everything exec_insn() runs: every register field counts as read,
         * with the other half of a pair (more than they read, never less);
         * CALLP also writes the return address to B3 (A3 on side 1) */
        if (in->mn == MN_CALLP) {
            rd[n++] = 3;
            rd[n++] = 32 + 3;
        }
        rd[n++] = (in->s1side << 5) | (in->src1 & 31);
        rd[n++] = (in->s1side << 5) | ((in->src1 & 31) ^ 1);
        rd[n++] = (in->s2side << 5) | (in->src2 & 31);
        rd[n++] = (in->s2side << 5) | ((in->src2 & 31) ^ 1);
        rd[n++] = (in->side << 5) | (in->src2 & 31);
        rd[n++] = (in->dside << 5) | (in->dst & 31);
        rd[n++] = (in->dside << 5) | ((in->dst & 31) ^ 1);
        rd[n++] = (in->side << 5) | (in->dst & 31);
        rd[n++] = (in->tside << 5) | (in->dst & 31);
        rd[n++] = (in->tside << 5) | ((in->dst & 31) ^ 1);
        break;
    }
    return n;
}

static int epc_writes(const C6xInsn *in)
{
    switch (in->xk) {
    case XK_FAST: return mn_delay[in->mn] == 0 ? in->fd : -1;
    case XK_MVK: case XK_MVKH: return (in->dside << 5) | (in->dst & 31);
    case XK_MEM:                                /* the base update of *R++ and the like */
        switch (in->mode) {
        case 0x0: case 0x1: case 0x4: case 0x5: return -1;
        default: return (in->s2side << 5) | (in->src2 & 31);
        }
    default: return -1;
    }
}

static void epc_direct(C6xInsn *in, int k)
{
    uint8_t rd[C6X_EPC_MAX][16];  /* at most 13 per instruction */
    int nr[C6X_EPC_MAX];

    for (int j = 0; j < k; j++) {
        if ((nr[j] = epc_reads(&in[j], rd[j])) < 0) {
            return;
        }
    }
    for (int j = 0; j < k; j++) {
        int w = epc_writes(&in[j]), ok = w >= 0;
        for (int i = 0; ok && i < k; i++) {
            if (i == j) {
                continue;
            }
            for (int m = 0; m < nr[i]; m++) {
                ok &= rd[i][m] != w;
            }
            ok &= epc_writes(&in[i]) != w;
            /* a load or a base update of another instruction: its target */
            if (in[i].xk == XK_MEM) {
                ok &= ((in[i].s2side << 5) | (in[i].src2 & 31)) != w;
                ok &= ((in[i].tside << 5) | (in[i].dst & 31)) != w;
                ok &= ((in[i].tside << 5) | ((in[i].dst & 31) ^ 1)) != w;
            }
        }
        if (ok) {
            in[j].xk = in[j].xk == XK_FAST ? XK_FASTD : in[j].xk == XK_MVK ? XK_MVKD :
                       in[j].xk == XK_MVKH ? XK_MVKHD : XK_MEMD;
            set_fn(&in[j]);
        }
    }
}

static void run_plain(C674x *c, uint64_t end)
{
    const C6xInsn **ep = c->ep;
    C6xEPC *prev = NULL;        /* the packet issued last, for chaining */
    uint32_t prev_gen = 0;

    while (c->cycle < end) {
        if (c->npend) {
            commit(c, c->cycle);
        }
        if (c->ndfr) {
            return;
        }
        for (int i = 0; i < c->nbr; i++) {
            if (c->br[i].due <= c->cycle) {
                c->pc = c->br[i].to;
                c->nop_left = 0;
                c->br[i] = c->br[--c->nbr];
                i--;
            }
        }
        if (c->nop_left > SKIP_LAST) {
            /* the NOP cycles at once, up to a branch's E1 (it makes
             * progress: the branches still in flight are due after this
             * cycle) */
            uint64_t c0 = c->cycle;
            skip_nops(c, end);
            if (c->cycle != c0) {
                continue;
            }
        }
        if (c->nop_left) {
            /* a cycle of a multi-cycle NOP: nothing issues, no interrupt */
            c->nop_left--;
            c->nop_cycles++;
            c->cycle++;
            continue;
        }
        if (!c->nbr && pending_irq(c)) {
            return;
        }

        uint32_t pc = c->pc;
        C6xEPC *e = NULL;
        if (prev && prev->succ_pc == pc && prev->succ_gen == c->epa_gen && prev_gen == c->epa_gen) {
            e = (C6xEPC *)(c->eparena + prev->succ_off);
        } else {
            C6xEPSlot *es = &c->eptab[epc_hash(pc)];
            if (es->pc == pc) {
                e = (C6xEPC *)(c->eparena + es->off);
                if (prev && prev_gen == c->epa_gen) {
                    prev->succ_pc = pc;
                    prev->succ_off = es->off;
                    prev->succ_gen = c->epa_gen;
                }
            }
        }
        if (e) {
            prev = e;
            prev_gen = c->epa_gen;
            int nops = 0;
            PC_COUNT(c, pc);
            c->packets++;
            for (int j = 0; j < e->k; j++) {
                const C6xInsn *in = &e->in[j];
                int nn;
                nn = exec_one(c, in, e->next);
                if (nn > nops) {
                    nops = nn;
                }
            }
            c->insns += e->k;
            c->pc = e->next;
            if (nops) {
                c->nop_left = nops;
            }
            c->cycle++;
            if (c->idle | c->halted | c->ndfr | c->sp.active) {
                return;
            }
            continue;
        }
                C6xFP *fp = &c->fpcache[(pc >> 5) & c->fpcache_mask];
        if (fp->addr != (pc & ~31u)) {
            return;
        }
        int i = fp->at[(pc & 31) >> 1];
        if (i >= fp->n) {
            return;
        }
        int k = fp->epn[i];
        if (!k || fp->epmask[i] || fp->epflags[i]) {
            return;
        }
        uint32_t next;
        int n1 = fp->n - i;
        if (k <= n1) {
            for (int j = 0; j < k; j++) {
                ep[j] = &fp->insn[i + j];
            }
            next = i + k < fp->n ? fp->insn[i + k].addr : fp->addr + 32;
        } else {
            /* the packet runs into the next fetch packet */
            const C6xFP *f2 = &c->fpcache[((fp->addr + 32) >> 5) & c->fpcache_mask];
            if (f2->addr != fp->addr + 32) {
                return;
            }
            for (int j = 0; j < n1; j++) {
                ep[j] = &fp->insn[i + j];
            }
            for (int j = 0; j < k - n1; j++) {
                ep[n1 + j] = &f2->insn[j];
            }
            next = k - n1 < f2->n ? f2->insn[k - n1].addr : f2->addr + 32;
        }
        if (k <= C6X_EPC_MAX) {
            /* keep a copy for next time, in issue order (stores last) */
            uint32_t sz = (offsetof(C6xEPC, in) + k * sizeof(C6xInsn) + 15) & ~15u;
            if (c->epa_used + sz > C6X_EPA_SIZE) {
                c674x_flush_epc(c);
            }
            C6xEPC *e = (C6xEPC *)(c->eparena + c->epa_used);
            int m = 0;
            for (int j = 0; j < k; j++) {
                if (!ep[j]->st) {
                    e->in[m++] = *ep[j];
                }
            }
            for (int j = 0; j < k; j++) {
                if (ep[j]->st) {
                    e->in[m++] = *ep[j];
                }
            }
            e->pc = pc;
            e->next = next;
            e->succ_pc = 1;
            e->succ_gen = c->epa_gen;
            e->k = k;
#ifndef NO_EPC_DIRECT
            epc_direct(e->in, k);
#endif
            C6xEPSlot *es = &c->eptab[epc_hash(pc)];
            es->pc = pc;
            es->off = c->epa_used;
            c->epa_used += sz;
            continue;           /* issue it from the copy */
        }
        int nops = 0, nst = 0;

        c->packets++;
        for (int j = 0; j < k; j++) {
            if (ep[j]->st) {
                nst++;
                continue;
            }
            int nn = exec_insn(c, ep[j], next);
            if (nn > nops) {
                nops = nn;
            }
        }
        for (int j = 0; nst && j < k; j++) {
            if (ep[j]->st) {
                int nn = exec_insn(c, ep[j], next);
                if (nn > nops) {
                    nops = nn;
                }
            }
        }
        c->insns += k;
        c->pc = next;
        if (nops) {
            c->nop_left = nops;
        }
        c->cycle++;
        if (c->idle | c->halted | c->ndfr | c->sp.active) {
            return;
        }
    }
}

/*
 * Kernel cycles of an SPLOOP (no fetch, no reload, every instruction of the
 * stage loaded and inside its iterations): what step() does in that state,
 * with the stage's instructions from a list built once per loop (buffer
 * order, stores last, as step()'s two passes issue them). Returns as soon as
 * anything else applies; step() takes over.
 */
static void run_kernel(C674x *c, uint64_t end)
{
    while (c->cycle < end) {
        if (c->npend) {
            commit(c, c->cycle);
        }
        if (c->ndfr | c->nbr | c->nop_left | c->idle | c->halted) {
            return;
        }
        if (!c->sp.active || c->sp.fresh || c->sp.reloaded || c->sp.loading || c->sp.fetch) {
            return;
        }
        int r = c->sp.kr, k = c->sp.k;
        if (!((c->sp.kvalid >> r) & 1)) {
            int n = 0, lo = INT16_MAX, hi = INT16_MIN;
            for (int pass = 0; pass < 2; pass++) {
                for (int j = 0; j < c->sp.nslot[r]; j++) {
                    const C6xLoopInsn *e = &c->sp.buf[c->sp.slot[r][j]];
                    if (e->insn.st != pass) {
                        continue;
                    }
                    c->sp.kidx[r][n++] = c->sp.slot[r][j];
                    lo = e->lc < lo ? e->lc : lo;
                    hi = e->lc > hi ? e->lc : hi;
                }
            }
            c->sp.kn[r] = n;
            c->sp.kminlc[r] = n ? lo : 0;
            c->sp.kmaxlc[r] = n ? hi : 0;
            c->sp.kvalid |= 1u << r;
        }
        int lim = c->sp.started * c->sp.ii;
        bool all = k - c->sp.kmaxlc[r] > 0 && k - c->sp.kminlc[r] < lim;
        if (c->sp.creg) {
            c->sp.cond[c->sp.k & 3] = cond_true(c, c->sp.creg, c->sp.z);
        }
        int n = c->sp.kn[r];
        if (!all) {
            /* prolog stages of a reload-free loop or the epilog: only the
             * instructions with k - lc in [1, started * ii), as step() */
            const uint8_t *idx = c->sp.kidx[r];
            uint32_t pc = c->pc;
            int m = 0;
            for (int i = 0; i < n; i++) {
                const C6xLoopInsn *e = &c->sp.buf[idx[i]];
                int dk = k - e->lc;
                if (dk <= 0 || dk >= lim) {
                    continue;
                }
                exec_one(c, &e->insn, pc);
                m++;
            }
            if (m) {
                c->packets++;
                c->insns += m;
            }
        } else if (n) {
            const uint8_t *idx = c->sp.kidx[r];
            uint32_t pc = c->pc;
            c->packets++;
            for (int i = 0; i < n; i++) {
                exec_one(c, &c->sp.buf[idx[i]].insn, pc);
            }
            c->insns += n;
        }
        sp_end_cycle(c);
        c->cycle++;
    }
}

uint64_t c674x_run(C674x *c, uint64_t cycles)
{
    uint64_t start = c->cycle, end = c->cycle + cycles;
    c->bp_hit = false;
    while (c->cycle < end && !c->halted && !c->bp_hit) {
        if (c->idle && !c->npend && !c->nbr && !(c->cr[CR_IFR] & c->cr[CR_IER] & 0xfff2)) {
            c->idle_cycles += end - c->cycle;   /* nothing can wake it before end */
            c->cycle = end;
            break;
        }
        if (c->nop_left > SKIP_LAST && !c->sp.active && !c->idle && !c->trace) {
            skip_nops(c, end);
        }
        if (!c->sp.active && !c->idle && !c->nbp && !c->trace && !c->cache) {
            uint64_t c0 = c->cycle;
            c->bp_skip = false;
            run_plain(c, end);
            if (c->cycle != c0) {
                continue;
            }
        }
#ifndef NO_RUN_LOADING
        if (c->sp.active && c->sp.loading && !c->sp.fresh && !c->nbp && !c->trace && !c->cache) {
            uint64_t c0 = c->cycle;
            run_loading(c, end);
            if (c->cycle != c0) {
                continue;
            }
        }
#endif
#ifndef NO_RUN_KERNEL
        if (c->sp.active && !c->sp.loading && !c->sp.fetch && !c->nbp && !c->trace && !c->cache) {
            uint64_t c0 = c->cycle;
            run_kernel(c, end);
            if (c->cycle != c0) {
                continue;
            }
        }
#endif
        step(c);
    }
    return c->cycle - start;
}
