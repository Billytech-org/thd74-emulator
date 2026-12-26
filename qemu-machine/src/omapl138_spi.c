/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * OMAP-L138 SPI master (SPRUH77C chapter 30, "SPI"), synchronous model.
 *
 * Writing TXDATA (SPIDAT0, or the low half of SPIDAT1) shifts one word out
 * at once: the word is logged, the reply from the selected chip select is put
 * in SPIBUF, RXINTFLG is set, and TX is immediately empty again. With
 * SPIINT0.DMAREQEN the controller pulses its RX DMA request after each received
 * word and its TX DMA request whenever the transmit buffer becomes empty
 * (output lines 0 = RX event, 1 = TX event, wired to EDMA3 events).
 *
 * The chip select named by "adc-cs" (default -1, none) is an ADS7961 16-channel
 * 8-bit ADC (TI SBAS481): 16-bit frames, DI15:12 select the mode (0 keep,
 * 1 manual, 2 auto-1, 3 auto-2, 4 GPIO program, 8 auto-1 program, 9 auto-2
 * program), DI11 enables the settings in DI10:0 (DI10 resets the auto channel
 * counter, DI10:7 is the manual channel).  Every frame converts one channel and
 * the result appears on SDO one frame later as channel[15:12] data[11:4].  Input
 * levels come from the "adc" property: 16 comma-separated hex bytes, CH0 first;
 * "ch0".."ch15" change one input while the machine runs (qom-set).
 * Other chip selects read back as the "idle" property (default 0x0000).
 * Transfers are logged under THD74_DEBUG=spi.
 */
#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qom/object.h"
#include "thd74.h"

OBJECT_DECLARE_SIMPLE_TYPE(SpiState, OMAPL138_SPI)

#define GCR1_ENABLE   (1u << 24)
#define INT0_DMAREQEN (1u << 16)
#define FLG_RXINT     (1u << 8)
#define FLG_TXINT     (1u << 9)
#define BUF_RXEMPTY   (1u << 31)
#define BUF_RXOVR     (1u << 30)

struct SpiState {
    SysBusDevice parent_obj;
    bool rx_hold;           /* property "rx-hold" (TH-D75 machine): keep a second word, no overrun */
    uint32_t rxq;           /* TH-D75: second received word (shift register), 0 = none */
    MemoryRegion iomem;
    qemu_irq irq, dmareq[2];
    uint32_t index, idle;
    uint32_t gcr0, gcr1, int0, lvl, flg, pc[6], dat1, buf, emu, delay, def, fmt[4];
    uint64_t words;
    int32_t adc_cs;
    char *adc_prop;
    uint8_t adc_val[16];
    uint8_t adc_mode, adc_manual, adc_next, adc_last;
    bool adc_mask_next;
    uint16_t adc_mask, adc_out;
};

/* ADS7961: handle one frame, return what SDO shifted out during it. */
static uint16_t ads7961_frame(SpiState *s, uint16_t di)
{
    uint16_t out = s->adc_out;
    unsigned mode = di >> 12, ch;

    if (s->adc_mask_next) {                     /* second frame of auto-1 program */
        s->adc_mask = di ? di : 0xffff;
        s->adc_mask_next = false;
        mode = 0;
    }
    switch (mode) {
    case 1:
        s->adc_mode = 1;
        if (di & 0x800) {
            s->adc_manual = (di >> 7) & 0xf;
        }
        break;
    case 2:
    case 3:
        if (s->adc_mode != mode || ((di & 0x800) && (di & 0x400))) {
            s->adc_next = 0;
        }
        s->adc_mode = mode;
        break;
    case 8:
        s->adc_mask_next = true;
        break;
    case 9:
        s->adc_last = (di >> 6) & 0xf;
        break;
    default:                                    /* 0 keep, 4 GPIO, others ignored */
        break;
    }

    if (s->adc_mode == 1) {
        ch = s->adc_manual;
    } else {
        ch = s->adc_next;
        if (s->adc_mode == 3) {                 /* auto-2: CH0 .. last, then wrap */
            s->adc_next = ch >= s->adc_last ? 0 : ch + 1;
        } else {                                /* auto-1: next channel in the mask */
            for (int i = 1; i <= 16; i++) {
                if (s->adc_mask & (1u << ((ch + i) & 0xf))) {
                    s->adc_next = (ch + i) & 0xf;
                    break;
                }
            }
        }
    }
    s->adc_out = ch << 12 | s->adc_val[ch] << 4;
    return out;
}

static void spi_update(SpiState *s)
{
    uint32_t pend = s->flg & s->int0 & 0x35f;   /* error bits, RX, TX */

    if (s->int0 & INT0_DMAREQEN) {
        pend &= ~(FLG_RXINT | FLG_TXINT);       /* serviced by DMA instead */
    }
    qemu_set_irq(s->irq, pend != 0);
}

static void spi_transfer(SpiState *s, uint16_t tx)
{
    int cs = -1;
    uint32_t csnr = (s->dat1 >> 16) & 0xff;

    for (int i = 0; i < 8; i++) {
        if (!(csnr & (1u << i))) {
            cs = i;                             /* CSNR bit = 0 selects */
            break;
        }
    }
    if (!(s->gcr1 & GCR1_ENABLE)) {
        /* TH-D75 SPI1 init writes SPIDAT1 (CS/format defaults) before SPIEN: nothing is shifted */
        if (s->index == 1) {
            qemu_log_mask(LOG_GUEST_ERROR, "spi1: write while disabled (ignored) pc~0x%08x\n",
                          thd7x_pc());
            return;
        }
        /* SPI0: the D74 model shifts anyway (ADC scans rely on it); not logged */
    }
    uint16_t rx = s->idle;

    s->words++;
    if (cs >= 0 && cs == s->adc_cs) {
        rx = ads7961_frame(s, tx);
    }
    if (s->index == 1) {        /* SPI1: new on the TH-D75, slave unknown: log every word */
        qemu_log_mask(LOG_UNIMP, "spi1: cs%d fmt%u tx 0x%04x rx 0x%04x%s pc~0x%08x\n", cs,
                      (s->dat1 >> 24) & 3, tx, rx, (s->dat1 & (1u << 28)) ? " cshold" : "",
                      thd7x_pc());
    }
    thd74_debug("spi", "spi%u cs%d fmt%u tx 0x%04x rx 0x%04x%s", s->index, cs,
                (s->dat1 >> 24) & 3, tx, rx,
                (s->dat1 & (1u << 28)) ? " (cshold)" : "");
    if (s->rx_hold && !(s->buf & BUF_RXEMPTY) && !(s->int0 & INT0_DMAREQEN) && !s->rxq) {
        /*
         * TH-D75 SPI1 driver (0xC00DA344) writes word 2 as soon as TXINT says
         * the TX buffer is free, then reads RX twice: the real SPI keeps word 2
         * in the shift register until BUF is read. Hold it instead of overrun.
         */
        s->rxq = 0x10000u | rx;
        s->flg |= FLG_TXINT;
        spi_update(s);
        return;
    }
    if (!(s->buf & BUF_RXEMPTY)) {
        s->buf |= BUF_RXOVR;
        s->flg |= 1u << 6;                      /* OVRNINTFLG */
    }
    s->buf = (s->buf & BUF_RXOVR) | rx;
    s->flg |= FLG_RXINT | FLG_TXINT;
    spi_update(s);
    if (s->int0 & INT0_DMAREQEN) {
        qemu_irq_pulse(s->dmareq[0]);
        qemu_irq_pulse(s->dmareq[1]);
    }
}

static uint64_t spi_read(void *opaque, hwaddr off, unsigned size)
{
    SpiState *s = opaque;
    uint32_t v = 0;
    hwaddr reg = off & ~3;

    switch (reg) {
    case 0x00: v = s->gcr0; break;
    case 0x04: v = s->gcr1; break;
    case 0x08: v = s->int0; break;
    case 0x0C: v = s->lvl; break;
    case 0x10: v = s->flg; break;
    case 0x14: case 0x18: case 0x1C: case 0x20: case 0x24: case 0x28:
        v = s->pc[(reg - 0x14) >> 2];
        break;
    case 0x38: v = s->dat1 & 0xffff; break;
    case 0x3C: v = s->dat1; break;
    case 0x40:
        v = s->buf | (s->flg & FLG_TXINT ? 0 : (1u << 29));
        if ((off & 3) < 2) {                     /* reading RXDATA consumes it */
            s->buf = BUF_RXEMPTY;
            s->flg &= ~(FLG_RXINT | (1u << 6));
            if (s->rxq) {                        /* shift register -> BUF */
                s->buf = s->rxq & 0xffff;
                s->rxq = 0;
                s->flg |= FLG_RXINT;
            }
            spi_update(s);
        }
        break;
    case 0x44: v = s->buf & 0xffff; break;        /* SPIEMU: peek */
    case 0x48: v = s->delay; break;
    case 0x4C: v = s->def; break;
    case 0x50: case 0x54: case 0x58: case 0x5C: v = s->fmt[(reg - 0x50) >> 2]; break;
    case 0x60: case 0x64: {                       /* INTVEC0/1 */
        uint32_t pend = s->flg & s->int0;
        v = pend & FLG_RXINT ? 0x12 << 1 : pend & FLG_TXINT ? 0x14 << 1 : 0;
        break;
    }
    default:
        qemu_log_mask(LOG_UNIMP, "spi%u: read 0x%02" HWADDR_PRIx "\n", s->index, off);
    }
    v >>= (off & 3) * 8;
    if (size < 4) {
        v &= (1u << (size * 8)) - 1;
    }
    thd74_debug("spireg", "spi%u rd 0x%02" HWADDR_PRIx " = 0x%08x", s->index, off, v);
    return v;
}

static void merge(uint32_t *r, hwaddr off, uint64_t val, unsigned size)
{
    uint32_t sh = (off & 3) * 8;
    uint32_t mask = (size == 4 ? ~0u : ((1u << (size * 8)) - 1)) << sh;

    *r = (*r & ~mask) | (((uint32_t)val << sh) & mask);
}

static void spi_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    SpiState *s = opaque;
    hwaddr reg = off & ~3;
    uint32_t old;

    thd74_debug("spireg", "spi%u wr 0x%02" HWADDR_PRIx " = 0x%08" PRIx64 " (%u)",
                s->index, off, val, size);
    switch (reg) {
    case 0x00:
        merge(&s->gcr0, off, val, size);
        if (!(s->gcr0 & 1)) {                     /* module in reset */
            s->gcr1 = s->int0 = s->lvl = 0;
            s->flg = FLG_TXINT;
            s->buf = BUF_RXEMPTY;
            s->rxq = 0;
        }
        break;
    case 0x04: merge(&s->gcr1, off, val, size); break;
    case 0x08:
        old = s->int0;
        merge(&s->int0, off, val, size);
        if (!(old & INT0_DMAREQEN) && (s->int0 & INT0_DMAREQEN) && (s->flg & FLG_TXINT)) {
            qemu_irq_pulse(s->dmareq[1]);         /* TX buffer already empty */
        }
        break;
    case 0x0C: merge(&s->lvl, off, val, size); break;
    case 0x10:                                    /* w1c, RX/TX flags read-only */
        s->flg &= ~(((uint32_t)val << ((off & 3) * 8)) & 0x5f);
        break;
    case 0x14: case 0x18: case 0x1C: case 0x20: case 0x24: case 0x28:
        merge(&s->pc[(reg - 0x14) >> 2], off, val, size);
        break;
    case 0x38:
        if ((off & 3) < 2) {
            spi_transfer(s, val);
        }
        break;
    case 0x3C:
        merge(&s->dat1, off, val, size);
        if ((off & 3) < 2) {                      /* TXDATA written: shift out */
            spi_transfer(s, s->dat1);
        }
        break;
    case 0x44: break;
    case 0x48: merge(&s->delay, off, val, size); break;
    case 0x4C: merge(&s->def, off, val, size); break;
    case 0x50: case 0x54: case 0x58: case 0x5C:
        merge(&s->fmt[(reg - 0x50) >> 2], off, val, size);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "spi%u: write 0x%02" HWADDR_PRIx " = 0x%" PRIx64 "\n",
                      s->index, off, val);
    }
    spi_update(s);
}

static const MemoryRegionOps spi_ops = {
    .read = spi_read,
    .write = spi_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void spi_reset(DeviceState *dev)
{
    SpiState *s = OMAPL138_SPI(dev);

    s->gcr0 = s->gcr1 = s->int0 = s->lvl = s->dat1 = s->emu = s->delay = s->def = 0;
    memset(s->pc, 0, sizeof(s->pc));
    memset(s->fmt, 0, sizeof(s->fmt));
    s->flg = FLG_TXINT;
    s->buf = BUF_RXEMPTY;
    s->rxq = 0;
    s->adc_mode = 2;                            /* ADS79xx power-up: auto-1, all channels */
    s->adc_manual = s->adc_next = s->adc_out = 0;
    s->adc_last = 15;
    s->adc_mask = 0xffff;
    s->adc_mask_next = false;
    spi_update(s);
}

static void spi_realize(DeviceState *dev, Error **errp)
{
    SpiState *s = OMAPL138_SPI(dev);
    const char *p = s->adc_prop;

    for (int i = 0; i < 16 && p && *p; i++) {
        char *end;
        unsigned long v = strtoul(p, &end, 16);

        if (end == p || v > 0xff) {
            error_setg(errp, "spi%u: bad adc value list \"%s\"", s->index, s->adc_prop);
            return;
        }
        s->adc_val[i] = v;
        p = *end == ',' ? end + 1 : end;
    }
}

/* "ch0".."ch15": ADS7961 input levels, changeable while running (qom-set) */
static void adc_prop_get(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    SpiState *s = OMAPL138_SPI(obj);

    visit_type_uint8(v, name, &s->adc_val[atoi(name + 2) & 15], errp);
}

static void adc_prop_set(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    SpiState *s = OMAPL138_SPI(obj);
    uint8_t val;

    if (visit_type_uint8(v, name, &val, errp)) {
        thd74_debug("spi", "spi%u ADC %s = 0x%02x", s->index, name, val);
        s->adc_val[atoi(name + 2) & 15] = val;
    }
}

static void spi_init(Object *obj)
{
    SpiState *s = OMAPL138_SPI(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &spi_ops, s, "spi", 0x1000);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), s->dmareq, "dma-req", 2);
    for (int i = 0; i < 16; i++) {
        g_autofree char *name = g_strdup_printf("ch%d", i);

        object_property_add(obj, name, "uint8", adc_prop_get, adc_prop_set, NULL, NULL);
    }
}

static const Property spi_props[] = {
    DEFINE_PROP_UINT32("index", SpiState, index, 0),
    DEFINE_PROP_UINT32("idle", SpiState, idle, 0),
    DEFINE_PROP_BOOL("rx-hold", SpiState, rx_hold, false),
    DEFINE_PROP_INT32("adc-cs", SpiState, adc_cs, -1),
    DEFINE_PROP_STRING("adc", SpiState, adc_prop),
};

static void spi_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_legacy_reset(dc, spi_reset);
    dc->realize = spi_realize;
    device_class_set_props(dc, spi_props);
}

static const TypeInfo spi_info = {
    .name = TYPE_OMAPL138_SPI,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SpiState),
    .instance_init = spi_init,
    .class_init = spi_class_init,
};

static void spi_register(void)
{
    type_register_static(&spi_info);
}

type_init(spi_register)
