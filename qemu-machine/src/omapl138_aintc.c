/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * OMAP-L138 ARM Interrupt Controller (AINTC, cp_intc), SPRUH77C chapter 12.
 *
 * 101 system interrupts, latched in SRSR (set by a rising input edge, and kept
 * set while a level input stays high), enabled by ESR, mapped to one of 32
 * channels by CMR. Channels 0-1 drive FIQ, 2-31 drive IRQ. Priority: lower
 * channel first, then lower interrupt number. HIPIR1/2 return the winning
 * index (bit 31 set when none); HIPVR1/2 return VBR + index * (4 << VSR), or
 * VNR. The TH-D74 firmware dispatches through HIPIR2 (literal at 0xC00C67A4).
 * Nesting (CR.NESTMODE): 1 = per host interrupt (HINLR1 for FIQ, HINLR2 for
 * IRQ), 2 = global (GNLR). A nest level L blocks channels >= L; reading HIPIRn
 * or HIPVRn "takes" the interrupt and records its channel as the automatic
 * level; a write to HINLRn without OVERRIDE exposes that level, a write with
 * OVERRIDE sets the written level (TI's recipe in SPRUH77C 12.3.7, which the
 * TH-D74 RTOS dispatcher follows: save, expose, lock with OVERRIDE, restore
 * the saved level on exit). Reset level 0x100 blocks nothing.
 */
#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "qemu/module.h"
#include "qom/object.h"
#include "thd74.h"

OBJECT_DECLARE_SIMPLE_TYPE(AintcState, OMAPL138_AINTC)

#define NWORDS 4

struct AintcState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq, fiq;
    uint32_t level[NWORDS];    /* current input levels */
    uint32_t status[NWORDS];   /* SRSR */
    uint32_t enable[NWORDS];   /* ESR */
    uint8_t cmr[128];          /* channel per interrupt */
    uint32_t cr, ger, gnlr, hier, vbr, vsr, vnr;
    uint32_t hinlr[2];
    int auto_lvl[2];           /* channel of the last taken interrupt, or -1 */
};

static int nest_level(AintcState *s, bool fiq)
{
    switch ((s->cr >> 2) & 3) {
    case 1: return s->hinlr[fiq ? 0 : 1] & 0x1ff;
    case 2: return s->gnlr & 0x1ff;
    }
    return 0x100;
}

static int aintc_pending(AintcState *s, bool fiq)
{
    int best = -1, best_ch = 99, lvl = nest_level(s, fiq);

    if (!(s->ger & 1) || !(s->hier & (fiq ? 1 : 2))) {
        return -1;
    }
    for (int i = 0; i < AINTC_NUM_IRQ; i++) {
        uint32_t bit = 1u << (i & 31);
        int ch = s->cmr[i];
        if (!(s->status[i >> 5] & s->enable[i >> 5] & bit)) {
            continue;
        }
        if ((fiq ? ch > 1 : ch < 2) || ch >= lvl) {
            continue;
        }
        if (ch < best_ch) {
            best_ch = ch;
            best = i;
        }
    }
    return best;
}

static void aintc_update(AintcState *s)
{
    qemu_set_irq(s->fiq, aintc_pending(s, true) >= 0);
    qemu_set_irq(s->irq, aintc_pending(s, false) >= 0);
}

static void aintc_set_irq(void *opaque, int n, int level)
{
    AintcState *s = opaque;
    uint32_t bit = 1u << (n & 31);

    if (level && !(s->level[n >> 5] & bit)) {
        s->status[n >> 5] |= bit;
        thd74_debug("aintc", "raise %d", n);
    }
    if (level) {
        s->level[n >> 5] |= bit;
    } else {
        s->level[n >> 5] &= ~bit;
    }
    aintc_update(s);
}

static void aintc_clear(AintcState *s, unsigned n)
{
    if (n < AINTC_NUM_IRQ) {
        uint32_t bit = 1u << (n & 31);
        s->status[n >> 5] &= ~bit;
        /* a level-high source re-latches immediately */
        s->status[n >> 5] |= s->level[n >> 5] & bit;
    }
}

/* Reading the prioritized index/vector "takes" the interrupt (auto nesting). */
static void take(AintcState *s, bool fiq, int i)
{
    if (i < 0) {
        return;
    }
    s->auto_lvl[fiq ? 0 : 1] = s->cmr[i];
}

static uint64_t aintc_read(void *opaque, hwaddr off, unsigned size)
{
    AintcState *s = opaque;
    int i;

    switch (off) {
    case 0x000: return 0x4E82A900;          /* REVID */
    case 0x004: return s->cr;
    case 0x010: return s->ger;
    case 0x01C: return s->gnlr;
    case 0x050: return s->vbr;
    case 0x054: return s->vsr;
    case 0x058: return s->vnr;
    case 0x080: /* GPIR */
    case 0x900: /* HIPIR1 */
    case 0x904: /* HIPIR2 */
        i = aintc_pending(s, off != 0x904);
        if (off == 0x080) {
            i = aintc_pending(s, true);
            if (i < 0) {
                i = aintc_pending(s, false);
            }
        }
        thd74_debug("aintc", "read %s = %d", off == 0x80 ? "GPIR" : off == 0x900 ? "HIPIR1" : "HIPIR2", i);
        if (off != 0x080) {
            take(s, off != 0x904, i);
        }
        return i < 0 ? 0x80000000u : (uint32_t)i;
    case 0x084: /* GPVR */
    case 0x1600: /* HIPVR1 */
    case 0x1604: /* HIPVR2 */
        i = aintc_pending(s, off != 0x1604);
        if (off != 0x084) {
            take(s, off != 0x1604, i);
        }
        return i < 0 ? s->vnr : s->vbr + i * (4u << (s->vsr & 0xff));
    case 0x1100: return s->hinlr[0] & 0x1ff;
    case 0x1104: return s->hinlr[1] & 0x1ff;
    case 0x1500: return s->hier;
    }
    if (off >= 0x200 && off < 0x210) {
        return s->status[(off - 0x200) >> 2];                     /* SRSR */
    }
    if (off >= 0x280 && off < 0x290) {
        int w = (off - 0x280) >> 2;
        return s->status[w] & s->enable[w];                       /* SECR */
    }
    if (off >= 0x300 && off < 0x310) {
        return s->enable[(off - 0x300) >> 2];                     /* ESR */
    }
    if (off >= 0x380 && off < 0x390) {
        return s->enable[(off - 0x380) >> 2];                     /* ECR */
    }
    if (off >= 0x400 && off < 0x468) {                            /* CMRn */
        uint32_t v = 0;
        memcpy(&v, &s->cmr[off - 0x400], MIN(size, 0x468 - off));
        return v;
    }
    qemu_log_mask(LOG_UNIMP, "aintc: read 0x%03" HWADDR_PRIx "\n", off);
    return 0;
}

static void aintc_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    AintcState *s = opaque;

    if (off == 0x010 || off == 0x01C || (off >= 0x028 && off <= 0x038) || off == 0x1500 ||
        (off >= 0x300 && off < 0x310) || (off >= 0x380 && off < 0x390)) {
        thd74_debug("aintcreg", "wr 0x%04" HWADDR_PRIx " = 0x%08" PRIx64, off, val);
    }
    switch (off) {
    case 0x004: s->cr = val; break;
    case 0x010: s->ger = val & 1; break;
    case 0x01C: s->gnlr = val & 0x1ff; break;              /* GNLR */
    case 0x020: if (val < AINTC_NUM_IRQ) {                         /* SISR */
            s->status[val >> 5] |= 1u << (val & 31);
        } break;
    case 0x024: aintc_clear(s, val & 0x3ff); break;                /* SICR */
    case 0x028: if (val < AINTC_NUM_IRQ) {                         /* EISR */
            s->enable[val >> 5] |= 1u << (val & 31);
        } break;
    case 0x02C: if (val < AINTC_NUM_IRQ) {                         /* EICR */
            s->enable[val >> 5] &= ~(1u << (val & 31));
        } break;
    /*
     * HIEISR / HIEICR: host interrupt index 0 = FIQ, 1 = IRQ. Other indexes
     * are ignored. The firmware's enable/disable routines (0xC00C66CE,
     * 0xC00C66EA) write the *system* interrupt number n here as well as to
     * EISR/EICR; taking only bit 0 made "disable UART0 (25)" switch off IRQ.
     */
    case 0x034: if ((val & 0x3ff) < 2) { s->hier |= 1u << (val & 1); } break;
    case 0x038: if ((val & 0x3ff) < 2) { s->hier &= ~(1u << (val & 1)); } break;
    case 0x050: s->vbr = val; break;
    case 0x054: s->vsr = val & 0xff; break;
    case 0x058: s->vnr = val; break;
    case 0x1100:                                           /* HINLR1/2 */
    case 0x1104: {
        int h = (off - 0x1100) >> 2;
        if (val & 0x80000000u || s->auto_lvl[h] < 0) {
            s->hinlr[h] = val & 0x1ff;
        } else {
            s->hinlr[h] = s->auto_lvl[h];
        }
        thd74_debug("aintc", "HINLR%d <- %u%s", h + 1, s->hinlr[h],
                    val & 0x80000000u ? " (override)" : " (auto)");
        break;
    }
    case 0x1500: s->hier = val & 3; break;
    default:
        if (off >= 0x200 && off < 0x210) {                         /* SRSR: set */
            s->status[(off - 0x200) >> 2] |= val;
        } else if (off >= 0x280 && off < 0x290) {                  /* SECR: w1c */
            int w = (off - 0x280) >> 2;
            for (int b = 0; b < 32; b++) {
                if (val & (1u << b)) {
                    aintc_clear(s, w * 32 + b);
                }
            }
        } else if (off >= 0x300 && off < 0x310) {                  /* ESR: set */
            s->enable[(off - 0x300) >> 2] |= val;
        } else if (off >= 0x380 && off < 0x390) {                  /* ECR: clear */
            s->enable[(off - 0x380) >> 2] &= ~val;
        } else if (off >= 0x400 && off < 0x468) {                  /* CMRn, byte-wise */
            uint32_t v = val;
            memcpy(&s->cmr[off - 0x400], &v, MIN(size, 0x468 - off));
        } else {
            qemu_log_mask(LOG_UNIMP, "aintc: write 0x%03" HWADDR_PRIx " = 0x%" PRIx64 "\n",
                          off, val);
        }
    }
    aintc_update(s);
}

/*
 * The firmware programs CMR (one channel byte per interrupt) with STRB, so
 * byte and halfword accesses are allowed. Other registers expect 32-bit
 * accesses and are treated as if the access were 32 bits wide.
 */
static const MemoryRegionOps aintc_ops = {
    .read = aintc_read,
    .write = aintc_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void aintc_reset(DeviceState *dev)
{
    AintcState *s = OMAPL138_AINTC(dev);

    memset(s->status, 0, sizeof(s->status));
    memset(s->enable, 0, sizeof(s->enable));
    memset(s->cmr, 0, sizeof(s->cmr));
    s->cr = s->ger = s->hier = s->vbr = s->vsr = s->vnr = 0;
    s->gnlr = s->hinlr[0] = s->hinlr[1] = 0x100;
    s->auto_lvl[0] = s->auto_lvl[1] = -1;
    for (int w = 0; w < NWORDS; w++) {
        s->status[w] = s->level[w];
    }
    aintc_update(s);
}

static void aintc_init(Object *obj)
{
    AintcState *s = OMAPL138_AINTC(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &aintc_ops, s, "aintc", 0x2000);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    sysbus_init_irq(sbd, &s->fiq);
    qdev_init_gpio_in(DEVICE(obj), aintc_set_irq, AINTC_NUM_IRQ);
}

static void aintc_class_init(ObjectClass *oc, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), aintc_reset);
}

static const TypeInfo aintc_info = {
    .name = TYPE_OMAPL138_AINTC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AintcState),
    .instance_init = aintc_init,
    .class_init = aintc_class_init,
};

static void aintc_register(void)
{
    type_register_static(&aintc_info);
}

type_init(aintc_register)
