/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * OMAP-L138 I2C controller (SPRUH77C chapter 21), master mode only, plus a
 * logging register-file slave for the TH-D74's I2C devices.
 *
 * Transfers complete synchronously: START either ACKs (BB set, XRDY or a
 * received byte in DRR with RRDY) or NACKs (NACK flag). When ICCNT bytes have
 * moved, STP in ICMDR ends the transfer (SCD, BB cleared), otherwise ARDY
 * tells the driver it may issue a repeated START. ICIVR returns the
 * highest-priority enabled event and clears AL/NACK/ARDY/SCD.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "hw/i2c/i2c.h"
#include "hw/core/qdev-properties.h"
#include "qemu/module.h"
#include "qom/object.h"
#include "thd74.h"

OBJECT_DECLARE_SIMPLE_TYPE(I2cState, OMAPL138_I2C)

enum { AL = 1 << 0, NACK = 1 << 1, ARDY = 1 << 2, RRDY = 1 << 3, XRDY = 1 << 4,
       SCD = 1 << 5, AAS = 1 << 9, XSMT = 1 << 10, BB = 1 << 12 };
enum { M_BC = 7, M_IRS = 1 << 5, M_RM = 1 << 7, M_TRX = 1 << 9, M_MST = 1 << 10,
       M_STP = 1 << 11, M_STT = 1 << 13 };

struct I2cState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    I2CBus *bus;
    uint32_t index;
    uint32_t oar, imr, stat, clkl, clkh, cnt, sar, mdr, emdr, psc, pfunc, pdir, pdout;
    uint8_t drr, dxr;
    bool active, reading, dxr_pending;
    uint32_t left;
};

static void i2c_update(I2cState *s)
{
    uint32_t pending = s->stat & 0x3f;

    if (s->stat & AAS) {
        pending |= 1 << 6;
    }
    qemu_set_irq(s->irq, (pending & s->imr) != 0);
}

/*
 * End of the counted transfer. ICXRDY is set whenever ICDXR has been copied to
 * the shift register, including the last byte, so a master transmitter sees
 * XRDY=1 here. The TH-D74 driver waits for it after every byte, the last one
 * included (0xC00C69B0), and panics after 5000 polls without it.
 */
static void finish(I2cState *s)
{
    uint32_t xrdy = s->reading ? 0 : XRDY;

    if (s->mdr & M_STP) {
        i2c_end_transfer(s->bus);
        s->active = false;
        s->stat = (s->stat & ~(BB | XRDY | ARDY)) | SCD | XSMT | xrdy;
        s->mdr &= ~(M_STP | M_MST);
        thd74_debug("i2c", "i2c%u STOP", s->index);
    } else {
        s->stat = (s->stat & ~XRDY) | ARDY | xrdy;
    }
}

static void send_byte(I2cState *s, uint8_t b)
{
    thd74_debug("i2c", "i2c%u  -> 0x%02x", s->index, b);
    if (i2c_send(s->bus, b)) {
        s->stat |= NACK;
    }
    if (s->left) {
        s->left--;
    }
    if (!s->left && !(s->mdr & M_RM)) {
        finish(s);
    } else {
        s->stat |= XRDY;
    }
}

static void recv_byte(I2cState *s)
{
    s->drr = i2c_recv(s->bus);
    thd74_debug("i2c", "i2c%u  <- 0x%02x", s->index, s->drr);
    if (s->left) {
        s->left--;
    }
    s->stat |= RRDY;
}

static void do_start(I2cState *s)
{
    uint8_t addr = s->sar & 0x7f;
    bool rd = !(s->mdr & M_TRX);

    s->left = s->cnt ? s->cnt : 0x10000;
    s->mdr &= ~M_STT;
    thd74_debug("i2c", "i2c%u START 0x%02x %s cnt=%u mdr=0x%04x", s->index, addr,
                rd ? "read" : "write", s->left, s->mdr);
    if (i2c_start_transfer(s->bus, addr, rd)) {
        qemu_log_mask(LOG_GUEST_ERROR, "i2c%u: NACK from 0x%02x %s pc~0x%08x\n", s->index, addr,
                      rd ? "read" : "write", thd7x_pc());
        thd74_debug("i2c", "i2c%u NACK 0x%02x", s->index, addr);
        s->stat |= NACK | BB;
        s->active = true;
        s->reading = rd;
        if (s->mdr & M_STP) {
            finish(s);
        }
        return;
    }
    s->active = true;
    s->reading = rd;
    s->stat = (s->stat & ~(ARDY | SCD | NACK)) | BB;
    if (rd) {
        s->stat &= ~XRDY;
        recv_byte(s);
    } else if (s->dxr_pending) {
        s->dxr_pending = false;
        send_byte(s, s->dxr);
    } else {
        s->stat |= XRDY;
    }
}

static uint64_t i2c_read(void *opaque, hwaddr off, unsigned size)
{
    I2cState *s = opaque;
    uint32_t v = 0;

    switch (off) {
    case 0x00: v = s->oar; break;
    case 0x04: v = s->imr; break;
    case 0x08: v = s->stat; break;
    case 0x0C: v = s->clkl; break;
    case 0x10: v = s->clkh; break;
    case 0x14: v = s->cnt; break;
    case 0x18:
        v = s->drr;
        s->stat &= ~RRDY;
        if (s->active && s->reading) {
            if (s->left) {
                recv_byte(s);
            } else {
                finish(s);
            }
        }
        break;
    case 0x1C: v = s->sar; break;
    case 0x20: v = s->dxr; break;
    case 0x24: v = s->mdr; break;
    case 0x28: {                                   /* ICIVR */
        static const uint32_t order[] = { AL, NACK, ARDY, RRDY, XRDY, SCD };
        for (int i = 0; i < 6; i++) {
            if (s->stat & s->imr & order[i]) {
                v = i + 1;
                s->stat &= ~(order[i] & (AL | NACK | ARDY | SCD));
                break;
            }
        }
        if (!v && (s->stat & AAS) && (s->imr & (1 << 6))) {
            v = 7;
        }
        break;
    }
    case 0x2C: v = s->emdr; break;
    case 0x30: v = s->psc; break;
    case 0x34: v = 0x4415; break;
    case 0x38: v = 0x0006; break;
    case 0x48: v = s->pfunc; break;
    case 0x4C: v = s->pdir; break;
    case 0x50: v = 3; break;                       /* SCL/SDA idle high */
    case 0x54: v = s->pdout; break;
    default:
        qemu_log_mask(LOG_UNIMP, "i2c%u: read 0x%02" HWADDR_PRIx "\n", s->index, off);
    }
    thd74_debug("i2creg", "i2c%u rd 0x%02" HWADDR_PRIx " = 0x%04x", s->index, off, v);
    i2c_update(s);
    return v;
}

static void i2c_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    I2cState *s = opaque;

    thd74_debug("i2creg", "i2c%u wr 0x%02" HWADDR_PRIx " = 0x%04" PRIx64, s->index, off, val);
    switch (off) {
    case 0x00: s->oar = val; break;
    case 0x04: s->imr = val & 0x7f; break;
    case 0x08: s->stat &= ~(val & (AL | NACK | ARDY | RRDY | SCD | (1 << 8) | AAS)); break;
    case 0x0C: s->clkl = val; break;
    case 0x10: s->clkh = val; break;
    case 0x14: s->cnt = val & 0xffff; break;
    case 0x1C: s->sar = val & 0x3ff; break;
    case 0x20:
        s->dxr = val;
        if (s->active && !s->reading) {
            send_byte(s, val);
        } else {
            s->dxr_pending = true;
        }
        break;
    case 0x24:
        if (!(val & M_IRS)) {                       /* module reset */
            if (s->active) {
                i2c_end_transfer(s->bus);
            }
            s->active = s->dxr_pending = false;
            s->stat = XSMT | XRDY;
            s->mdr = val;
            break;
        }
        s->mdr = val;
        if ((val & M_STT) && (val & M_MST)) {
            do_start(s);
        } else if ((val & M_STP) && s->active) {
            finish(s);
        }
        break;
    case 0x2C: s->emdr = val; break;
    case 0x30: s->psc = val; break;
    case 0x48: s->pfunc = val; break;
    case 0x4C: s->pdir = val; break;
    case 0x54: s->pdout = val; break;
    case 0x58: s->pdout |= val; break;
    case 0x5C: s->pdout &= ~val; break;
    default:
        qemu_log_mask(LOG_UNIMP, "i2c%u: write 0x%02" HWADDR_PRIx " = 0x%" PRIx64 "\n",
                      s->index, off, val);
    }
    i2c_update(s);
}

static const MemoryRegionOps i2c_ops = {
    .read = i2c_read,
    .write = i2c_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void i2c_reset(DeviceState *dev)
{
    I2cState *s = OMAPL138_I2C(dev);

    if (s->active) {
        i2c_end_transfer(s->bus);
    }
    s->oar = s->imr = s->clkl = s->clkh = s->cnt = s->sar = s->mdr = 0;
    s->emdr = 1;
    s->psc = s->pfunc = s->pdir = s->pdout = 0;
    s->stat = XSMT | XRDY;
    s->active = s->dxr_pending = false;
    i2c_update(s);
}

static void i2c_init(Object *obj)
{
    I2cState *s = OMAPL138_I2C(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &i2c_ops, s, "i2c", 0x1000);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    s->bus = i2c_init_bus(DEVICE(obj), "i2c");
}

static const Property i2c_props[] = {
    DEFINE_PROP_UINT32("index", I2cState, index, 0),
};

static void i2c_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_legacy_reset(dc, i2c_reset);
    device_class_set_props(dc, i2c_props);
}

/*
 * Register-file I2C slave: first written byte selects the register, further
 * bytes write with auto-increment, reads return from the selected register
 * with auto-increment. Every access is traced under THD74_DEBUG=i2c.
 * Initial values come from the machine ("init" property: "reg=val,...").
 */
OBJECT_DECLARE_SIMPLE_TYPE(I2cDevState, THD74_I2C_DEV)

/*
 * "width" is the register size in bytes: 1 or 2 (16-bit
 * registers sent MSB first, as the device at 0x09 uses). The register pointer
 * advances after each complete register.
 */
struct I2cDevState {
    I2CSlave parent_obj;
    char *name;
    char *init;
    uint8_t width;
    uint16_t regs[256];
    uint16_t acc;
    uint8_t ptr, byte;
    bool addr_byte;
};

static int dev_event(I2CSlave *i2c, enum i2c_event event)
{
    I2cDevState *d = THD74_I2C_DEV(i2c);

    if (event == I2C_START_SEND) {
        d->addr_byte = true;
    }
    d->byte = 0;
    return 0;
}

static uint8_t dev_recv(I2CSlave *i2c)
{
    I2cDevState *d = THD74_I2C_DEV(i2c);
    uint16_t r = d->regs[d->ptr];
    uint8_t v = d->width == 2 ? (d->byte ? r : r >> 8) : r;

    if (d->byte == 0) {
        qemu_log_mask(LOG_UNIMP, "i2c stub %s(0x%02x): read reg 0x%02x = 0x%x pc~0x%08x\n",
                      d->name, i2c->address, d->ptr, r, thd7x_pc());
        thd74_debug("i2c", "  %s(0x%02x) read  reg 0x%02x = 0x%0*x", d->name, i2c->address,
                    d->ptr, d->width * 2, r);
    }
    if (++d->byte == d->width) {
        d->byte = 0;
        d->ptr++;
    }
    return v;
}

static int dev_send(I2CSlave *i2c, uint8_t data)
{
    I2cDevState *d = THD74_I2C_DEV(i2c);

    if (d->addr_byte) {
        d->ptr = data;
        d->addr_byte = false;
        d->byte = 0;
        return 0;
    }
    d->acc = d->byte ? (d->acc << 8 | data) : data;
    if (++d->byte < d->width) {
        return 0;
    }
    d->byte = 0;
    qemu_log_mask(LOG_UNIMP, "i2c stub %s(0x%02x): write reg 0x%02x = 0x%x pc~0x%08x\n",
                  d->name, i2c->address, d->ptr, d->acc, thd7x_pc());
    thd74_debug("i2c", "  %s(0x%02x) write reg 0x%02x = 0x%0*x", d->name, i2c->address,
                d->ptr, d->width * 2, d->acc);
    d->regs[d->ptr++] = d->acc;
    return 0;
}

static void dev_realize(DeviceState *dev, Error **errp)
{
    I2cDevState *d = THD74_I2C_DEV(dev);
    const char *p = d->init;

    if (d->width != 1 && d->width != 2) {
        error_setg(errp, "thd74-i2c-dev: width must be 1 or 2");
        return;
    }
    while (p && *p) {
        char *end;
        unsigned long reg = strtoul(p, &end, 0), val;
        if (*end != '=') {
            break;
        }
        val = strtoul(end + 1, &end, 0);
        d->regs[reg & 0xff] = val;
        p = *end == ',' ? end + 1 : end;
    }
    if (!d->name) {
        d->name = g_strdup("i2cdev");
    }
}

static const Property dev_props[] = {
    DEFINE_PROP_STRING("name", I2cDevState, name),
    DEFINE_PROP_STRING("init", I2cDevState, init),
    DEFINE_PROP_UINT8("width", I2cDevState, width, 1),
};

static void dev_class_init(ObjectClass *oc, const void *data)
{
    I2CSlaveClass *isc = I2C_SLAVE_CLASS(oc);
    DeviceClass *dc = DEVICE_CLASS(oc);

    isc->event = dev_event;
    isc->recv = dev_recv;
    isc->send = dev_send;
    dc->realize = dev_realize;
    device_class_set_props(dc, dev_props);
}

static const TypeInfo i2c_types[] = {
    {
        .name = TYPE_OMAPL138_I2C,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(I2cState),
        .instance_init = i2c_init,
        .class_init = i2c_class_init,
    }, {
        .name = TYPE_THD74_I2C_DEV,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(I2cDevState),
        .class_init = dev_class_init,
    },
};

DEFINE_TYPES(i2c_types)
