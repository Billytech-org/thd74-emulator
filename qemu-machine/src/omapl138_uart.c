/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * OMAP-L138 UART (SPRUH77C chapter 32): 16550-like with 4-byte register
 * stride, separate DLL/DLH at 0x20/0x24, REVID, PWREMU_MGMT and MDR.
 *
 * Transmission is instantaneous: a THR write goes straight to the chardev and
 * the transmitter is empty again. In FIFO mode the UART raises its DMA events
 * (output 0 = URXEVT, output 1 = UTXEVT):
 *   UTXEVT when the transmit FIFO becomes empty, and when the transmitter is
 *          taken out of reset (PWREMU_MGMT.UTRST 0 -> 1);
 *   URXEVT when the receive FIFO reaches its trigger level (FCR.RXFIFTL), or
 *          on a receive time-out (modelled as 4 character times, 115200 8N1).
 * Interrupts (IIR priority): line status, receive data / time-out, THR empty.
 * Modem status, loopback and baud-rate timing are not modelled.
 *
 * "boot-preset" (default on): the TH-D74 application never initialises the
 * UARTs (no register writes at all); the flash boot program, which this machine
 * replaces with a high-level boot, must leave them running. Reset therefore
 * leaves the UART as the app expects it: transmitter and receiver out of reset
 * (PWREMU_MGMT = 0x6001), FIFOs on with DMAMODE1 (FCR = 0x09), 8N1.
 */
#include "qemu/osdep.h"
#include "chardev/char-fe.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/sysbus.h"
#include "qemu/fifo8.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "thd74.h"

OBJECT_DECLARE_SIMPLE_TYPE(UartState, OMAPL138_UART)

#define LSR_DR   0x01
#define LSR_OE   0x02
#define LSR_THRE 0x20
#define LSR_TEMT 0x40
#define PWR_URRST (1u << 13)
#define PWR_UTRST (1u << 14)

struct UartState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    CharFrontend chr;
    qemu_irq irq, dmaevt[2];
    QEMUTimer *rx_timeout;
    Fifo8 rx;
    uint32_t index;
    uint8_t ier, fcr, lcr, mcr, lsr, scr, dll, dlh, mdr;
    uint32_t pwremu;
    bool thre_pending, timeout_pending, boot_preset;
    uint64_t tx_bytes, rx_bytes;
};

static bool fifo_mode(UartState *s)
{
    return s->fcr & 1;
}

static unsigned rx_trigger(UartState *s)
{
    static const unsigned t[] = { 1, 4, 8, 14 };
    return fifo_mode(s) ? t[s->fcr >> 6] : 1;
}

static void uart_update(UartState *s)
{
    bool rda = !fifo8_is_empty(&s->rx) &&
               (fifo8_num_used(&s->rx) >= rx_trigger(s) || s->timeout_pending);
    bool line = (s->ier & 4) && (s->lsr & 0x1e);
    bool level = line || ((s->ier & 1) && rda) || ((s->ier & 2) && s->thre_pending);

    qemu_set_irq(s->irq, level);
}

static uint8_t iir(UartState *s)
{
    uint8_t fe = fifo_mode(s) ? 0xc0 : 0;

    if ((s->ier & 4) && (s->lsr & 0x1e)) {
        return fe | 0x06;
    }
    if ((s->ier & 1) && !fifo8_is_empty(&s->rx)) {
        if (fifo8_num_used(&s->rx) >= rx_trigger(s)) {
            return fe | 0x04;
        }
        if (s->timeout_pending) {
            return fe | 0x0c;
        }
    }
    if ((s->ier & 2) && s->thre_pending) {
        return fe | 0x02;
    }
    return fe | 0x01;
}

static void tx_empty(UartState *s)
{
    s->lsr |= LSR_THRE | LSR_TEMT;
    s->thre_pending = true;
    uart_update(s);
    if (fifo_mode(s) && (s->pwremu & PWR_UTRST)) {
        qemu_irq_pulse(s->dmaevt[1]);
    }
}

static void rx_check(UartState *s)
{
    if (fifo8_is_empty(&s->rx)) {
        timer_del(s->rx_timeout);
        return;
    }
    if (fifo8_num_used(&s->rx) >= rx_trigger(s)) {
        if (fifo_mode(s)) {
            qemu_irq_pulse(s->dmaevt[0]);
        }
    } else {
        /* four character times at 115200 8N1 */
        timer_mod(s->rx_timeout, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 4 * 87 * SCALE_US);
    }
}

static void rx_timeout_cb(void *opaque)
{
    UartState *s = opaque;

    if (!fifo8_is_empty(&s->rx)) {
        s->timeout_pending = true;
        uart_update(s);
        if (fifo_mode(s)) {
            qemu_irq_pulse(s->dmaevt[0]);
        }
    }
}

static uint64_t uart_read(void *opaque, hwaddr off, unsigned size)
{
    UartState *s = opaque;
    uint32_t v = 0;

    switch (off) {
    case 0x00:
        if (!fifo8_is_empty(&s->rx)) {
            v = fifo8_pop(&s->rx);
            s->timeout_pending = false;
            qemu_chr_fe_accept_input(&s->chr);
        }
        if (fifo8_is_empty(&s->rx)) {
            s->lsr &= ~LSR_DR;
        }
        rx_check(s);
        break;
    case 0x04: v = s->ier; break;
    case 0x08:
        v = iir(s);
        if ((v & 0x0f) == 0x02) {
            s->thre_pending = false;           /* reading IIR clears THRE source */
        }
        break;
    case 0x0C: v = s->lcr; break;
    case 0x10: v = s->mcr; break;
    case 0x14:
        v = s->lsr | (fifo8_is_empty(&s->rx) ? 0 : LSR_DR);
        s->lsr &= ~0x1e;                       /* error bits clear on read */
        break;
    case 0x18: v = 0xb0; break;                /* MSR: CTS, DSR, DCD */
    case 0x1C: v = s->scr; break;
    case 0x20: v = s->dll; break;
    case 0x24: v = s->dlh; break;
    case 0x28: v = 0x11020002; break;          /* REVID1 */
    case 0x2C: v = 0; break;
    case 0x30: v = s->pwremu; break;
    case 0x34: v = s->mdr; break;
    default:
        qemu_log_mask(LOG_UNIMP, "uart%u: read 0x%02" HWADDR_PRIx "\n", s->index, off);
    }
    if (off != 0x14) {
        thd74_debug("uartreg", "uart%u rd 0x%02" HWADDR_PRIx " = 0x%02x", s->index, off, v);
    }
    uart_update(s);
    return v;
}

static void uart_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    UartState *s = opaque;
    uint8_t b = val;
    uint32_t old;

    if (off) {
        thd74_debug("uartreg", "uart%u wr 0x%02" HWADDR_PRIx " = 0x%02" PRIx64, s->index, off, val);
    }
    switch (off) {
    case 0x00:
        if (!(s->pwremu & PWR_UTRST)) {
            break;                              /* transmitter in reset */
        }
        s->tx_bytes++;
        thd74_debug("uart", "uart%u tx 0x%02x '%c'", s->index, b, b >= 32 && b < 127 ? b : '.');
        s->thre_pending = false;
        qemu_chr_fe_write_all(&s->chr, &b, 1);
        tx_empty(s);
        return;
    case 0x04: s->ier = val & 0x0f; break;
    case 0x08:
        s->fcr = val & 0xc9;
        if (val & 2) {
            fifo8_reset(&s->rx);
            s->lsr &= ~LSR_DR;
            s->timeout_pending = false;
        }
        if (val & 4) {
            s->lsr |= LSR_THRE | LSR_TEMT;
        }
        break;
    case 0x0C: s->lcr = val; break;
    case 0x10: s->mcr = val; break;
    case 0x1C: s->scr = val; break;
    case 0x20: s->dll = val; break;
    case 0x24: s->dlh = val; break;
    case 0x30:
        old = s->pwremu;
        s->pwremu = val & 0x6001;
        thd74_debug("uart", "uart%u PWREMU_MGMT 0x%04x FCR 0x%02x", s->index, s->pwremu, s->fcr);
        if (!(s->pwremu & PWR_URRST)) {
            fifo8_reset(&s->rx);
        }
        if (!(old & PWR_UTRST) && (s->pwremu & PWR_UTRST)) {
            tx_empty(s);                        /* UTXEVT on leaving reset */
        }
        break;
    case 0x34: s->mdr = val & 1; break;
    default:
        qemu_log_mask(LOG_UNIMP, "uart%u: write 0x%02" HWADDR_PRIx " = 0x%" PRIx64 "\n",
                      s->index, off, val);
    }
    uart_update(s);
}

static const MemoryRegionOps uart_ops = {
    .read = uart_read,
    .write = uart_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static int uart_can_receive(void *opaque)
{
    UartState *s = opaque;

    if (!(s->pwremu & PWR_URRST)) {
        return 0;
    }
    return fifo8_num_free(&s->rx);
}

static void uart_receive(void *opaque, const uint8_t *buf, int size)
{
    UartState *s = opaque;

    for (int i = 0; i < size; i++) {
        if (fifo8_is_full(&s->rx)) {
            s->lsr |= LSR_OE;
            break;
        }
        fifo8_push(&s->rx, buf[i]);
        s->rx_bytes++;
        thd74_debug("uart", "uart%u rx 0x%02x", s->index, buf[i]);
    }
    s->lsr |= LSR_DR;
    rx_check(s);
    uart_update(s);
}

static void uart_reset(DeviceState *dev)
{
    UartState *s = OMAPL138_UART(dev);

    fifo8_reset(&s->rx);
    timer_del(s->rx_timeout);
    s->ier = s->fcr = s->lcr = s->mcr = s->scr = s->dll = s->dlh = s->mdr = 0;
    s->lsr = LSR_THRE | LSR_TEMT;
    s->pwremu = 0;
    s->thre_pending = s->timeout_pending = false;
    if (s->boot_preset) {
        s->fcr = 0x09;
        s->lcr = 0x03;
        s->pwremu = 0x6001;
    }
    uart_update(s);
}

static void uart_realize(DeviceState *dev, Error **errp)
{
    UartState *s = OMAPL138_UART(dev);

    fifo8_create(&s->rx, 16);
    s->rx_timeout = timer_new_ns(QEMU_CLOCK_VIRTUAL, rx_timeout_cb, s);
    qemu_chr_fe_set_handlers(&s->chr, uart_can_receive, uart_receive, NULL, NULL, s, NULL, true);
}

static void uart_init(Object *obj)
{
    UartState *s = OMAPL138_UART(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &uart_ops, s, "uart", 0x1000);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), s->dmaevt, "dma-evt", 2);
}

static const Property uart_props[] = {
    DEFINE_PROP_UINT32("index", UartState, index, 0),
    DEFINE_PROP_CHR("chardev", UartState, chr),
    DEFINE_PROP_BOOL("boot-preset", UartState, boot_preset, true),
};

static void uart_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = uart_realize;
    device_class_set_legacy_reset(dc, uart_reset);
    device_class_set_props(dc, uart_props);
}

static const TypeInfo uart_info = {
    .name = TYPE_OMAPL138_UART,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(UartState),
    .instance_init = uart_init,
    .class_init = uart_class_init,
};

static void uart_register(void)
{
    type_register_static(&uart_info);
}

type_init(uart_register)
