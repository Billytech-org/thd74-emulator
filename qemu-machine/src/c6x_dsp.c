/*
 * OMAP-L138 DSP subsystem around the C674x core (see c6x_dsp.h).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "c6x_dsp.h"

#define AHCLK_HZ 12288000.0      /* TH-D74 codec oscillator X702 (AMCLK) */

static void dlog(C6xDsp *d, const char *fmt, uint32_t a, uint32_t v)
{
    char buf[128];
    if (!d->h.log) {
        return;
    }
    snprintf(buf, sizeof(buf), fmt, a, v);
    d->h.log(d->h.opaque, buf);
}

/* report an address once */
static void dlog_once(C6xDsp *d, const char *fmt, uint32_t a, uint32_t v)
{
    for (int i = 0; i < d->nlogged; i++) {
        if (d->logged[i] == a) {
            return;
        }
    }
    if (d->nlogged < 64) {
        d->logged[d->nlogged++] = a;
    }
    dlog(d, fmt, a, v);
}

/* ------------------------------------------------------- interrupt controller */

static void intc_raise(C6xDsp *d, int evt);

/* combined events 0-3 follow the unmasked flags of their group; a rising
 * output is an event of its own */
static void intc_update(C6xDsp *d)
{
    for (int g = 0; g < 4; g++) {
        uint32_t m = d->intc.flag[g] & ~d->intc.mask[g];
        bool on;
        if (g == 0) {
            m &= ~0xfu;
        }
        on = m != 0;
        if (on && !(d->intc.level & (1 << g))) {
            d->intc.level |= 1 << g;
            intc_raise(d, g);
        } else if (!on) {
            d->intc.level &= ~(1 << g);
        }
    }
}

static void intc_raise(C6xDsp *d, int evt)
{
    if (evt < 0 || evt > 127) {
        return;
    }
    d->intc.flag[evt >> 5] |= 1u << (evt & 31);
    for (int n = 4; n < 16; n++) {
        int sel = (d->intc.intmux[(n - 4) >> 2] >> (8 * (n & 3))) & 0x7f;
        if (sel == evt) {
            c674x_set_irq(&d->cpu, n, 1);
        }
    }
    if (evt >= 4) {
        intc_update(d);
    }
}

void c6x_dsp_event(C6xDsp *d, int evt)
{
    intc_raise(d, evt);
}

static uint32_t intc_read(C6xDsp *d, uint32_t o)
{
    int g = (o >> 2) & 3;
    switch (o & ~0xcu) {
    case 0x000: return d->intc.flag[g];
    case 0x080: return d->intc.mask[g];
    case 0x0a0: return d->intc.flag[g] & ~d->intc.mask[g];
    case 0x0c0: return d->intc.expmask[g];
    case 0x0e0: return d->intc.flag[g] & ~d->intc.expmask[g];
    }
    if (o >= 0x104 && o <= 0x10c) {
        return d->intc.intmux[(o - 0x104) >> 2];
    }
    if (o == 0x140 || o == 0x144) {
        return d->intc.aegmux[(o - 0x140) >> 2];
    }
    if (o == 0x188) {
        return d->intc.intdmask;
    }
    return o < 0x200 ? d->intc.regs[o >> 2] : 0;
}

static void intc_write(C6xDsp *d, uint32_t o, uint32_t v)
{
    int g = (o >> 2) & 3;
    switch (o & ~0xcu) {
    case 0x020:                                 /* EVTSET */
        for (int b = 0; b < 32; b++) {
            if (v & (1u << b)) {
                intc_raise(d, g * 32 + b);
            }
        }
        return;
    case 0x040:                                 /* EVTCLR */
        d->intc.flag[g] &= ~v;
        intc_update(d);
        return;
    case 0x080:                                 /* EVTMASK */
        d->intc.mask[g] = v;
        intc_update(d);
        return;
    case 0x0c0:
        d->intc.expmask[g] = v;
        return;
    }
    if (o >= 0x104 && o <= 0x10c) {
        d->intc.intmux[(o - 0x104) >> 2] = v & 0x7f7f7f7f;
        return;
    }
    if (o == 0x140 || o == 0x144) {
        d->intc.aegmux[(o - 0x140) >> 2] = v;
        return;
    }
    if (o == 0x188) {
        d->intc.intdmask = v;
        return;
    }
    if (o < 0x200) {
        d->intc.regs[o >> 2] = v;
    }
}

/* ------------------------------------------------------------------- EDMA3 */

#define P_OPT 0
#define P_SRC 1
#define P_ABCNT 2
#define P_DST 3
#define P_BIDX 4
#define P_LINK 5
#define P_CIDX 6
#define P_CCNT 7

static uint32_t *pset(C6xDsp *d, int n)
{
    return (uint32_t *)(d->edma.param + 32 * (n & 127));
}

static void edma_irq_update(C6xDsp *d, bool pulse)
{
    bool on = (d->edma.ipr & d->edma.ier & d->edma.drae[1]) != 0;
    if (on && (!d->edma.int1 || pulse)) {
        intc_raise(d, C6X_DSP_EVT_EDMA_CC0_INT1);
    }
    d->edma.int1 = on;
}

static void edma_copy(C6xDsp *d, uint32_t src, uint32_t dst, uint32_t n)
{
    if (!((src | dst | n) & 3)) {
        for (uint32_t i = 0; i < n; i += 4) {
            c674x_wr(&d->cpu, dst + i, c674x_rd(&d->cpu, src + i, 4), 4);
        }
        d->edma.words += n / 4;
    } else {
        for (uint32_t i = 0; i < n; i++) {
            c674x_wr(&d->cpu, dst + i, c674x_rd(&d->cpu, src + i, 1), 1);
        }
    }
}

static void edma_trigger(C6xDsp *d, int ch);

/* one synchronisation event on channel ch (PaRAM set ch: no DCHMAP here) */
static void edma_transfer(C6xDsp *d, int ch)
{
    uint32_t *p = pset(d, ch);
    uint32_t opt = p[P_OPT];
    uint32_t acnt = p[P_ABCNT] & 0xffff, bcnt = p[P_ABCNT] >> 16;
    uint32_t ccnt = p[P_CCNT] & 0xffff;
    int16_t sbidx = p[P_BIDX] & 0xffff, dbidx = p[P_BIDX] >> 16;
    int16_t scidx = p[P_CIDX] & 0xffff, dcidx = p[P_CIDX] >> 16;
    uint16_t link = p[P_LINK] & 0xffff, bcntrld = p[P_LINK] >> 16;
    int tcc = (opt >> 12) & 63;
    bool final;

    if (!acnt || !bcnt || !ccnt) {              /* null set: completes at once */
        final = true;
    } else if (opt & 4) {                       /* AB-synchronised: one frame */
        uint32_t s = p[P_SRC], t = p[P_DST];
        for (uint32_t b = 0; b < bcnt; b++) {
            edma_copy(d, s, t, acnt);
            s += sbidx;
            t += dbidx;
        }
        p[P_SRC] += scidx;
        p[P_DST] += dcidx;
        ccnt--;
        p[P_CCNT] = (p[P_CCNT] & ~0xffffu) | ccnt;
        final = ccnt == 0;
    } else {                                    /* A-synchronised: one array */
        edma_copy(d, p[P_SRC], p[P_DST], acnt);
        if (bcnt > 1) {
            p[P_SRC] += sbidx;
            p[P_DST] += dbidx;
            bcnt--;
        } else {
            p[P_SRC] += scidx;
            p[P_DST] += dcidx;
            ccnt--;
            p[P_CCNT] = (p[P_CCNT] & ~0xffffu) | ccnt;
            bcnt = bcntrld;
        }
        p[P_ABCNT] = (p[P_ABCNT] & 0xffff) | (bcnt << 16);
        final = ccnt == 0;
    }
    d->edma.transfers++;

    if (final) {
        if (!(opt & 8)) {                       /* not STATIC: link or null */
            if (link != 0xffff) {
                memcpy(p, d->edma.param + (link & 0x3fe0), 32);
                /* E2: name each ping-pong buffer once (receive: destination, transmit: source) */
                dlog_once(d, ch ? "edma: buffer 0x%08x (transmit, ch %u)" : "edma: buffer 0x%08x (receive, ch %u)",
                          ch ? p[P_SRC] : p[P_DST], ch);
                if ((link & 0x3fe0) >= 128 * 32) {
                    dlog(d, "edma: link %04x out of range (ch %u)", link, ch);
                }
            } else {
                memset(p, 0, 32);
                p[P_LINK] = 0xffff;
            }
        }
        if (opt & (1u << 20)) {
            d->edma.ipr |= 1u << (tcc & 31);
        }
        if (opt & (1u << 22)) {
            edma_trigger(d, tcc);
        }
    } else {
        if (opt & (1u << 21)) {
            d->edma.ipr |= 1u << (tcc & 31);
        }
        if (opt & (1u << 23)) {
            edma_trigger(d, tcc);
        }
    }
    edma_irq_update(d, false);
}

static void edma_trigger(C6xDsp *d, int ch)
{
    static int depth;
    if (ch >= 32 || depth > 8) {
        return;
    }
    depth++;
    edma_transfer(d, ch);
    depth--;
}

/* a peripheral's DMA request: event register, then the transfer if enabled */
static void edma_event(C6xDsp *d, int ch)
{
    uint32_t b = 1u << ch;
    if (d->edma.er & b) {
        d->edma.emr |= b;
    }
    d->edma.er |= b;
    if (d->edma.eer & b) {
        d->edma.er &= ~b;
        edma_trigger(d, ch);
    }
}

static void edma_pending(C6xDsp *d)
{
    uint32_t go = d->edma.er & d->edma.eer;
    d->edma.er &= ~go;
    for (int ch = 0; go; ch++, go >>= 1) {
        if (go & 1) {
            edma_trigger(d, ch);
        }
    }
}

/* channel registers; mask = all bits (global) or the region's DRAE */
static uint32_t edma_ch_read(C6xDsp *d, uint32_t o, uint32_t mask)
{
    switch (o) {
    case 0x00: return d->edma.er & mask;
    case 0x18: return d->edma.cer & mask;
    case 0x20: return d->edma.eer & mask;
    case 0x50: return d->edma.ier & mask;
    case 0x68: return d->edma.ipr & mask;
    case 0x80: return d->edma.qer;
    case 0x84: return d->edma.qeer;
    }
    return 0;
}

static void edma_ch_write(C6xDsp *d, uint32_t o, uint32_t v, uint32_t mask)
{
    v &= mask;
    switch (o) {
    case 0x08: d->edma.er &= ~v; break;                         /* ECR */
    case 0x10:                                                  /* ESR */
        for (int ch = 0; ch < 32; ch++) {
            if (v & (1u << ch)) {
                edma_trigger(d, ch);
            }
        }
        break;
    case 0x28: d->edma.eer &= ~v; break;                        /* EECR */
    case 0x30: d->edma.eer |= v; edma_pending(d); break;        /* EESR */
    case 0x38: break;                                           /* SER */
    case 0x40: break;                                           /* SECR */
    case 0x58: d->edma.ier &= ~v; edma_irq_update(d, false); break;   /* IECR */
    case 0x60: d->edma.ier |= v; edma_irq_update(d, false); break;    /* IESR */
    case 0x70: d->edma.ipr &= ~v; edma_irq_update(d, false); break;   /* ICR */
    case 0x78: edma_irq_update(d, true); break;                 /* IEVAL */
    case 0x84: case 0x88: case 0x8c: case 0x90: case 0x94:
        if (v) {
            dlog_once(d, "edma: QDMA register +%03x = %08x (not modelled)", o, v);
        }
        break;
    }
}

static uint32_t edma_read(C6xDsp *d, uint32_t o)
{
    if (o >= 0x4000 && o < 0x4000 + sizeof(d->edma.param)) {
        return *(uint32_t *)(d->edma.param + (o - 0x4000));
    }
    if (o >= 0x340 && o < 0x360 && !(o & 4)) {
        return d->edma.drae[(o - 0x340) >> 3];
    }
    if (o == 0x300) {
        return d->edma.emr;
    }
    if (o >= 0x1000 && o < 0x1100) {
        return edma_ch_read(d, o - 0x1000, ~0u);
    }
    if (o >= 0x2000 && o < 0x2800) {
        int r = (o - 0x2000) >> 9;
        return edma_ch_read(d, (o - 0x2000) & 0x1ff, d->edma.drae[r]);
    }
    if (o == 0x0004) {
        return 0x00224043;          /* CCCFG: 32 channels, 128 sets, 2 TCs, 4 regions */
    }
    return o < 0x1000 ? d->edma.glob[o >> 2] : 0;
}

static void edma_write(C6xDsp *d, uint32_t o, uint32_t v, int size)
{
    if (o >= 0x4000 && o < 0x4000 + sizeof(d->edma.param)) {
        uint8_t *p = d->edma.param + (o - 0x4000);
        memcpy(p, &v, size);
        return;
    }
    if (o >= 0x340 && o < 0x360 && !(o & 4)) {
        d->edma.drae[(o - 0x340) >> 3] = v;
        edma_irq_update(d, false);
        return;
    }
    if (o == 0x308) {
        d->edma.emr &= ~v;
        return;
    }
    if (o >= 0x1000 && o < 0x1100) {
        edma_ch_write(d, o - 0x1000, v, ~0u);
        return;
    }
    if (o >= 0x2000 && o < 0x2800) {
        int r = (o - 0x2000) >> 9;
        edma_ch_write(d, (o - 0x2000) & 0x1ff, v, d->edma.drae[r]);
        return;
    }
    if (o < 0x1000) {
        d->edma.glob[o >> 2] = v;
    }
}

/* ------------------------------------------------------------------- McASP0 */

enum { M_GBLCTL = 0x44, M_RGBLCTL = 0x60, M_RFMT = 0x68, M_AFSRCTL = 0x6c, M_RTDM = 0x78,
       M_RSTAT = 0x80, M_XGBLCTL = 0xa0, M_XFMT = 0xa8, M_AFSXCTL = 0xac, M_ACLKXCTL = 0xb0,
       M_AHCLKXCTL = 0xb4, M_XTDM = 0xb8, M_XSTAT = 0xc0, M_SRCTL = 0x180 };

static void mcasp_config(C6xDsp *d)
{
    uint32_t *r = d->mcasp.r;
    int hdiv = (r[M_AHCLKXCTL / 4] & 0xfff) + 1;
    int cdiv = (r[M_ACLKXCTL / 4] & 0x1f) + 1;
    int ssz = (r[M_XFMT / 4] >> 4) & 0xf;
    int slotbits = ssz >= 3 ? (ssz + 1) * 2 : 32;
    int nslots = (r[M_AFSXCTL / 4] >> 7) & 0x1ff;
    double bitclk = AHCLK_HZ / hdiv / cdiv;

    if (nslots < 2) {
        nslots = 1;                 /* burst mode: treat as one slot per frame */
    }
    d->mcasp.nslots = nslots;
    d->mcasp.slot_cycles = d->cpu_hz * slotbits / bitclk;
    d->mcasp.nrx = d->mcasp.ntx = 0;
    for (int s = 0; s < 16; s++) {
        int mode = r[(M_SRCTL + 4 * s) / 4] & 3;
        if (mode == 2) {
            d->mcasp.rx_ser[d->mcasp.nrx++] = s;
        } else if (mode == 1) {
            d->mcasp.tx_ser[d->mcasp.ntx++] = s;
        }
    }
}

static void mcasp_gbl(C6xDsp *d, uint32_t v)
{
    bool rx = (v & 0x18) == 0x18, tx = (v & 0x1800) == 0x1800;
    d->mcasp.gbl = v;
    if ((rx && !d->mcasp.rx_on) || (tx && !d->mcasp.tx_on)) {
        mcasp_config(d);
        if (!d->mcasp.rx_on && !d->mcasp.tx_on) {
            d->mcasp.next_slot = d->cpu.cycle + d->mcasp.slot_cycles;
            d->mcasp.slot = 0;
        }
        dlog(d, "mcasp: running, slot every %u cycles, %u slots", (uint32_t)d->mcasp.slot_cycles,
             d->mcasp.nslots);
        {
            uint32_t txm = 0, rxm = 0;
            for (int i = 0; i < d->mcasp.ntx; i++) {
                txm |= 1u << d->mcasp.tx_ser[i];
            }
            for (int i = 0; i < d->mcasp.nrx; i++) {
                rxm |= 1u << d->mcasp.rx_ser[i];
            }
            dlog(d, "mcasp: serializer mask tx 0x%04x rx 0x%04x (SRCTL mode 1/2)", txm, rxm);
        }
    }
    if (tx && !d->mcasp.tx_on) {
        d->mcasp.tx_on = true;
        d->mcasp.tx_i = 0;
        d->mcasp.tx_slot = 0;
        edma_event(d, 1);                       /* XBUF empty: first service, for slot 0 */
    }
    d->mcasp.rx_on = rx;
    d->mcasp.tx_on = tx;
}

static void mcasp_slot(C6xDsp *d)
{
    int s = d->mcasp.slot;
    uint32_t rtdm = d->mcasp.r[M_RTDM / 4], xtdm = d->mcasp.r[M_XTDM / 4];
    if (d->mcasp.rx_on && (rtdm & (1u << s))) {
        d->mcasp.rx_i = 0;
        d->mcasp.rx_events++;
        edma_event(d, 0);
    }
    if (d->mcasp.tx_on && (xtdm & (1u << s))) {
        /* XBUF moves to the shift register as slot s starts; the refill plays in the next slot */
        d->mcasp.tx_i = 0;
        d->mcasp.tx_slot = (s + 1) % d->mcasp.nslots;
        d->mcasp.tx_events++;
        edma_event(d, 1);
    }
    if (++d->mcasp.slot >= d->mcasp.nslots) {
        d->mcasp.slot = 0;
        d->mcasp.frames++;
    }
}

static uint32_t mcasp_read(C6xDsp *d, uint32_t o)
{
    switch (o) {
    case M_GBLCTL: case M_RGBLCTL: case M_XGBLCTL:
        return d->mcasp.gbl;
    case M_RSTAT: case M_XSTAT:
        return 0;
    }
    return o < 0x300 ? d->mcasp.r[o / 4] : 0;
}

static void mcasp_write(C6xDsp *d, uint32_t o, uint32_t v)
{
    switch (o) {
    case M_GBLCTL: mcasp_gbl(d, v); return;
    case M_RGBLCTL: mcasp_gbl(d, (d->mcasp.gbl & 0xff00) | (v & 0xff)); return;
    case M_XGBLCTL: mcasp_gbl(d, (d->mcasp.gbl & 0x00ff) | (v & 0xff00)); return;
    case M_RSTAT: case M_XSTAT: return;
    }
    if (o < 0x300) {
        d->mcasp.r[o / 4] = v;
    }
}

/* DMA port: the words of one slot, one per active serializer in order */
static uint32_t mcasp_port_read(C6xDsp *d)
{
    int ser = d->mcasp.nrx ? d->mcasp.rx_ser[d->mcasp.rx_i % d->mcasp.nrx] : 0;
    d->mcasp.rx_i++;
    return d->h.audio_in ? d->h.audio_in(d->h.opaque, d->mcasp.slot, ser) : 0;
}

static void mcasp_port_write(C6xDsp *d, uint32_t v)
{
    int ser = d->mcasp.ntx ? d->mcasp.tx_ser[d->mcasp.tx_i % d->mcasp.ntx] : 0;
    d->mcasp.tx_i++;
    if (d->h.audio_out) {
        d->h.audio_out(d->h.opaque, d->mcasp.tx_slot, ser, v);
    }
}

/* -------------------------------------------------------------- bus decode */

static uint32_t dsp_read(void *opaque, uint32_t a, int size)
{
    C6xDsp *d = opaque;
    if (a >= 0x01800000 && a < 0x01800200) {
        return intc_read(d, a & 0x1fc);
    }
    if (a >= 0x01840000 && a < 0x01850000) {
        uint32_t o = a - 0x01840000;
        if (o < 0x100) {
            return d->cache[o >> 2];
        }
        if (o >= 0x8000 && o < 0x8400) {
            return d->mar[(o - 0x8000) >> 2];
        }
        return 0;                               /* block ops: done, count 0 */
    }
    if (a >= 0x01c00000 && a < 0x01c08000) {
        uint32_t v = edma_read(d, (a - 0x01c00000) & ~3u);
        return size == 4 ? v : (v >> (8 * (a & 3))) & ((1u << (8 * size)) - 1);
    }
    if (a >= 0x01d00000 && a < 0x01d00300) {
        return mcasp_read(d, a & 0x3fc);
    }
    if (a >= 0x01d02000 && a < 0x01d03000) {
        return mcasp_port_read(d);
    }
    if (d->h.ext_read) {
        return d->h.ext_read(d->h.opaque, a, size);
    }
    dlog_once(d, "dsp: read %08x (no device)%.0u", a, 0);
    return 0;
}

static void dsp_write(void *opaque, uint32_t a, uint32_t v, int size)
{
    C6xDsp *d = opaque;
    if (a >= 0x01800000 && a < 0x01800200) {
        intc_write(d, a & 0x1fc, v);
        return;
    }
    if (a >= 0x01840000 && a < 0x01850000) {
        uint32_t o = a - 0x01840000;
        if (o < 0x100) {
            d->cache[o >> 2] = v;
        } else if (o >= 0x8000 && o < 0x8400) {
            d->mar[(o - 0x8000) >> 2] = v;
            if (d->cpu.cache) {
                c6x_dsp_cache_sim(d, true);     /* region table follows MAR */
            }
        } else if ((o == 0x5028 && (v & 1)) || o == 0x4024) {
            c674x_flush_decode(&d->cpu);        /* L1PINV / L1PIWC */
        }
        return;
    }
    if (a >= 0x01c00000 && a < 0x01c08000) {
        edma_write(d, a - 0x01c00000, v, size);
        return;
    }
    if (a >= 0x01d00000 && a < 0x01d00300) {
        mcasp_write(d, a & 0x3fc, v);
        return;
    }
    if (a >= 0x01d02000 && a < 0x01d03000) {
        mcasp_port_write(d, v);
        return;
    }
    if (d->h.ext_write) {
        d->h.ext_write(d->h.opaque, a, v, size);
        return;
    }
    dlog_once(d, "dsp: write %08x = %08x (no device)", a, v);
}

/* ------------------------------------------------------------------- public */

void c6x_dsp_init(C6xDsp *d, const C6xDspHooks *h, double cpu_hz,
                  const uint32_t (*ram)[2], uint8_t *const *host, int nram)
{
    C6xMem m = { .opaque = d, .read = dsp_read, .write = dsp_write };
    memset(d, 0, sizeof(*d));
    d->h = *h;
    d->cpu_hz = cpu_hz;
    for (int i = 0; i < nram && i < 8; i++) {
        m.ram[i].base = ram[i][0];
        m.ram[i].size = ram[i][1];
        m.ram[i].host = host[i];
    }
    m.nram = nram < 8 ? nram : 8;
    c674x_init(&d->cpu, &m);
}

static uint32_t ov_le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* Loads the allocated sections (PROGBITS copied, NOBITS zeroed), not the PT_LOAD segments: a linker may merge two
 * sections into one segment and fill the gap between them, and that fill would overwrite the bytes in between
 * (TI's linker did this with two words of a DSP command table, FrankenVerter, emulator chapter 30). */
int c6x_dsp_overlay(C6xDsp *d, const uint8_t *elf, size_t len, uint32_t (*seg)[2], int max, const char **err)
{
    const C6xMem *m = &d->cpu.mem;
    uint32_t shoff, shnum, shsz;
    int n = 0;

    if (len < 52 || memcmp(elf, "\177ELF", 4) || elf[4] != 1 || elf[5] != 1) {
        *err = "not a little-endian ELF32 file";
        return -1;
    }
    shoff = ov_le32(elf + 32);
    shsz = elf[46] | elf[47] << 8;
    shnum = elf[48] | elf[49] << 8;
    if (shsz < 40 || shoff > len || (uint64_t)shnum * shsz > len - shoff) {
        *err = "bad section header table";
        return -1;
    }
    /* check every section first, then load: all or nothing */
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t i = 0; i < shnum; i++) {
            const uint8_t *p = elf + shoff + (size_t)shsz * i;
            uint32_t type = ov_le32(p + 4), flags = ov_le32(p + 8), va = ov_le32(p + 12);
            uint32_t off = ov_le32(p + 16), sz = ov_le32(p + 20);
            int r;

            if (!(flags & 2) || (type != 1 && type != 8) || !sz) {  /* SHF_ALLOC, PROGBITS or NOBITS */
                continue;
            }
            for (r = 0; r < m->nram; r++) {
                if (va - m->ram[r].base < m->ram[r].size && sz <= m->ram[r].size - (va - m->ram[r].base)) {
                    break;
                }
            }
            if (r == m->nram || (type == 1 && (off > len || sz > len - off))) {
                *err = r == m->nram ? "a section is outside the DSP's RAM" : "a section is outside the file";
                return -1;
            }
            if (pass) {
                uint8_t *dst = m->ram[r].host + (va - m->ram[r].base);
                if (type == 1) {
                    memcpy(dst, elf + off, sz);
                } else {
                    memset(dst, 0, sz);
                }
                if (seg && n < max) {
                    seg[n][0] = va;
                    seg[n][1] = va + sz;
                }
                n++;
            }
        }
    }
    return n;
}

void c6x_dsp_reset(C6xDsp *d, uint32_t entry)
{
    memset(&d->intc, 0, sizeof(d->intc));
    d->intc.intmux[0] = 0x07060504;             /* reset values: INTn <- event n */
    d->intc.intmux[1] = 0x0b0a0908;
    d->intc.intmux[2] = 0x0f0e0d0c;
    memset(&d->edma, 0, sizeof(d->edma));
    for (int i = 0; i < 128; i++) {
        pset(d, i)[P_LINK] = 0xffff;
    }
    memset(&d->mcasp, 0, sizeof(d->mcasp));
    memset(d->cache, 0, sizeof(d->cache));
    memset(d->mar, 0, sizeof(d->mar));
    c674x_flush_decode(&d->cpu);
    c674x_reset(&d->cpu, entry);
    if (d->cpu.cache) {
        c6x_dsp_cache_sim(d, true);
    }
}

/* ------------------------------------------------------------- cache model */

void c6x_dsp_cache_sim(C6xDsp *d, bool on)
{
    C6xCacheSim *k = d->cpu.cache;
    if (!on) {
        free(k);
        d->cpu.cache = NULL;
        return;
    }
    if (!k) {
        k = d->cpu.cache = calloc(1, sizeof(*k));
    }
    for (int b = 0; b < 256; b++) {
        if (b == 0x00 || b == 0x11) {
            k->region[b] = C6X_MEM_L2;          /* L2 (local and global addresses) */
        } else if (b < 0x10) {
            k->region[b] = C6X_MEM_IO;          /* peripherals */
        } else {
            k->region[b] = (d->mar[b] & 1) ? C6X_MEM_EXT_CACHED : C6X_MEM_EXT_UNCACHED;
        }
    }
}

/* stall cycles implied by the misses since `since` (NULL: all), and a summary */
uint64_t c6x_dsp_stall_estimate(C6xDsp *d, const C6xCacheSim *since, char *buf, int len)
{
    const C6xCacheSim *k = d->cpu.cache;
    static const C6xCacheSim zero;
    uint64_t p_l2, d_l2, ext, sh_f, sh_d, total;
    if (!k) {
        if (len) {
            buf[0] = 0;
        }
        return 0;
    }
    if (!since) {
        since = &zero;
    }
#define D(f, r) (k->f[r] - since->f[r])
    p_l2 = D(fetch_miss, C6X_MEM_L2);
    d_l2 = D(rd_miss, C6X_MEM_L2);
    ext = D(fetch_miss, C6X_MEM_EXT_CACHED) + D(rd_miss, C6X_MEM_EXT_CACHED);
    /* uncached external: shared RAM (0x80) vs the rest cannot be told apart by
     * region alone; the DSP program's only uncached external memory in use is
     * the shared RAM, so charge it the shared-RAM penalty */
    sh_f = D(fetch_miss, C6X_MEM_EXT_UNCACHED);
    sh_d = D(rd_miss, C6X_MEM_EXT_UNCACHED);
#undef D
    total = p_l2 * C6X_PEN_L1P_L2 + d_l2 * C6X_PEN_L1D_L2 + ext * C6X_PEN_EXT +
            (sh_f + sh_d) * C6X_PEN_SHRAM;
    snprintf(buf, len, "L1P misses from L2 %llu, L1D read misses from L2 %llu, DDR line fills %llu, "
             "uncached shared-RAM fetches %llu and reads %llu",
             (unsigned long long)p_l2, (unsigned long long)d_l2, (unsigned long long)ext,
             (unsigned long long)sh_f, (unsigned long long)sh_d);
    return total;
}

/* ------------------------------------------------------------------ profile */

#define PROF_L2  0x11800000u
#define PROF_SH  0x80000000u
#define PROF_DDR 0xc2000000u
#define PROF_L2_N  (0x40000 / 32)
#define PROF_SH_N  (0x20000 / 32)
#define PROF_DDR_N (0x100000 / 32)

void c6x_dsp_profile(C6xDsp *d, uint32_t step)
{
    if (!d->prof.l2) {
        d->prof.l2 = calloc(PROF_L2_N, 4);
        d->prof.sh = calloc(PROF_SH_N, 4);
        d->prof.ddr = calloc(PROF_DDR_N, 4);
    }
    memset(d->prof.l2, 0, PROF_L2_N * 4);
    memset(d->prof.sh, 0, PROF_SH_N * 4);
    memset(d->prof.ddr, 0, PROF_DDR_N * 4);
    d->prof.samples = 0;
    d->prof.step = step;
    d->prof.next = d->cpu.cycle + step;
}

static void prof_sample(C6xDsp *d)
{
    uint32_t pc = d->cpu.pc;
    if (pc - PROF_L2 < 0x40000) {
        d->prof.l2[(pc - PROF_L2) / 32]++;
    } else if (pc - PROF_SH < 0x20000) {
        d->prof.sh[(pc - PROF_SH) / 32]++;
    } else if (pc - PROF_DDR < 0x100000) {
        d->prof.ddr[(pc - PROF_DDR) / 32]++;
    }
    d->prof.samples++;
}

typedef struct { uint32_t a, n; } ProfEnt;

static int prof_cmp(const void *x, const void *y)
{
    const ProfEnt *a = x, *b = y;
    return a->n < b->n ? 1 : a->n > b->n ? -1 : (a->a > b->a) - (a->a < b->a);
}

int c6x_dsp_profile_write(C6xDsp *d, FILE *f)
{
    ProfEnt *e;
    int n = 0;
    if (!d->prof.l2 || !d->prof.samples) {
        return 0;
    }
    e = malloc(sizeof(*e) * (PROF_L2_N + PROF_SH_N + PROF_DDR_N));
    for (int i = 0; i < PROF_L2_N; i++) if (d->prof.l2[i]) e[n++] = (ProfEnt){ PROF_L2 + 32 * i, d->prof.l2[i] };
    for (int i = 0; i < PROF_SH_N; i++) if (d->prof.sh[i]) e[n++] = (ProfEnt){ PROF_SH + 32 * i, d->prof.sh[i] };
    for (int i = 0; i < PROF_DDR_N; i++) if (d->prof.ddr[i]) e[n++] = (ProfEnt){ PROF_DDR + 32 * i, d->prof.ddr[i] };
    qsort(e, n, sizeof(*e), prof_cmp);
    fprintf(f, "# DSP PC profile: %llu samples, one per %u busy cycles (32-byte blocks)\n",
            (unsigned long long)d->prof.samples, d->prof.step);
    for (int i = 0; i < n; i++) {
        fprintf(f, "%08x %10llu %6.2f%%\n", e[i].a, (unsigned long long)e[i].n * d->prof.step,
                100.0 * e[i].n / d->prof.samples);
    }
    free(e);
    return n;
}

void c6x_dsp_run(C6xDsp *d, uint64_t cycles)
{
    uint64_t end = d->cpu.cycle + cycles;
    while (d->cpu.cycle < end && !d->cpu.halted) {
        uint64_t stop = end;
        bool audio = d->mcasp.rx_on || d->mcasp.tx_on;
        if (audio && d->mcasp.next_slot < (double)stop) {
            stop = (uint64_t)d->mcasp.next_slot;
            if (stop <= d->cpu.cycle) {
                stop = d->cpu.cycle + 1;
            }
        }
        if (d->prof.step) {
            /* sample busy time only: idle cycles move the sample point on */
            uint64_t idle0 = d->cpu.idle_cycles;
            if (d->prof.next < stop) {
                stop = d->prof.next > d->cpu.cycle ? d->prof.next : d->cpu.cycle + 1;
            }
            c674x_run(&d->cpu, stop - d->cpu.cycle);
            d->prof.next += d->cpu.idle_cycles - idle0;
            if (d->cpu.cycle >= d->prof.next) {
                if (!d->cpu.idle) {
                    prof_sample(d);
                }
                d->prof.next = d->cpu.cycle + d->prof.step;
            }
        } else {
            c674x_run(&d->cpu, stop - d->cpu.cycle);
        }
        if (d->cpu.bp_hit) {
            return;                 /* left set for the caller (dsprun -b) */
        }
        while (audio && d->cpu.cycle >= d->mcasp.next_slot) {
            d->mcasp.next_slot += d->mcasp.slot_cycles;
            mcasp_slot(d);
            audio = d->mcasp.rx_on || d->mcasp.tx_on;
        }
    }
}

void c6x_dsp_free(C6xDsp *d)
{
    c6x_dsp_cache_sim(d, false);
    c674x_free(&d->cpu);
    free(d->prof.l2);
    free(d->prof.sh);
    free(d->prof.ddr);
}
