/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * OMAP-L138 EDMA3 channel controller (SPRUH77C chapter 18), DMA channels only.
 *
 * 32 DMA channels, 128 PaRAM sets (channel n uses set n), global channel
 * registers at 0x1000 and four shadow regions at 0x2000 + 0x200 * r, masked by
 * DRAEr. A transfer request is executed immediately and synchronously through
 * the system address space (no transfer-controller timing):
 *   A-synchronized (OPT.SYNCDIM=0): one ACNT array per event;
 *   AB-synchronized (OPT.SYNCDIM=1): one BCNT x ACNT frame per event.
 * Supported: B/C indexing and BCNT reload, STATIC, linking (LINK=0xFFFF loads
 * the null set), TCINTEN/ITCINTEN completion codes into IPR, TCCHEN/ITCCHEN
 * chaining into CER, null sets (EMR + SER stay set) and dummy sets, missed
 * events (EMR). Not modelled: QDMA, FIFO addressing (SAM/DAM), queue priority,
 * the transfer controllers' registers, early completion (TCCMODE).
 *
 * Outputs: region 0 completion interrupt (CCINT0) and the error interrupt
 * (CCERRINT). Inputs: 32 synchronization events (rising edge).
 */
#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "qemu/module.h"
#include "qom/object.h"
#include "system/address-spaces.h"
#include "thd74.h"

OBJECT_DECLARE_SIMPLE_TYPE(EdmaState, OMAPL138_EDMA)

#define NSETS 128

enum { OPT, SRC, BCNT_ACNT, DST, DIDX_SIDX, BCNTRLD_LINK, DCIDX_SCIDX, CCNT };

#define OPT_SYNCDIM  (1u << 2)
#define OPT_STATIC   (1u << 3)
#define OPT_TCC(o)   (((o) >> 12) & 0x3f)
#define OPT_TCINTEN  (1u << 20)
#define OPT_ITCINTEN (1u << 21)
#define OPT_TCCHEN   (1u << 22)
#define OPT_ITCCHEN  (1u << 23)

struct EdmaState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq ccint0, errint;
    uint32_t index;
    uint32_t er, eer, cer, ser, emr, ier, ipr, ccerr;
    uint32_t pending_esr;
    uint32_t drae[4], dmaqnum[8], quepri;
    uint32_t param[NSETS][8];
    bool running;
};

static void edma_update(EdmaState *s)
{
    qemu_set_irq(s->ccint0, (s->ipr & s->ier & s->drae[0]) != 0);
    qemu_set_irq(s->errint, (s->emr | s->ccerr) != 0);
}

static int16_t lo16(uint32_t v) { return (int16_t)v; }
static int16_t hi16(uint32_t v) { return (int16_t)(v >> 16); }

static void copy_array(EdmaState *s, uint32_t src, uint32_t dst, uint32_t n)
{
    uint8_t buf[256];

    while (n) {
        uint32_t k = MIN(n, sizeof(buf));
        /* Peripheral registers need exact access widths: use the array size. */
        if (n == 2 || n == 4) {
            uint32_t v = 0;
            address_space_read(&address_space_memory, src, MEMTXATTRS_UNSPECIFIED, &v, n);
            address_space_write(&address_space_memory, dst, MEMTXATTRS_UNSPECIFIED, &v, n);
            return;
        }
        address_space_read(&address_space_memory, src, MEMTXATTRS_UNSPECIFIED, buf, k);
        address_space_write(&address_space_memory, dst, MEMTXATTRS_UNSPECIFIED, buf, k);
        src += k;
        dst += k;
        n -= k;
    }
}

static void complete_code(EdmaState *s, uint32_t opt, bool final)
{
    uint32_t bit = 1u << (OPT_TCC(opt) & 31);

    if (OPT_TCC(opt) >= 32) {
        return;
    }
    if (final ? (opt & OPT_TCINTEN) : (opt & OPT_ITCINTEN)) {
        s->ipr |= bit;
    }
    if (final ? (opt & OPT_TCCHEN) : (opt & OPT_ITCCHEN)) {
        s->cer |= bit;
    }
}

/* Service one trigger on channel ch. */
static void service(EdmaState *s, int ch)
{
    uint32_t *p = s->param[ch], bit = 1u << ch;
    uint32_t opt = p[OPT];
    uint32_t acnt = p[BCNT_ACNT] & 0xffff, bcnt = p[BCNT_ACNT] >> 16, ccnt = p[CCNT] & 0xffff;
    bool absync = opt & OPT_SYNCDIM, final;

    if (s->ser & bit) {
        s->emr |= bit;                       /* event while one is outstanding */
        thd74_debug("edma", "cc%u ch%d missed event", s->index, ch);
        return;
    }
    if (!acnt && !bcnt && !ccnt) {
        s->emr |= bit;                       /* null set: error, SER stays set */
        s->ser |= bit;
        thd74_debug("edma", "cc%u ch%d null set triggered (EMR)", s->index, ch);
        return;
    }
    if (!acnt || !bcnt || !ccnt) {
        final = true;                        /* dummy set: 0 bytes, completes */
    } else if (absync) {
        uint32_t src = p[SRC], dst = p[DST];
        for (uint32_t b = 0; b < bcnt; b++) {
            copy_array(s, src, dst, acnt);
            src += lo16(p[DIDX_SIDX]);
            dst += hi16(p[DIDX_SIDX]);
        }
        p[SRC] += lo16(p[DCIDX_SCIDX]);
        p[DST] += hi16(p[DCIDX_SCIDX]);
        final = ccnt == 1;
        if (!final) {
            p[CCNT] = (p[CCNT] & ~0xffff) | (ccnt - 1);
        }
    } else {
        copy_array(s, p[SRC], p[DST], acnt);
        if (bcnt > 1) {
            p[SRC] += lo16(p[DIDX_SIDX]);
            p[DST] += hi16(p[DIDX_SIDX]);
            p[BCNT_ACNT] = (p[BCNT_ACNT] & 0xffff) | ((bcnt - 1) << 16);
            final = false;
        } else {
            final = ccnt == 1;
            if (!final) {
                p[SRC] += lo16(p[DCIDX_SCIDX]);
                p[DST] += hi16(p[DCIDX_SCIDX]);
                p[BCNT_ACNT] = (p[BCNT_ACNT] & 0xffff) | ((p[BCNTRLD_LINK] >> 16) << 16);
                p[CCNT] = (p[CCNT] & ~0xffff) | (ccnt - 1);
            }
        }
    }
    thd74_debug("edma", "cc%u ch%d %s acnt=%u bcnt=%u ccnt=%u%s", s->index, ch,
                absync ? "AB" : "A", acnt, bcnt, ccnt, final ? " done" : "");

    if (final) {
        if (!(opt & OPT_STATIC)) {
            uint32_t link = p[BCNTRLD_LINK] & 0xffff;
            if (link == 0xffff) {
                memset(p, 0, 8 * sizeof(uint32_t));
                p[BCNTRLD_LINK] = 0xffff;
            } else if (link >= 0x4000 && link < 0x4000 + NSETS * 32 && !(link & 31)) {
                memcpy(p, s->param[(link - 0x4000) / 32], 8 * sizeof(uint32_t));
            }
        }
        complete_code(s, opt, true);
    } else {
        complete_code(s, opt, false);
    }
}

/* Run every triggered channel until nothing is left (lowest channel first). */
static void edma_run(EdmaState *s)
{
    if (s->running) {
        return;                              /* re-entered from a peripheral */
    }
    s->running = true;
    for (;;) {
        uint32_t trig = (s->er & s->eer) | s->pending_esr | s->cer;
        int ch;
        if (!trig) {
            break;
        }
        ch = ctz32(trig);
        s->er &= ~(1u << ch);
        s->pending_esr &= ~(1u << ch);
        s->cer &= ~(1u << ch);
        service(s, ch);
    }
    s->running = false;
    edma_update(s);
}

static void edma_event(void *opaque, int n, int level)
{
    EdmaState *s = opaque;

    if (level) {
        if (s->er & (1u << n)) {
            s->emr |= 1u << n;
        }
        s->er |= 1u << n;
        edma_run(s);
    }
}

/* Channel registers shared by the global view (mask ~0) and shadow regions. */
static uint64_t chan_read(EdmaState *s, hwaddr off, uint32_t m)
{
    switch (off) {
    case 0x00: return s->er & m;
    case 0x18: return s->cer & m;
    case 0x20: return s->eer & m;
    case 0x38: return s->ser & m;
    case 0x50: return s->ier & m;
    case 0x68: return s->ipr & m;
    }
    return 0;
}

static void chan_write(EdmaState *s, hwaddr off, uint32_t v, uint32_t m)
{
    v &= m;
    switch (off) {
    case 0x08: s->er &= ~v; break;                  /* ECR */
    case 0x10: s->pending_esr |= v; break;          /* ESR */
    case 0x28: s->eer &= ~v; break;                 /* EECR */
    case 0x30: s->eer |= v; break;                  /* EESR */
    case 0x40: s->ser &= ~v; break;                 /* SECR */
    case 0x58: s->ier &= ~v; break;                 /* IECR */
    case 0x60: s->ier |= v; break;                  /* IESR */
    case 0x70: s->ipr &= ~v; break;                 /* ICR */
    case 0x78:                                       /* IEVAL: re-pulse */
        if (s->ipr & s->ier & s->drae[0]) {
            qemu_set_irq(s->ccint0, 0);
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "edma%u: channel register write 0x%02" HWADDR_PRIx "\n",
                      s->index, off);
    }
}

static uint64_t edma_read(void *opaque, hwaddr off, unsigned size)
{
    EdmaState *s = opaque;
    uint32_t v = 0;

    if (off >= 0x4000 && off < 0x4000 + NSETS * 32) {
        int set = (off - 0x4000) / 32, w = ((off - 0x4000) % 32) / 4;
        v = s->param[set][w] >> ((off & 3) * 8);
        return size == 4 ? v : v & ((1u << (size * 8)) - 1);
    }
    if (off >= 0x1000 && off < 0x1100) {
        v = chan_read(s, off - 0x1000, ~0u);
    } else if (off >= 0x2000 && off < 0x2800) {
        int r = (off - 0x2000) >> 9;
        v = chan_read(s, (off - 0x2000) & 0x1ff, s->drae[r]);
    } else if (off >= 0x240 && off < 0x260) {
        v = s->dmaqnum[(off - 0x240) >> 2];
    } else if (off >= 0x340 && off < 0x360 && !(off & 4)) {
        v = s->drae[(off - 0x340) >> 3];
    } else {
        switch (off) {
        case 0x000: v = 0x40015300; break;          /* PID */
        case 0x004: v = 0x03224445; break;          /* CCCFG: 32 ch, 128 sets */
        case 0x284: v = s->quepri; break;
        case 0x300: v = s->emr; break;
        case 0x318: v = s->ccerr; break;
        case 0x640: v = 0; break;                   /* CCSTAT: idle */
        default:
            qemu_log_mask(LOG_UNIMP, "edma%u: read 0x%04" HWADDR_PRIx "\n", s->index, off);
        }
    }
    thd74_debug("edmareg", "cc%u rd 0x%04" HWADDR_PRIx " = 0x%08x", s->index, off, v);
    return v;
}

static void edma_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    EdmaState *s = opaque;

    thd74_debug("edmareg", "cc%u wr 0x%04" HWADDR_PRIx " = 0x%08" PRIx64, s->index, off, val);
    if (off >= 0x4000 && off < 0x4000 + NSETS * 32) {
        int set = (off - 0x4000) / 32, w = ((off - 0x4000) % 32) / 4, sh = (off & 3) * 8;
        uint32_t mask = (size == 4 ? ~0u : ((1u << (size * 8)) - 1)) << sh;
        s->param[set][w] = (s->param[set][w] & ~mask) | (((uint32_t)val << sh) & mask);
        return;
    }
    if (off >= 0x1000 && off < 0x1100) {
        chan_write(s, off - 0x1000, val, ~0u);
    } else if (off >= 0x2000 && off < 0x2800) {
        int r = (off - 0x2000) >> 9;
        chan_write(s, (off - 0x2000) & 0x1ff, val, s->drae[r]);
    } else if (off >= 0x240 && off < 0x260) {
        s->dmaqnum[(off - 0x240) >> 2] = val;
    } else if (off >= 0x340 && off < 0x360 && !(off & 4)) {
        s->drae[(off - 0x340) >> 3] = val;
    } else {
        switch (off) {
        case 0x284: s->quepri = val; break;
        case 0x308: s->emr &= ~val; break;          /* EMCR */
        case 0x31C: s->ccerr &= ~val; break;        /* CCERRCLR */
        case 0x320:                                  /* EEVAL */
            if (s->emr | s->ccerr) {
                qemu_set_irq(s->errint, 0);
            }
            break;
        case 0x260: case 0x310: case 0x314: case 0x620:
            break;                                   /* QDMA: ignored */
        default:
            qemu_log_mask(LOG_UNIMP, "edma%u: write 0x%04" HWADDR_PRIx " = 0x%" PRIx64 "\n",
                          s->index, off, val);
        }
    }
    edma_run(s);
}

static const MemoryRegionOps edma_ops = {
    .read = edma_read,
    .write = edma_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void edma_reset(DeviceState *dev)
{
    EdmaState *s = OMAPL138_EDMA(dev);

    s->er = s->eer = s->cer = s->ser = s->emr = s->ier = s->ipr = s->ccerr = 0;
    s->pending_esr = s->quepri = 0;
    memset(s->drae, 0, sizeof(s->drae));
    memset(s->dmaqnum, 0, sizeof(s->dmaqnum));
    memset(s->param, 0, sizeof(s->param));
    s->running = false;
    edma_update(s);
}

static void edma_init(Object *obj)
{
    EdmaState *s = OMAPL138_EDMA(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &edma_ops, s, "edma3cc", 0x8000);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->ccint0);
    sysbus_init_irq(sbd, &s->errint);
    qdev_init_gpio_in(DEVICE(obj), edma_event, 32);
}

static const Property edma_props[] = {
    DEFINE_PROP_UINT32("index", EdmaState, index, 0),
};

static void edma_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_legacy_reset(dc, edma_reset);
    device_class_set_props(dc, edma_props);
}

static const TypeInfo edma_info = {
    .name = TYPE_OMAPL138_EDMA,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(EdmaState),
    .instance_init = edma_init,
    .class_init = edma_class_init,
};

static void edma_register(void)
{
    type_register_static(&edma_info);
}

type_init(edma_register)
