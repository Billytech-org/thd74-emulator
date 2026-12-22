/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * TH-D74 IC730: I2C keypad controller ("I/O Expander: key scan and LCD
 * backlight control", service manual p.51), 7-bit address 0x44.
 *
 * The pinout (KPX0-7, KPY0-11, PWM0-2, IRQN) and the register map the
 * firmware uses are those of the Toshiba TC35894 / TI LM8330 family. The
 * radio wires a 5 x 5 key matrix to it (KBDSIZE 0x55). Registers the
 * firmware's key path touches (driver 0xC00A86E0-0xC00A8B10, result
 * dispatcher 0xC00AD1F2):
 *
 *   0x06 KBDRIS   raw interrupts: 3 event lost, 2 event, 1 key lost, 0 key
 *   0x07 KBDMIS   KBDRIS & ~KBDMSK
 *   0x08 KBDIC    write 1s to clear: bit 1 event (+lost), bit 0 key (+lost)
 *   0x09 KBDMSK   1 = masked (the firmware writes 0x03: event interrupts only)
 *   0x0B-0x0E     KBDCODE0-3, keys held now (0x7F = none)
 *   0x10 EVTCODE  event FIFO, read pops: bit 7 release, bits 6:0 key code,
 *                 0x7F when empty; draining it ends the event interrupt
 *   0x84 RSTINTCLR  bit 0 clears the power-on interrupt
 *   0x91 IRQST    bit 7 power-on, bit 6 keypad
 *
 * A key code is the matrix position the firmware's table (0xC004AF1C, 0x70
 * entries) translates into its own key number. IRQN is active low and goes to
 * GP6[7] (the firmware's logical pin 0x24, which posts 0xC04202 to task 0x16):
 * the firmware arms a falling edge there, reads IRQST, KBDMIS, then EVTCODE
 * until 0x7F (with KBDCODE0-3 after each key), and re-arms the edge. It
 * writes KBDIC only at init and after a lost event.
 *
 * Every other register is a plain byte store (backlight PWM, clocks, GPIO
 * setup). Keys are pressed from the HMP monitor:
 *
 *     qom-set /machine/ic730 tap 0x30      press; release 150 ms after the
 *                                          firmware has read the press
 *     qom-set /machine/ic730 down 0x30     press and hold
 *     qom-set /machine/ic730 up 0x30       release
 *
 * or from the QEMU window / HMP "sendkey" through the keyboard map below.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/core/irq.h"
#include "hw/i2c/i2c.h"
#include "hw/core/qdev-properties.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "ui/input.h"
#include "thd74.h"

OBJECT_DECLARE_SIMPLE_TYPE(Ic730State, THD74_IC730)

enum { KBDRIS = 0x06, KBDMIS = 0x07, KBDIC = 0x08, KBDMSK = 0x09, KBDCODE0 = 0x0B,
       EVTCODE = 0x10, RSTINTCLR = 0x84, IRQST = 0x91 };
enum { RIS_KBD = 1, RIS_KBDLOST = 2, RIS_EVT = 4, RIS_EVTLOST = 8 };

#define FIFO_LEN   15
#define HELD_MAX   4
#define NO_KEY     0x7F
#define TAP_NS     (150 * SCALE_MS)

struct Ic730State {
    I2CSlave parent_obj;
    qemu_irq irqn;
    QEMUTimer *tap_timer;
    QemuInputHandlerState *hs;
    uint8_t regs[256];
    uint8_t ptr;
    bool addr_byte, por;
    uint8_t ris;
    uint8_t fifo[FIFO_LEN], fifo_n;
    uint8_t held[HELD_MAX], held_n;
    int tap_code;
    bool asserted;
};

static uint8_t ic730_mis(Ic730State *s)
{
    return s->ris & ~s->regs[KBDMSK] & 0x0F;
}

static void ic730_update(Ic730State *s)
{
    bool on = ic730_mis(s) != 0;

    if (on != s->asserted) {
        s->asserted = on;
        thd74_debug("keys", "IC730 IRQN %s", on ? "low (asserted)" : "high");
        qemu_set_irq(s->irqn, !on);        /* active low */
    }
}

/* Key code changed state: queue the event and update the held list */
static void ic730_key(Ic730State *s, uint8_t code, bool down)
{
    int i;

    code &= 0x7F;
    for (i = 0; i < s->held_n && s->held[i] != code; i++) {
    }
    if (down == (i < s->held_n)) {
        return;                             /* already in that state */
    }
    if (down) {
        if (s->held_n == HELD_MAX) {
            s->ris |= RIS_KBDLOST;
            return;
        }
        s->held[s->held_n++] = code;
    } else {
        memmove(&s->held[i], &s->held[i + 1], --s->held_n - i);
    }
    thd74_debug("keys", "key 0x%02x %s", code, down ? "down" : "up");
    if (s->fifo_n < FIFO_LEN) {
        s->fifo[s->fifo_n++] = code | (down ? 0 : 0x80);
        s->ris |= RIS_EVT | RIS_KBD;
    } else {
        s->ris |= RIS_EVTLOST;
    }
    ic730_update(s);
}

static uint8_t ic730_read_reg(Ic730State *s, uint8_t reg)
{
    uint8_t v;

    switch (reg) {
    case KBDRIS:
        return s->ris;
    case KBDMIS:
        return ic730_mis(s);
    case KBDCODE0 ... KBDCODE0 + HELD_MAX - 1:
        v = reg - KBDCODE0;
        return v < s->held_n ? s->held[v] : NO_KEY;
    case EVTCODE:
        if (!s->fifo_n) {
            return NO_KEY;
        }
        v = s->fifo[0];
        memmove(s->fifo, s->fifo + 1, --s->fifo_n);
        if (s->tap_code == v && !timer_pending(s->tap_timer)) {
            /* the firmware has seen the tap's press: hold it TAP_NS from now */
            timer_mod(s->tap_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + TAP_NS);
        }
        if (!s->fifo_n) {
            s->ris &= ~RIS_EVT;             /* drained: the event interrupt ends */
        }
        return v;
    case IRQST:
        return (s->por ? 0x80 : 0) | (ic730_mis(s) ? 0x40 : 0);
    default:
        return s->regs[reg];
    }
}

static void ic730_write_reg(Ic730State *s, uint8_t reg, uint8_t val)
{
    s->regs[reg] = val;
    switch (reg) {
    case KBDIC:
        if (val & 1) {
            s->ris &= ~(RIS_KBD | RIS_KBDLOST);
        }
        if (val & 2) {
            s->ris &= ~(RIS_EVT | RIS_EVTLOST);
            if (s->fifo_n) {
                s->ris |= RIS_EVT;          /* events still queued */
            }
        }
        break;
    case RSTINTCLR:
        if (val & 1) {
            s->por = false;
        }
        break;
    }
    ic730_update(s);
}

static int ic730_event(I2CSlave *i2c, enum i2c_event event)
{
    Ic730State *s = THD74_IC730(i2c);

    if (event == I2C_START_SEND) {
        s->addr_byte = true;
    }
    return 0;
}

static uint8_t ic730_recv(I2CSlave *i2c)
{
    Ic730State *s = THD74_IC730(i2c);
    uint8_t reg = s->ptr, v = ic730_read_reg(s, reg);

    thd74_debug("i2c", "  ic730(0x44) read  reg 0x%02x = 0x%02x", reg, v);
    if (reg != EVTCODE) {
        s->ptr++;
    }
    ic730_update(s);
    return v;
}

static int ic730_send(I2CSlave *i2c, uint8_t data)
{
    Ic730State *s = THD74_IC730(i2c);

    if (s->addr_byte) {
        s->ptr = data;
        s->addr_byte = false;
        return 0;
    }
    thd74_debug("i2c", "  ic730(0x44) write reg 0x%02x = 0x%02x", s->ptr, data);
    ic730_write_reg(s, s->ptr++, data);
    return 0;
}

static void ic730_tap_release(void *opaque)
{
    Ic730State *s = opaque;

    timer_del(s->tap_timer);
    if (s->tap_code >= 0) {
        ic730_key(s, s->tap_code, false);
        s->tap_code = -1;
    }
}

/* QOM write-only properties "tap", "down", "up" taking a key code */
static void ic730_prop_set(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    Ic730State *s = THD74_IC730(obj);
    uint8_t code;

    if (!visit_type_uint8(v, name, &code, errp)) {
        return;
    }
    if (!strcmp(name, "up")) {
        ic730_key(s, code, false);
        return;
    }
    ic730_tap_release(s);                   /* finish an earlier tap first */
    ic730_key(s, code, true);
    if (!strcmp(name, "tap")) {
        s->tap_code = code & 0x7F;          /* released TAP_NS after it is read */
    }
}

static void ic730_prop_get(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    Ic730State *s = THD74_IC730(obj);
    uint8_t code = s->held_n ? s->held[0] : NO_KEY;

    visit_type_uint8(v, name, &code, errp);
}

/*
 * Matrix codes, identified by pressing each one on the running V1.11
 * firmware (docs/journey/07-keys-and-ptt.md, 09-naming-the-keys.md) and
 * matched to the key names of the TH-D74 instruction manual ("Key and control
 * knob operations"). The firmware turns a code into its key number through the
 * table at 0xC004AF1C: MODE 0, MENU 1, A/B 2, F 3, MONI 4, up 5, down 6,
 * left 7, right 8, ENT 9, digit n = 0x0A + n, MHz (*) 0x14, PF2 (#) 0x15.
 *
 *   0x03 1 VFO   0x13 2 MR    0x23 3 CALL     0x33 MODE    0x43 up
 *   0x02 4 MSG   0x12 5 LIST  0x22 6 BCN      0x32 MENU    0x42 down
 *   0x01 7 REV   0x11 8 TONE  0x21 9 PF1      0x31 A/B     0x41 left
 *   0x00 * MHz   0x10 0 MARK  0x20 # PF2      0x30 F       0x40 right
 *   0x04 MONI    0x14 ENT
 *
 * MONI is a side key (on the TX-RX board, S721 in the service manual) but
 * reads through the same matrix. PTT (GP0[7]) and the power key (GP0[31])
 * are GPIO inputs, see thd74.c.
 *
 * PC keyboard (QEMU window, HMP "sendkey"): digits, Return = ENT, arrows,
 * m = MENU, a = A/B, o = MODE, f = F, keypad * = MHz, F1-F6 = MHz, PF2,
 * MONI, F, right, left (the order these were first listed in).
 */
static const struct { int qcode; uint8_t code; } ic730_keymap[] = {
    { Q_KEY_CODE_0, 0x10 }, { Q_KEY_CODE_1, 0x03 }, { Q_KEY_CODE_2, 0x13 },
    { Q_KEY_CODE_3, 0x23 }, { Q_KEY_CODE_4, 0x02 }, { Q_KEY_CODE_5, 0x12 },
    { Q_KEY_CODE_6, 0x22 }, { Q_KEY_CODE_7, 0x01 }, { Q_KEY_CODE_8, 0x11 },
    { Q_KEY_CODE_9, 0x21 },
    { Q_KEY_CODE_KP_0, 0x10 }, { Q_KEY_CODE_KP_1, 0x03 }, { Q_KEY_CODE_KP_2, 0x13 },
    { Q_KEY_CODE_KP_3, 0x23 }, { Q_KEY_CODE_KP_4, 0x02 }, { Q_KEY_CODE_KP_5, 0x12 },
    { Q_KEY_CODE_KP_6, 0x22 }, { Q_KEY_CODE_KP_7, 0x01 }, { Q_KEY_CODE_KP_8, 0x11 },
    { Q_KEY_CODE_KP_9, 0x21 }, { Q_KEY_CODE_KP_MULTIPLY, 0x00 },
    { Q_KEY_CODE_RET, 0x14 }, { Q_KEY_CODE_KP_ENTER, 0x14 },
    { Q_KEY_CODE_UP, 0x43 }, { Q_KEY_CODE_DOWN, 0x42 },
    { Q_KEY_CODE_LEFT, 0x41 }, { Q_KEY_CODE_RIGHT, 0x40 },
    { Q_KEY_CODE_M, 0x32 }, { Q_KEY_CODE_A, 0x31 }, { Q_KEY_CODE_O, 0x33 },
    { Q_KEY_CODE_F, 0x30 },
    { Q_KEY_CODE_F1, 0x00 }, { Q_KEY_CODE_F2, 0x20 }, { Q_KEY_CODE_F3, 0x04 },
    { Q_KEY_CODE_F4, 0x30 }, { Q_KEY_CODE_F5, 0x40 }, { Q_KEY_CODE_F6, 0x41 },
};

static void ic730_input(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    Ic730State *s = THD74_IC730(dev);
    int qcode = qemu_input_linux_to_qcode(evt->key.key);

    for (size_t i = 0; i < ARRAY_SIZE(ic730_keymap); i++) {
        if (ic730_keymap[i].qcode == qcode) {
            if (evt->key.down) {
                ic730_tap_release(s);       /* a keyboard press ends a pending tap */
            }
            ic730_key(s, ic730_keymap[i].code, evt->key.down);
        }
    }
}

static const QemuInputHandler ic730_handler = {
    .name = "TH-D74 keypad (IC730)",
    .mask = INPUT_EVENT_MASK_KEY,
    .event = ic730_input,
};

static void ic730_reset(DeviceState *dev)
{
    Ic730State *s = THD74_IC730(dev);

    timer_del(s->tap_timer);
    memset(s->regs, 0, sizeof(s->regs));
    s->ptr = 0;
    s->addr_byte = false;
    s->por = true;
    s->ris = 0;
    s->fifo_n = s->held_n = 0;
    s->tap_code = -1;
    s->asserted = false;                    /* the GPIO model resets IRQN high */
}

static void ic730_realize(DeviceState *dev, Error **errp)
{
    Ic730State *s = THD74_IC730(dev);

    qdev_init_gpio_out_named(dev, &s->irqn, "irqn", 1);
    s->tap_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ic730_tap_release, s);
    s->hs = qemu_input_handler_register(dev, &ic730_handler);
    qemu_input_handler_activate(s->hs);
}

static void ic730_init(Object *obj)
{
    static const char *const names[] = { "tap", "down", "up" };

    for (size_t i = 0; i < ARRAY_SIZE(names); i++) {
        object_property_add(obj, names[i], "uint8", ic730_prop_get, ic730_prop_set, NULL, NULL);
    }
}

static void ic730_class_init(ObjectClass *oc, const void *data)
{
    I2CSlaveClass *isc = I2C_SLAVE_CLASS(oc);
    DeviceClass *dc = DEVICE_CLASS(oc);

    isc->event = ic730_event;
    isc->recv = ic730_recv;
    isc->send = ic730_send;
    dc->realize = ic730_realize;
    device_class_set_legacy_reset(dc, ic730_reset);
}

static const TypeInfo ic730_info = {
    .name = TYPE_THD74_IC730,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(Ic730State),
    .instance_init = ic730_init,
    .class_init = ic730_class_init,
};

static void ic730_register(void)
{
    type_register_static(&ic730_info);
}

type_init(ic730_register)
