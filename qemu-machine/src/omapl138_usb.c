/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * OMAP-L138 USB0: USB 2.0 OTG controller (Mentor MUSBMHDRC core behind TI's
 * wrapper, SPRUH77C chapter 35) in peripheral mode, with a built-in virtual
 * USB host on the other end of the cable.
 *
 * The TH-D74 runs USB0 as a device (VID 0x2166 JVC KENWOOD, PID 0x600B,
 * "TH-D74"): a CDC virtual COM port for CAT commands, plus USB audio, or mass
 * storage for the microSD card, depending on the "USB Function" menu. Its
 * stack drives the controller like TI's StarterWare usblib: the interrupt
 * handler reads INTMASKEDR, writes INTCLRR and EOIR, and moves data through
 * the endpoint FIFOs (PIO).
 *
 * Wrapper (0x000-0x3FF): REVID, CTRLR (RESET self-clears), INTSRCR/SETR/CLRR,
 * INTMSKR/SETR/CLRR, INTMASKEDR, EOIR. Interrupt source bits: EP0 = 0,
 * TX EP1-4 = 1-4, RX EP1-4 = 9-12, core INTRUSB = 16-23. One output line,
 * AINTC event 58, high while (INTSRCR & INTMSKR) != 0.
 *
 * Core (0x400-0x7FF): FADDR, POWER, INTRTX/INTRRX/INTRUSB (read-to-clear,
 * mirroring INTSRCR), their enables, INDEX, the indexed endpoint registers
 * (0x410-0x41F) and the flat ones (0x500 + 0x10 * n), FIFOs at 0x420 + 4 * n
 * (any access width moves that many bytes), DEVCTL, FIFO sizing registers
 * (stored only). Endpoints 0-4.
 *
 * Virtual host: when the firmware sets POWER.SOFTCONN, the host signals a bus
 * reset and enumerates the device at full speed: GET_DESCRIPTOR (device,
 * configuration, strings), SET_ADDRESS, SET_CONFIGURATION, then for a CDC ACM
 * function SET_LINE_CODING (115200 8N1) and SET_CONTROL_LINE_STATE (DTR, RTS).
 * After that, bytes from the "chardev" property go to the CDC bulk OUT
 * endpoint and whatever the radio sends on the bulk IN endpoint comes out of
 * the chardev: the radio's COM port. Example:
 *     -chardev pty,id=cat -global omapl138-usb.chardev=cat
 * The host polls nothing else (no audio, no notification endpoint).
 *
 * EP0 handshake (peripheral side, SPRUH77C 35.2.8.4): a SETUP or OUT packet
 * sets CSR0.RXPKTRDY; the CPU answers with SERV_RXPKTRDY (+ DATAEND when it
 * is the last); IN data is loaded into FIFO0 and sent with TXPKTRDY
 * (+ DATAEND). Each sent packet and each completed status stage raise the EP0
 * interrupt; SENDSTALL stalls the request (SENTSTALL, EP0 interrupt).
 *
 * Not modelled: host mode, CPPI 4.1 DMA (0x1000+), high speed, isochronous
 * timing, suspend/resume. Debug: THD74_DEBUG=usbreg (registers, interrupts),
 * usbhost (enumeration, descriptors), usbdata (CDC bytes).
 */
#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "chardev/char-fe.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "thd74.h"

OBJECT_DECLARE_SIMPLE_TYPE(UsbState, OMAPL138_USB)

#define NUM_EP      5
#define FIFO_SIZE   1024
#define EP0_MAXP    64
#define OUTQ_MAX    4096
#define FRAME_US    1000          /* full-speed frame: an OUT data stage waits one */

/* INTSRCR bit positions */
#define INT_TX(n)   (1u << (n))           /* n = 0 is EP0 */
#define INT_RX(n)   (1u << (8 + (n)))
#define INT_USB(b)  (1u << (16 + (b)))
#define USB_RESET   2                     /* INTRUSB bit: reset signalling */

/* POWER */
#define POWER_SOFTCONN  0x40

/* CSR0 (peripheral) */
#define CSR0_RXPKTRDY       0x01
#define CSR0_TXPKTRDY       0x02
#define CSR0_SENTSTALL      0x04
#define CSR0_DATAEND        0x08
#define CSR0_SETUPEND       0x10
#define CSR0_SENDSTALL      0x20
#define CSR0_SERV_RXPKTRDY  0x40
#define CSR0_SERV_SETUPEND  0x80
#define CSR0_FLUSHFIFO      0x100

/* TXCSR / RXCSR (peripheral) */
#define TXCSR_TXPKTRDY      0x01
#define TXCSR_FIFONOTEMPTY  0x02
#define TXCSR_FLUSHFIFO     0x08
#define TXCSR_DMAEN         0x1000
#define RXCSR_RXPKTRDY      0x01
#define RXCSR_FIFOFULL      0x02
#define RXCSR_FLUSHFIFO     0x10
#define RXCSR_DMAEN         0x2000

typedef struct {
    uint8_t buf[FIFO_SIZE];
    int len, pos;
} Fifo;

/* Pending host actions, one at a time on EP0 */
enum { ACT_NONE, ACT_RESET, ACT_STEP, ACT_EP0_INT, ACT_EP0_DONE, ACT_EP0_OUT };
enum { ST_DETACHED, ST_RESET, ST_ENUM, ST_RUN, ST_FAILED };
enum { STAGE_IDLE, STAGE_SETUP, STAGE_IN, STAGE_OUT };

struct UsbState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    CharFrontend chr;
    bool connected;
    QEMUTimer *host_timer, *bulk_timer;

    /* wrapper */
    uint32_t ctrlr, mode, autoreq, emur, srpfix, teardown, intsrc, intmsk;
    /* core */
    uint8_t faddr, power, intrusbe, index, testmode, devctl;
    uint16_t intrtxe, intrrxe;
    uint16_t txmaxp[NUM_EP], rxmaxp[NUM_EP], txcsr[NUM_EP], rxcsr[NUM_EP];
    uint8_t txtype[NUM_EP], txinterval[NUM_EP], rxtype[NUM_EP], rxinterval[NUM_EP];
    uint8_t txfifosz[NUM_EP], rxfifosz[NUM_EP];
    uint16_t txfifoadd[NUM_EP], rxfifoadd[NUM_EP];
    Fifo rx[NUM_EP];                /* host -> device: SETUP / OUT data */
    Fifo tx[NUM_EP];                /* device -> host: IN data */
    uint32_t bulk_done;             /* INTSRCR bits to raise from bulk_timer */

    /* virtual host */
    int state, step, action;
    int stage;                      /* current control transfer */
    uint8_t setup[8];
    uint8_t ctl_data[1024];         /* IN data received / OUT data to send */
    int ctl_len, ctl_pos, ctl_want;
    bool ctl_stalled;
    uint8_t dev_desc[18];
    uint8_t cfg[512];
    int cfg_len;
    uint8_t cfg_value, i_product;
    int cdc_if;                     /* CDC communication interface, -1 none */
    int in_ep, out_ep;              /* bulk endpoints bridged to the chardev */
    uint16_t out_maxp;
    GByteArray *outq;               /* chardev -> bulk OUT */
};

/* ------------------------------------------------------------------ */
/* Interrupts                                                          */

static void usb_update_irq(UsbState *s)
{
    qemu_set_irq(s->irq, (s->intsrc & s->intmsk) != 0);
}

/* The core raises a source only when it is enabled in INTRTXE/INTRRXE/INTRUSBE */
static void usb_raise(UsbState *s, uint32_t bits)
{
    uint32_t en = (s->intrtxe & 0x1F) | ((uint32_t)(s->intrrxe & 0x1E) << 8) |
                  ((uint32_t)s->intrusbe << 16);

    if (bits & ~en) {
        thd74_debug("usbreg", "interrupt 0x%08x not enabled (enables 0x%08x)", bits, en);
    }
    s->intsrc |= bits & en;
    thd74_debug("usbreg", "raise 0x%08x -> INTSRCR 0x%08x", bits & en, s->intsrc);
    usb_update_irq(s);
}

/* ------------------------------------------------------------------ */
/* Virtual host                                                        */

static void host_later(UsbState *s, int action, int64_t us)
{
    s->action = action;
    timer_mod(s->host_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + us * SCALE_US);
}

static void hexdump(const char *what, const uint8_t *p, int n)
{
    char line[3 * 64 + 1];
    for (int i = 0; i < n; i += 64) {
        int k = 0;
        for (int j = i; j < n && j < i + 64; j++) {
            k += snprintf(line + k, sizeof(line) - k, "%02x ", p[j]);
        }
        thd74_debug("usbhost", "%s +%03x: %s", what, i, line);
    }
}

/* Start a control transfer: SETUP packet into FIFO0, RXPKTRDY, EP0 interrupt */
static void host_control(UsbState *s, uint8_t rt, uint8_t rq, uint16_t val, uint16_t idx,
                         uint16_t len, const uint8_t *out)
{
    uint8_t p[8] = { rt, rq, val, val >> 8, idx, idx >> 8, len, len >> 8 };

    memcpy(s->setup, p, 8);
    s->ctl_len = 0;
    s->ctl_pos = 0;
    s->ctl_want = len;
    s->ctl_stalled = false;
    if (out && len) {
        memcpy(s->ctl_data, out, MIN(len, (int)sizeof(s->ctl_data)));
    }
    memcpy(s->rx[0].buf, p, 8);
    s->rx[0].len = 8;
    s->rx[0].pos = 0;
    s->txcsr[0] = (s->txcsr[0] & ~CSR0_SETUPEND) | CSR0_RXPKTRDY;
    s->stage = STAGE_SETUP;
    thd74_debug("usbhost", "SETUP %02x %02x %04x %04x %04x", rt, rq, val, idx, len);
    usb_raise(s, INT_TX(0));
}

static void host_parse_config(UsbState *s)
{
    int cur_class = -1, cur_if = -1, data_if = -1;
    int any_in = -1, any_out = -1;
    uint16_t any_out_maxp = 64;

    s->cdc_if = -1;
    s->in_ep = s->out_ep = -1;
    for (int i = 0; i + 2 <= s->cfg_len && s->cfg[i] >= 2; i += s->cfg[i]) {
        const uint8_t *d = s->cfg + i;
        if (d[1] == 4 && d[0] >= 9) {               /* interface */
            cur_if = d[2];
            cur_class = d[5];
            thd74_debug("usbhost", "interface %d alt %d class %02x/%02x/%02x, %d endpoints",
                        d[2], d[3], d[5], d[6], d[7], d[4]);
            if (d[5] == 0x02 && d[6] == 0x02 && s->cdc_if < 0) {
                s->cdc_if = d[2];
            }
            if (d[5] == 0x0A && data_if < 0) {
                data_if = d[2];
            }
        } else if (d[1] == 5 && d[0] >= 7) {        /* endpoint */
            uint8_t ep = d[2];
            uint16_t maxp = d[4] | d[5] << 8;
            thd74_debug("usbhost", "  endpoint 0x%02x type %d maxp %d", ep, d[3] & 3, maxp);
            if ((d[3] & 3) != 2) {
                continue;
            }
            if (cur_class == 0x0A && cur_if == data_if) {
                if (ep & 0x80) {
                    s->in_ep = ep & 0xF;
                } else {
                    s->out_ep = ep & 0xF;
                    s->out_maxp = maxp;
                }
            }
            if ((ep & 0x80) && any_in < 0) {
                any_in = ep & 0xF;
            } else if (!(ep & 0x80) && any_out < 0) {
                any_out = ep & 0xF;
                any_out_maxp = maxp;
            }
        }
    }
    if (s->in_ep < 0 || s->out_ep < 0) {
        s->in_ep = any_in;
        s->out_ep = any_out;
        s->out_maxp = any_out_maxp;
    }
    if (s->out_maxp == 0 || s->out_maxp > FIFO_SIZE) {
        s->out_maxp = 64;
    }
    thd74_debug("usbhost", "CDC control interface %d, bulk IN ep %d, bulk OUT ep %d (maxp %d)",
                s->cdc_if, s->in_ep, s->out_ep, s->out_maxp);
}

static void host_pump(UsbState *s);

/* CAT bytes for the log: printable as is, CR as \r, the rest as \xNN */
static void log_data(const char *dir, const uint8_t *p, int n)
{
    if (!thd74_debug_on("usbdata")) {
        return;
    }
    GString *g = g_string_new(NULL);
    for (int i = 0; i < n; i++) {
        if (p[i] == '\r') {
            g_string_append(g, "\\r");
        } else if (p[i] >= 0x20 && p[i] < 0x7F) {
            g_string_append_c(g, p[i]);
        } else {
            g_string_append_printf(g, "\\x%02x", p[i]);
        }
    }
    thd74_debug("usbdata", "%s %d bytes: %s", dir, n, g->str);
    g_string_free(g, true);
}

/* The enumeration script: one control transfer per step */
static void host_step(UsbState *s)
{
    static const uint8_t line_coding[7] = { 0x00, 0xC2, 0x01, 0x00, 0, 0, 8 };   /* 115200 8N1 */

    for (;;) {
        int st = s->step++;
        switch (st) {
        case 0:
            host_control(s, 0x80, 6, 0x0100, 0, 64, NULL);
            return;
        case 1:
            host_control(s, 0x00, 5, 1, 0, 0, NULL);
            return;
        case 2:
            host_control(s, 0x80, 6, 0x0100, 0, 18, NULL);
            return;
        case 3:
            host_control(s, 0x80, 6, 0x0200, 0, 9, NULL);
            return;
        case 4: {
            uint16_t total = s->cfg_len >= 4 ? (s->cfg[2] | s->cfg[3] << 8) : 9;
            host_control(s, 0x80, 6, 0x0200, 0, MIN(total, (uint16_t)sizeof(s->cfg)), NULL);
            return;
        }
        case 5:
            host_control(s, 0x80, 6, 0x0300, 0, 255, NULL);
            return;
        case 6:
            if (!s->i_product) {
                continue;
            }
            host_control(s, 0x80, 6, 0x0300 | s->i_product, 0x0409, 255, NULL);
            return;
        case 7:
            host_control(s, 0x00, 9, s->cfg_value, 0, 0, NULL);
            return;
        case 8:
            if (s->cdc_if < 0) {
                continue;
            }
            host_control(s, 0x21, 0x20, 0, s->cdc_if, 7, line_coding);
            return;
        case 9:
            if (s->cdc_if < 0) {
                continue;
            }
            host_control(s, 0x21, 0x22, 0x0003, s->cdc_if, 0, NULL);
            return;
        default:
            s->state = ST_RUN;
            s->stage = STAGE_IDLE;
            thd74_debug("usbhost", "configured: the COM port is open");
            host_pump(s);
            return;
        }
    }
}

/* A control transfer ended (status stage done, or stalled) */
static void host_control_done(UsbState *s)
{
    uint8_t rq = s->setup[1], type = s->setup[3];

    s->stage = STAGE_IDLE;
    if (s->ctl_stalled) {
        thd74_debug("usbhost", "request %02x %02x stalled", s->setup[0], rq);
    } else if (s->setup[0] & 0x80) {
        thd74_debug("usbhost", "IN %d bytes", s->ctl_len);
        hexdump("data", s->ctl_data, s->ctl_len);
        if (rq == 6 && type == 1) {
            memcpy(s->dev_desc, s->ctl_data, MIN(s->ctl_len, 18));
            if (s->ctl_len >= 18) {
                s->i_product = s->dev_desc[15];
                thd74_debug("usbhost", "device %04x:%04x, EP0 maxp %d, %d configuration(s)",
                            s->dev_desc[8] | s->dev_desc[9] << 8,
                            s->dev_desc[10] | s->dev_desc[11] << 8, s->dev_desc[7],
                            s->dev_desc[17]);
            }
        } else if (rq == 6 && type == 2) {
            s->cfg_len = MIN(s->ctl_len, (int)sizeof(s->cfg));
            memcpy(s->cfg, s->ctl_data, s->cfg_len);
            if (s->cfg_len >= 6) {
                s->cfg_value = s->cfg[5];
            }
            if (s->cfg_len > 9) {
                host_parse_config(s);
            }
        } else if (rq == 6 && type == 3 && s->setup[2] && s->ctl_len > 2) {
            char str[128];
            int n = 0;
            for (int i = 2; i + 1 < s->ctl_len && n < (int)sizeof(str) - 1; i += 2) {
                str[n++] = s->ctl_data[i] >= 0x20 && s->ctl_data[i] < 0x7F ? s->ctl_data[i] : '?';
            }
            str[n] = 0;
            thd74_debug("usbhost", "string %d: \"%s\"", s->setup[2], str);
        }
    } else {
        thd74_debug("usbhost", "request %02x %02x done", s->setup[0], rq);
    }
    if (s->state == ST_ENUM) {
        host_later(s, ACT_STEP, 1000);
    }
}

/* Send the next OUT data packet of a control transfer */
static void host_ep0_out(UsbState *s)
{
    int n = MIN(EP0_MAXP, s->ctl_want - s->ctl_pos);

    memcpy(s->rx[0].buf, s->ctl_data + s->ctl_pos, n);
    s->rx[0].len = n;
    s->rx[0].pos = 0;
    s->ctl_pos += n;
    s->txcsr[0] |= CSR0_RXPKTRDY;
    usb_raise(s, INT_TX(0));
}

static void host_timer_cb(void *opaque)
{
    UsbState *s = opaque;
    int act = s->action;

    s->action = ACT_NONE;
    switch (act) {
    case ACT_RESET:
        thd74_debug("usbhost", "bus reset");
        s->faddr = 0;
        for (int i = 0; i < NUM_EP; i++) {
            s->rx[i].len = s->rx[i].pos = s->tx[i].len = 0;
        }
        s->txcsr[0] = 0;
        s->state = ST_ENUM;
        s->step = 0;
        usb_raise(s, INT_USB(USB_RESET));
        host_later(s, ACT_STEP, 20000);
        break;
    case ACT_STEP:
        if (s->state == ST_ENUM) {
            host_step(s);
        }
        break;
    case ACT_EP0_INT:
        usb_raise(s, INT_TX(0));
        break;
    case ACT_EP0_DONE:
        usb_raise(s, INT_TX(0));
        host_control_done(s);
        break;
    case ACT_EP0_OUT:
        host_ep0_out(s);
        break;
    }
}

/* The CPU wrote CSR0 */
static void ep0_csr_write(UsbState *s, uint16_t val)
{
    uint16_t csr = s->txcsr[0];

    thd74_debug("usbreg", "CSR0 <- 0x%02x (was 0x%02x)", val, csr);
    if (val & CSR0_FLUSHFIFO) {
        s->tx[0].len = 0;
    }
    if (val & CSR0_SERV_SETUPEND) {
        csr &= ~CSR0_SETUPEND;
    }
    if (!(val & CSR0_SENTSTALL)) {
        csr &= ~CSR0_SENTSTALL;
    }
    if (val & CSR0_SENDSTALL) {
        csr = (csr & ~(CSR0_RXPKTRDY | CSR0_TXPKTRDY)) | CSR0_SENTSTALL;
        s->txcsr[0] = csr;
        s->rx[0].len = s->tx[0].len = 0;
        if (s->stage != STAGE_IDLE) {
            s->ctl_stalled = true;
            host_later(s, ACT_EP0_DONE, 50);
        }
        return;
    }
    if (val & CSR0_SERV_RXPKTRDY) {
        csr &= ~CSR0_RXPKTRDY;
        s->rx[0].len = s->rx[0].pos = 0;
        s->txcsr[0] = csr;
        if (s->stage == STAGE_SETUP) {
            if (val & CSR0_DATAEND) {
                if (!(s->setup[0] & 0x80) && s->ctl_want) {
                    s->stage = STAGE_OUT;           /* odd, but finish cleanly */
                }
                host_later(s, ACT_EP0_DONE, 50);    /* no data stage: status */
            } else if (s->setup[0] & 0x80) {
                s->stage = STAGE_IN;
            } else {
                s->stage = STAGE_OUT;
                host_later(s, ACT_EP0_OUT, FRAME_US);
            }
        } else if (s->stage == STAGE_OUT) {
            if ((val & CSR0_DATAEND) || s->ctl_pos >= s->ctl_want) {
                host_later(s, ACT_EP0_DONE, 50);
            } else {
                host_later(s, ACT_EP0_OUT, FRAME_US);
            }
        }
        if (!(val & CSR0_TXPKTRDY)) {
            return;
        }
    }
    if (val & CSR0_TXPKTRDY) {
        int n = s->tx[0].len;
        if (s->stage == STAGE_SETUP) {
            s->stage = STAGE_IN;
        }
        memcpy(s->ctl_data + s->ctl_len, s->tx[0].buf,
               MIN(n, (int)sizeof(s->ctl_data) - s->ctl_len));
        s->ctl_len = MIN(s->ctl_len + n, (int)sizeof(s->ctl_data));
        s->tx[0].len = 0;
        s->txcsr[0] = csr & ~CSR0_TXPKTRDY;
        if ((val & CSR0_DATAEND) || n < EP0_MAXP || s->ctl_len >= s->ctl_want) {
            s->ctl_len = MIN(s->ctl_len, s->ctl_want);
            host_later(s, ACT_EP0_DONE, 50);
        } else {
            host_later(s, ACT_EP0_INT, 50);
        }
        return;
    }
    if ((val & CSR0_DATAEND) && s->stage == STAGE_OUT) {
        host_later(s, ACT_EP0_DONE, 50);
    }
    s->txcsr[0] = csr;
}

/* Bulk OUT: feed chardev bytes into the OUT endpoint when it is empty */
static void host_pump(UsbState *s)
{
    int ep = s->out_ep;

    if (s->state != ST_RUN || ep <= 0 || ep >= NUM_EP || !s->outq->len ||
        (s->rxcsr[ep] & RXCSR_RXPKTRDY)) {
        return;
    }
    int n = MIN((int)s->outq->len, (int)s->out_maxp);
    memcpy(s->rx[ep].buf, s->outq->data, n);
    s->rx[ep].len = n;
    s->rx[ep].pos = 0;
    g_byte_array_remove_range(s->outq, 0, n);
    s->rxcsr[ep] |= RXCSR_RXPKTRDY | (n == s->out_maxp ? RXCSR_FIFOFULL : 0);
    log_data("PC -> radio", s->rx[ep].buf, n);
    usb_raise(s, INT_RX(ep));
    qemu_chr_fe_accept_input(&s->chr);
}

static void bulk_timer_cb(void *opaque)
{
    UsbState *s = opaque;
    uint32_t bits = s->bulk_done;

    s->bulk_done = 0;
    if (bits) {
        usb_raise(s, bits);
    }
    host_pump(s);
}

static void bulk_kick(UsbState *s)
{
    timer_mod(s->bulk_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 50 * SCALE_US);
}

static void txcsr_write(UsbState *s, int ep, uint16_t val)
{
    if (val & TXCSR_DMAEN) {
        thd74_debug("usbreg", "EP%d TXCSR DMAEN set: CPPI DMA is not modelled", ep);
    }
    if (val & TXCSR_FLUSHFIFO) {
        s->tx[ep].len = 0;
        val &= ~(TXCSR_FLUSHFIFO | TXCSR_TXPKTRDY | TXCSR_FIFONOTEMPTY);
    }
    if (val & TXCSR_TXPKTRDY) {
        int n = s->tx[ep].len;
        if (ep == s->in_ep && s->state == ST_RUN) {
            log_data("radio -> PC", s->tx[ep].buf, n);
            if (n) {
                qemu_chr_fe_write_all(&s->chr, s->tx[ep].buf, n);
            }
        } else {
            thd74_debug("usbreg", "EP%d IN packet of %d bytes (not bridged)", ep, n);
        }
        s->tx[ep].len = 0;
        val &= ~(TXCSR_TXPKTRDY | TXCSR_FIFONOTEMPTY);
        s->bulk_done |= INT_TX(ep);
        bulk_kick(s);
    }
    s->txcsr[ep] = val;
}

static void rxcsr_write(UsbState *s, int ep, uint16_t val)
{
    uint16_t old = s->rxcsr[ep];

    if (val & RXCSR_DMAEN) {
        thd74_debug("usbreg", "EP%d RXCSR DMAEN set: CPPI DMA is not modelled", ep);
    }
    if (val & RXCSR_FLUSHFIFO) {
        s->rx[ep].len = s->rx[ep].pos = 0;
        val &= ~(RXCSR_FLUSHFIFO | RXCSR_RXPKTRDY | RXCSR_FIFOFULL);
    }
    /* RXPKTRDY can only be cleared by the CPU */
    val = (val & ~(RXCSR_RXPKTRDY | RXCSR_FIFOFULL)) |
          (old & val & (RXCSR_RXPKTRDY | RXCSR_FIFOFULL));
    s->rxcsr[ep] = val;
    if ((old & RXCSR_RXPKTRDY) && !(val & RXCSR_RXPKTRDY)) {
        s->rx[ep].len = s->rx[ep].pos = 0;
        bulk_kick(s);
    }
}

/* ------------------------------------------------------------------ */
/* Registers                                                           */

static void usb_core_reset(UsbState *s)
{
    s->faddr = 0;
    s->power = 0x20;                /* HSEN */
    s->intrtxe = 0x1F;
    s->intrrxe = 0x1E;
    s->intrusbe = 0x06;
    s->index = 0;
    s->testmode = 0;
    s->devctl = 0;
    memset(s->txmaxp, 0, sizeof(s->txmaxp));
    memset(s->rxmaxp, 0, sizeof(s->rxmaxp));
    memset(s->txcsr, 0, sizeof(s->txcsr));
    memset(s->rxcsr, 0, sizeof(s->rxcsr));
    for (int i = 0; i < NUM_EP; i++) {
        s->rx[i].len = s->rx[i].pos = s->tx[i].len = 0;
    }
}

static void usb_full_reset(UsbState *s)
{
    usb_core_reset(s);
    s->ctrlr = s->mode = s->autoreq = s->emur = s->srpfix = s->teardown = 0;
    s->intsrc = s->intmsk = 0;
    s->bulk_done = 0;
    s->state = ST_DETACHED;
    s->stage = STAGE_IDLE;
    s->action = ACT_NONE;
    timer_del(s->host_timer);
    timer_del(s->bulk_timer);
    usb_update_irq(s);
}

static int fifo_ep(hwaddr off)
{
    return off >= 0x420 && off < 0x420 + 4 * NUM_EP ? (off - 0x420) / 4 : -1;
}

/* Endpoint register byte r (0-15) of endpoint ep */
static uint8_t ep_rb(UsbState *s, int ep, int r)
{
    switch (r) {
    case 0x0: return s->txmaxp[ep];
    case 0x1: return s->txmaxp[ep] >> 8;
    case 0x2: return s->txcsr[ep];
    case 0x3: return s->txcsr[ep] >> 8;
    case 0x4: return s->rxmaxp[ep];
    case 0x5: return s->rxmaxp[ep] >> 8;
    case 0x6: return s->rxcsr[ep];
    case 0x7: return s->rxcsr[ep] >> 8;
    case 0x8: return s->rx[ep].len - s->rx[ep].pos;
    case 0x9: return (s->rx[ep].len - s->rx[ep].pos) >> 8;
    case 0xA: return s->txtype[ep];
    case 0xB: return s->txinterval[ep];
    case 0xC: return s->rxtype[ep];
    case 0xD: return s->rxinterval[ep];
    case 0xF: return ep == 0 ? 0x06 : 0;    /* CONFIGDATA: SoftConE, DynFIFO */
    }
    return 0;
}

/* 16-bit endpoint register write (CSR writes act on the whole register) */
static void ep_w16(UsbState *s, int ep, int r, uint16_t v)
{
    switch (r) {
    case 0x0: s->txmaxp[ep] = v; break;
    case 0x2:
        if (ep == 0) {
            ep0_csr_write(s, v);
        } else {
            txcsr_write(s, ep, v);
        }
        break;
    case 0x4: s->rxmaxp[ep] = v; break;
    case 0x6: if (ep) { rxcsr_write(s, ep, v); } break;
    case 0xA: s->txtype[ep] = v; s->txinterval[ep] = v >> 8; break;
    case 0xC: s->rxtype[ep] = v; s->rxinterval[ep] = v >> 8; break;
    }
}

static void ep_wb(UsbState *s, int ep, int r, uint8_t v)
{
    int base = r & ~1;
    uint16_t cur = ep_rb(s, ep, base) | ep_rb(s, ep, base + 1) << 8;

    /* a byte write to a CSR: the other byte keeps its state but repeats no command */
    if (base == 0x2) {
        cur &= ~(ep == 0 ? (CSR0_TXPKTRDY | CSR0_DATAEND | CSR0_SENDSTALL |
                            CSR0_SERV_RXPKTRDY | CSR0_SERV_SETUPEND | CSR0_FLUSHFIFO)
                         : (TXCSR_TXPKTRDY | TXCSR_FLUSHFIFO));
    } else if (base == 0x6) {
        cur &= ~RXCSR_FLUSHFIFO;
    }
    cur = (r & 1) ? (uint16_t)((cur & 0x00FF) | v << 8) : (uint16_t)((cur & 0xFF00) | v);
    ep_w16(s, ep, base, cur);
}

static uint8_t core_rb(UsbState *s, hwaddr off)
{
    uint8_t v;

    switch (off) {
    case 0x400: return s->faddr;
    case 0x401: return s->power;
    case 0x402:                                   /* INTRTX, read-to-clear */
        v = s->intsrc & 0x1F;
        s->intsrc &= ~0x1Fu;
        usb_update_irq(s);
        return v;
    case 0x403: return 0;
    case 0x404:                                   /* INTRRX */
        v = (s->intsrc >> 8) & 0x1E;
        s->intsrc &= ~0x1E00u;
        usb_update_irq(s);
        return v;
    case 0x405: return 0;
    case 0x406: return s->intrtxe;
    case 0x407: return s->intrtxe >> 8;
    case 0x408: return s->intrrxe;
    case 0x409: return s->intrrxe >> 8;
    case 0x40A:                                   /* INTRUSB */
        v = s->intsrc >> 16;
        s->intsrc &= ~0xFF0000u;
        usb_update_irq(s);
        return v;
    case 0x40B: return s->intrusbe;
    case 0x40C: return (qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL)) & 0xFF;
    case 0x40D: return (qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) >> 8) & 0x07;
    case 0x40E: return s->index;
    case 0x40F: return s->testmode;
    case 0x460:                                   /* DEVCTL: B-device, VBUS valid */
        return s->connected ? 0x80 | 0x18 | (s->devctl & 1) : 0x80;
    case 0x462: return s->txfifosz[s->index % NUM_EP];
    case 0x463: return s->rxfifosz[s->index % NUM_EP];
    case 0x464: return s->txfifoadd[s->index % NUM_EP];
    case 0x465: return s->txfifoadd[s->index % NUM_EP] >> 8;
    case 0x466: return s->rxfifoadd[s->index % NUM_EP];
    case 0x467: return s->rxfifoadd[s->index % NUM_EP] >> 8;
    case 0x478: return 0x44;                      /* EPINFO: 4 TX, 4 RX endpoints */
    }
    if (off >= 0x410 && off < 0x420) {
        return ep_rb(s, s->index % NUM_EP, off - 0x410);
    }
    if (off >= 0x500 && off < 0x500 + 0x10 * NUM_EP) {
        return ep_rb(s, (off - 0x500) >> 4, off & 0xF);
    }
    return 0;
}

static void core_wb(UsbState *s, hwaddr off, uint8_t v)
{
    switch (off) {
    case 0x400: s->faddr = v & 0x7F; thd74_debug("usbreg", "FADDR = %d", v & 0x7F); return;
    case 0x401: {
        bool was = s->power & POWER_SOFTCONN;
        s->power = (v & ~0x10) | (s->power & 0x10);
        thd74_debug("usbreg", "POWER = 0x%02x", v);
        if (!was && (v & POWER_SOFTCONN) && s->connected && s->state == ST_DETACHED) {
            s->state = ST_RESET;
            host_later(s, ACT_RESET, 10000);
        } else if (was && !(v & POWER_SOFTCONN)) {
            thd74_debug("usbhost", "device disconnected (SOFTCONN off)");
            s->state = ST_DETACHED;
            s->action = ACT_NONE;
            timer_del(s->host_timer);
        }
        return;
    }
    case 0x406: s->intrtxe = (s->intrtxe & 0xFF00) | v; return;
    case 0x407: s->intrtxe = (s->intrtxe & 0x00FF) | v << 8; return;
    case 0x408: s->intrrxe = (s->intrrxe & 0xFF00) | v; return;
    case 0x409: s->intrrxe = (s->intrrxe & 0x00FF) | v << 8; return;
    case 0x40B: s->intrusbe = v; return;
    case 0x40E: s->index = v & 0xF; return;
    case 0x40F: s->testmode = v; return;
    case 0x460: s->devctl = v; return;
    case 0x462: s->txfifosz[s->index % NUM_EP] = v; return;
    case 0x463: s->rxfifosz[s->index % NUM_EP] = v; return;
    case 0x464: s->txfifoadd[s->index % NUM_EP] = (s->txfifoadd[s->index % NUM_EP] & 0xFF00) | v; return;
    case 0x465: s->txfifoadd[s->index % NUM_EP] = (s->txfifoadd[s->index % NUM_EP] & 0xFF) | v << 8; return;
    case 0x466: s->rxfifoadd[s->index % NUM_EP] = (s->rxfifoadd[s->index % NUM_EP] & 0xFF00) | v; return;
    case 0x467: s->rxfifoadd[s->index % NUM_EP] = (s->rxfifoadd[s->index % NUM_EP] & 0xFF) | v << 8; return;
    }
    if (off >= 0x410 && off < 0x420) {
        ep_wb(s, s->index % NUM_EP, off - 0x410, v);
    } else if (off >= 0x500 && off < 0x500 + 0x10 * NUM_EP) {
        ep_wb(s, (off - 0x500) >> 4, off & 0xF, v);
    }
}

/* EP register block address -> (ep, reg) for 16-bit accesses, or -1 */
static int ep_reg(UsbState *s, hwaddr off, int *ep)
{
    if (off >= 0x410 && off < 0x420) {
        *ep = s->index % NUM_EP;
        return off - 0x410;
    }
    if (off >= 0x500 && off < 0x500 + 0x10 * NUM_EP) {
        *ep = (off - 0x500) >> 4;
        return off & 0xF;
    }
    return -1;
}

static uint64_t usb_read(void *opaque, hwaddr off, unsigned size)
{
    UsbState *s = opaque;
    uint64_t v = 0;
    int ep = fifo_ep(off);

    if (ep >= 0) {
        Fifo *f = &s->rx[ep];
        for (unsigned i = 0; i < size; i++) {
            uint8_t b = f->pos < f->len ? f->buf[f->pos++] : 0;
            v |= (uint64_t)b << (8 * i);
        }
        return v;
    }
    if (off < 0x400) {
        switch (off) {
        case 0x00: v = 0x4EA10800; break;          /* REVID */
        case 0x04: v = s->ctrlr; break;
        case 0x08: v = 0; break;                   /* STATR: DRVVBUS low */
        case 0x0C: v = s->emur; break;
        case 0x10: v = s->mode; break;
        case 0x14: v = s->autoreq; break;
        case 0x18: v = s->srpfix; break;
        case 0x1C: v = s->teardown; break;
        case 0x20: v = s->intsrc; break;
        case 0x2C: v = s->intmsk; break;
        case 0x38: v = s->intsrc & s->intmsk; break;
        default:
            thd74_debug("usbreg", "wrapper read 0x%03x not modelled", (unsigned)off);
        }
        thd74_debug("usbreg", "rd 0x%03x = 0x%08x", (unsigned)off, (unsigned)v);
        return v;
    }
    if (off >= 0x800) {
        thd74_debug("usbreg", "read 0x%04x (CPPI DMA / other) not modelled", (unsigned)off);
        return 0;
    }
    for (unsigned i = 0; i < size; i++) {
        v |= (uint64_t)core_rb(s, off + i) << (8 * i);
    }
    thd74_debug("usbreg", "rd 0x%03x/%u = 0x%0*x", (unsigned)off, size, size * 2, (unsigned)v);
    return v;
}

static void usb_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    UsbState *s = opaque;
    int ep = fifo_ep(off), r;

    if (ep >= 0) {
        Fifo *f = &s->tx[ep];
        for (unsigned i = 0; i < size && f->len < FIFO_SIZE; i++) {
            f->buf[f->len++] = val >> (8 * i);
        }
        if (ep) {
            s->txcsr[ep] |= TXCSR_FIFONOTEMPTY;
        }
        return;
    }
    if (off < 0x400) {
        thd74_debug("usbreg", "wr 0x%03x = 0x%08x", (unsigned)off, (unsigned)val);
        switch (off) {
        case 0x04:
            if (val & 1) {
                usb_full_reset(s);                 /* RESET self-clears at once */
            }
            s->ctrlr = val & ~1u;
            break;
        case 0x0C: s->emur = val; break;
        case 0x10: s->mode = val; break;
        case 0x14: s->autoreq = val; break;
        case 0x18: s->srpfix = val; break;
        case 0x1C: s->teardown = val; break;
        case 0x24: s->intsrc |= val; break;
        case 0x28: s->intsrc &= ~val; break;
        case 0x30: s->intmsk |= val; break;
        case 0x34: s->intmsk &= ~val; break;
        case 0x3C: break;                          /* EOIR */
        default:
            thd74_debug("usbreg", "wrapper write 0x%03x not modelled", (unsigned)off);
        }
        usb_update_irq(s);
        return;
    }
    if (off >= 0x800) {
        thd74_debug("usbreg", "write 0x%04x = 0x%x (CPPI DMA / other) not modelled",
                    (unsigned)off, (unsigned)val);
        return;
    }
    thd74_debug("usbreg", "wr 0x%03x/%u = 0x%0*x", (unsigned)off, size, size * 2, (unsigned)val);
    r = ep_reg(s, off, &ep);
    if (r >= 0 && !(r & 1) && size >= 2) {
        /* whole 16-bit endpoint registers, so CSR commands see the full value */
        ep_w16(s, ep, r, val);
        if (size == 4) {
            ep_w16(s, ep, r + 2, val >> 16);
        }
        return;
    }
    for (unsigned i = 0; i < size; i++) {
        core_wb(s, off + i, val >> (8 * i));
    }
}

static const MemoryRegionOps usb_ops = {
    .read = usb_read,
    .write = usb_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/* ------------------------------------------------------------------ */
/* Chardev (the PC side of the COM port)                               */

static int usb_can_receive(void *opaque)
{
    UsbState *s = opaque;

    return s->state == ST_RUN ? OUTQ_MAX - (int)s->outq->len : 0;
}

static void usb_receive(void *opaque, const uint8_t *buf, int size)
{
    UsbState *s = opaque;

    g_byte_array_append(s->outq, buf, size);
    host_pump(s);
}

static void usb_reset(DeviceState *dev)
{
    UsbState *s = OMAPL138_USB(dev);

    usb_full_reset(s);
    g_byte_array_set_size(s->outq, 0);
}

static void usb_realize(DeviceState *dev, Error **errp)
{
    UsbState *s = OMAPL138_USB(dev);

    memory_region_init_io(&s->iomem, OBJECT(s), &usb_ops, s, "omapl138-usb0", 0x10000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
    s->host_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, host_timer_cb, s);
    s->bulk_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, bulk_timer_cb, s);
    s->outq = g_byte_array_new();
    qemu_chr_fe_set_handlers(&s->chr, usb_can_receive, usb_receive, NULL, NULL, s, NULL, true);
}

static const Property usb_props[] = {
    DEFINE_PROP_CHR("chardev", UsbState, chr),
    DEFINE_PROP_BOOL("connected", UsbState, connected, true),
};

static void usb_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = usb_realize;
    device_class_set_legacy_reset(dc, usb_reset);
    device_class_set_props(dc, usb_props);
}

static const TypeInfo usb_info = {
    .name = TYPE_OMAPL138_USB,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(UsbState),
    .class_init = usb_class_init,
};

static void usb_register(void)
{
    type_register_static(&usb_info);
}

type_init(usb_register)
