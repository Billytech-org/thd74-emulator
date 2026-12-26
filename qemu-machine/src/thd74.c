/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Kenwood TH-D74 research machine: TI OMAP-L138 (ARM926EJ-S side only).
 *
 * Boot is high-level: the reset handler copies flash 0x200000..0x6FFFFF to DDR
 * 0xC0000000 (the V1.11 header's load record: src 0x60200000, dst 0xC0000000,
 * 0x500000) and starts the CPU at 0xC0000000, which is what the EX-4409 boot
 * program does. The boot program and FldmLoader (flash 0..0x3FFFF) are not
 * needed and not present.
 *
 * Flash: -drive if=pflash,format=raw,file=FLASH (32 MiB, built by
 * tools/build_flash.py). It is a writable AMD-command-set NOR, so the
 * firmware's own settings store (sectors 5-10) persists in that file.
 *
 * Devices: AINTC, Timer64P0-3, UART0-2 (with EDMA events), EDMA3 CC0/CC1, SPI0/1, I2C0/1 with
 * the IC730 keypad controller at 0x44 (thd74_ic730.c), GPIO,
 * the LCD on EMIFA CS4 (command 0x64000000, data 0x65000000, 240x180
 * RGB565), PLLC0/1 (RSCTRL software reset per SPRUH77C 8.3.4), PSC0/1, SYSCFG0/1
 * and EMIFA/DDR controller register files. Everything else in the peripheral
 * space is an unimplemented-device catch-all (see -d unimp).
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/atomic.h"
#include "qemu/timer.h"
#include "chardev/char.h"
#include "hw/core/boards.h"
#include "hw/core/cpu.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/arm/machines-qom.h"
#include "hw/block/flash.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/i2c/i2c.h"
#include "hw/sd/sd.h"
#include "hw/misc/unimp.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/memory.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "target/arm/cpu-qom.h"
#include "ui/console.h"
#include "thd74.h"

/*
 * Which radio this machine is (-M thd74 or -M thd75). The two share the SoC, the
 * memory map and nearly every board detail; the differences are in thd7x_models.
 */
typedef struct Thd7xModel {
    const char *name;           /* "TH-D74", "TH-D75" */
    const char *fw_header;      /* firmware header string at flash 0x200080 */
    bool sd_det;                /* GP8[10] SD_DET follows -drive if=sd (TH-D75) */
    bool spi_rx_hold;           /* SPI keeps a second received word (TH-D75 SPI1 driver) */
    const char *i2c_stubs;      /* default logging I2C0 stubs ("addr[:width],...") */
    bool enc_half;              /* tuning knob: a detent is half a quadrature cycle (TH-D75) */
} Thd7xModel;

static const Thd7xModel thd7x_models[] = {
    { "TH-D74", "EX-4409 Firmware", false, false, NULL, false },
    /*
     * TH-D75: 0x6B (E1 finding) written/read at 0xC00D7A7E/0xC00D7AA4/0xC00D7ACC in
     * register pairs (0x00-0x0F, 0x20/0x21, 0x31-0x3B). A NACK there ends in a
     * software reset loop. Identity unproven; the register pattern is consistent
     * with a 16-bit-register USB-C charger IC. Stubbed by default.
     */
    { "TH-D75", "EX-5210 Firmware", true, true, "0x6b", true },
};
static const Thd7xModel *thd7x_model = &thd7x_models[0];

bool thd74_debug_on(const char *cat)
{
    static const char *spec;
    static bool init;

    if (!init) {
        spec = getenv("THD74_DEBUG");
        init = true;
    }
    if (!spec) {
        return false;
    }
    return strstr(spec, "all") || strstr(spec, cat);
}

/* "12.345 " (guest clock, seconds) when THD74_DEBUG contains "time", else "" */
const char *thd74_debug_time(void)
{
    static char buf[24];

    if (!thd74_debug_on("time")) {
        return "";
    }
    snprintf(buf, sizeof(buf), "%9.3f ", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9);
    return buf;
}

/* ------------------------------------------------------------------ */
/* Register files with a few documented behaviours                     */

OBJECT_DECLARE_SIMPLE_TYPE(RegsState, THD74_REGS)

struct RegsState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    char *name;
    uint32_t size, kind;
    uint32_t *r;
    bool rsctrl_unlocked;
    DeviceState *dsp;           /* psc0: DSP stand-in told about MDCTL15.LRST */
};

static uint64_t regs_read(void *opaque, hwaddr off, unsigned size)
{
    RegsState *s = opaque;
    uint32_t v = s->r[off >> 2];

    switch (s->kind) {
    case REGS_PLLC0:
    case REGS_PLLC1:
        if (off == 0x000) {
            v = 0x44813C00;
        } else if (off == 0x13C) {
            v = 0;                              /* PLLSTAT: GOSTAT idle */
        } else if (off == 0x0E8 && s->kind == REGS_PLLC0) {
            v = (v & 0x10000) | (s->rsctrl_unlocked ? 0xC : 0x3);
        }
        break;
    case REGS_PSC:
        if (off == 0x000) {
            v = 0x44825A00;
        } else if (off == 0x128) {
            v = 0;                              /* PTSTAT: no transition */
        } else if (off >= 0x200 && off < 0x208) {
            v = 0x00000301;                     /* PDSTAT: on */
        } else if (off >= 0x800 && off < 0x880) {
            uint32_t next = s->r[(0xA00 + off - 0x800) >> 2] & 7;
            v = next | (next == 3 ? 0x1F00 : 0x0300);   /* MDSTAT follows MDCTL */
        }
        break;
    case REGS_SYSCFG0:
        if (off == 0x000) {
            v = 0x4E840102;                     /* REVID */
        } else if (off == 0x018) {
            v = 0x1B7D102F;                     /* DEVIDR0: OMAP-L138 */
        } else if (off == 0x184) {
            /*
             * CFGCHIP2: USB0PHYCLKGD (bit 17) once the USB0 PHY is powered
             * (USB0PHYPWDN bit 10 and USB0OTGPWRDN bit 9 clear) with its PLL
             * on (USB0PHY_PLLON bit 6). The firmware's USB start waits for it.
             */
            if (!(v & 0x600) && (v & 0x40)) {
                v |= 1u << 17;
            }
        }
        break;
    }
    thd74_debug("regs", "%s rd 0x%03" HWADDR_PRIx " = 0x%08x", s->name, off, v);
    return v;
}

static void regs_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    RegsState *s = opaque;

    thd74_debug("regs", "%s wr 0x%03" HWADDR_PRIx " = 0x%08" PRIx64, s->name, off, val);
    if (s->kind == REGS_PLLC0 && off == 0x0E8) {
        if (s->rsctrl_unlocked) {
            s->rsctrl_unlocked = false;          /* any write after unlock relocks */
            if (!(val & 0x10000)) {
                error_report("thd74: firmware requested a software reset (PLLC0 RSCTRL.SWRST=0)");
                qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
            }
        } else {
            s->rsctrl_unlocked = (val & 0xffff) == 0x5A69;
        }
        return;
    }
    s->r[off >> 2] = val;
    if (s->kind == REGS_PSC && s->dsp && off == 0xA3C) {
        /* MDCTL15 = DSP module: LRST (bit 8) = 1 and NEXT = enable runs the core */
        thd74_dsp_set_reset(s->dsp, (val & 0x100) && (val & 7) == 3);
    }
}

static const MemoryRegionOps regs_ops = {
    .read = regs_read,
    .write = regs_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void regs_realize(DeviceState *dev, Error **errp)
{
    RegsState *s = THD74_REGS(dev);

    s->r = g_new0(uint32_t, s->size / 4);
    memory_region_init_io(&s->iomem, OBJECT(dev), &regs_ops, s, s->name ? s->name : "regs", s->size);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
}

static void regs_reset(DeviceState *dev)
{
    RegsState *s = THD74_REGS(dev);

    memset(s->r, 0, s->size);
    s->rsctrl_unlocked = false;
    if (s->kind == REGS_PLLC0) {
        s->r[0xE8 >> 2] = 0x10003;               /* RSCTRL: SWRST=1, KEY=3 */
    }
}

static const Property regs_props[] = {
    DEFINE_PROP_STRING("name", RegsState, name),
    DEFINE_PROP_UINT32("size", RegsState, size, 0x1000),
    DEFINE_PROP_UINT32("kind", RegsState, kind, REGS_PLAIN),
};

static void regs_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = regs_realize;
    device_class_set_legacy_reset(dc, regs_reset);
    device_class_set_props(dc, regs_props);
}

/* ------------------------------------------------------------------ */
/* GPIO: 9 banks in 5 bank-pair register sets (SPRUH77C chapter 20)    */

OBJECT_DECLARE_SIMPLE_TYPE(GpioState, OMAPL138_GPIO)

struct GpioState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq bank_irq[9];
    uint32_t binten, dir[5], out[5], in[5], ris[5], fal[5], stat[5];
    bool speaker;
    QEMUTimer *enc_timer;           /* tuning encoder: plays queued detents on ENC1/ENC2 */
    int32_t enc_pending;            /* detents still to play, + = clockwise */
    int enc_phase, enc_dir;
};

/*
 * The speaker path (service manual 2.1.7, schematic page 51): AFBS = GP7[14] (ball U1)
 * switches on the AF amplifier's regulator IC882, SPMI = GP0[0] (ball E4) drives the SP
 * MUTE switches Q881/Q883. The firmware raises AFBS and lowers SPMI when it opens a
 * received signal (with DSQ on, only after the code matches: chapter 21). The DSP's
 * speaker samples (audio-out channel 0, AXR1 slot 0) are what the codec gets, before this
 * gate; thd74-dsp.audio-out-gate=on applies it to the recording.
 */
int thd74_speaker_on;

static void gpio_speaker(GpioState *s)
{
    bool afbs = s->out[3] >> 30 & 1, spmi = s->out[0] & 1;
    bool on = afbs && !spmi;

    if (on != s->speaker) {
        s->speaker = on;
        qatomic_set(&thd74_speaker_on, on);
        thd74_debug("speaker", "speaker %s (AFBS %d, SPMI %d)", on ? "on" : "off", afbs, spmi);
    }
}

/* Bank b interrupt (AINTC 42 + b) = BINTEN[b] and any INTSTAT bit of that bank */
static void gpio_update(GpioState *s)
{
    for (int b = 0; b < 9; b++) {
        uint32_t half = s->stat[b / 2] & (b & 1 ? 0xffff0000u : 0x0000ffffu);

        qemu_set_irq(s->bank_irq[b], (s->binten >> b & 1) && half);
    }
}

/* New input levels for bank pair p: latch the enabled edges on input pins */
static void gpio_set_inputs(GpioState *s, int p, uint32_t val)
{
    uint32_t old = s->in[p], inp = s->dir[p];
    uint32_t rise = ~old & val & s->ris[p] & inp, fall = old & ~val & s->fal[p] & inp;

    s->in[p] = val;
    if (rise | fall) {
        thd74_debug("gpio", "pair %d in 0x%08x -> 0x%08x, edge 0x%08x", p, old, val, rise | fall);
        s->stat[p] |= rise | fall;
        gpio_update(s);
    }
}

/* Input line n = bank * 16 + bit, driven by a board device (IC730 IRQN) */
static void gpio_pin_set(void *opaque, int n, int level)
{
    GpioState *s = opaque;
    int p = n / 32;
    uint32_t bit = 1u << (n % 32);

    gpio_set_inputs(s, p, level ? s->in[p] | bit : s->in[p] & ~bit);
}

/*
 * The tuning encoder (ENC control, the inner knob on top; service manual p.51/53: CN707
 * ENC1 = GP6[10] ball W15, ENC2 = GP6[11] ball U17). The TH-D74 firmware enables only the
 * rising edge of ENC2 and reads the direction from the pins. One detent is one full quadrature
 * cycle (TH-D75: half of one, see enc_half()); clockwise (frequency up) lets ENC2 lead: 00 -> 01 -> 11 -> 10 -> 00 as (ENC1, ENC2),
 * counter-clockwise ENC1 leads. qom-set /machine/gpio encoder N queues N detents (negative =
 * counter-clockwise); each phase lasts ENC_PHASE_NS of virtual time.
 */
#define ENC1_PIN (6 * 16 + 10)
#define ENC2_PIN (6 * 16 + 11)
#define ENC_PHASE_NS (5 * 1000 * 1000)
#define ENC_MAX_PENDING 64

/*
 * TH-D75: its firmware takes both edges of ENC2 (the GPIO handler swaps rising and
 * falling after each one), so a detent is half a cycle: 00 -> 01 -> 11 is one, 11 -> 10
 * -> 00 the next. Checked against the UP/DOWN keys: +1, +3, -1 and +2-1 detents give
 * the same LCD as the same taps (one 5 kHz step each on a fresh V1.03 image).
 */
static bool enc_half(void)
{
    return thd7x_model->enc_half;
}

static void gpio_enc_tick(void *opaque)
{
    static const uint8_t cw[4][2] = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    GpioState *s = opaque;

    if (s->enc_phase == 0 || (enc_half() && s->enc_phase == 2)) {
        if (!s->enc_pending) {
            return;
        }
        s->enc_dir = s->enc_pending > 0 ? 1 : -1;
        s->enc_pending -= s->enc_dir;
    }
    /* counter-clockwise: the same states with ENC1 and ENC2 swapped */
    gpio_pin_set(s, s->enc_dir > 0 ? ENC1_PIN : ENC2_PIN, cw[s->enc_phase][0]);
    gpio_pin_set(s, s->enc_dir > 0 ? ENC2_PIN : ENC1_PIN, cw[s->enc_phase][1]);
    s->enc_phase = (s->enc_phase + 1) % 4;
    timer_mod(s->enc_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ENC_PHASE_NS);
}

static void gpio_enc_get(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    GpioState *s = OMAPL138_GPIO(obj);
    int32_t val = s->enc_pending;

    visit_type_int32(v, name, &val, errp);
}

static void gpio_enc_set(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    GpioState *s = OMAPL138_GPIO(obj);
    int32_t val;

    if (!visit_type_int32(v, name, &val, errp)) {
        return;
    }
    s->enc_pending = MAX(-ENC_MAX_PENDING, MIN(ENC_MAX_PENDING, s->enc_pending + val));
    if (!timer_pending(s->enc_timer) && (s->enc_phase == 0 || (enc_half() && s->enc_phase == 2))) {
        gpio_enc_tick(s);
    }
}

static uint64_t gpio_read(void *opaque, hwaddr off, unsigned size)
{
    GpioState *s = opaque;
    int p = (off - 0x10) / 0x28, r = (off - 0x10) % 0x28;
    uint32_t v = 0;

    if (off == 0x00) {
        return 0x44830105;
    }
    if (off == 0x08) {
        return s->binten;
    }
    if (off >= 0x10 && p < 5) {
        switch (r) {
        case 0x00: v = s->dir[p]; break;
        case 0x04: case 0x08: case 0x0C: v = s->out[p]; break;
        case 0x10: v = (s->out[p] & ~s->dir[p]) | (s->in[p] & s->dir[p]); break;
        case 0x14: case 0x18: v = s->ris[p]; break;
        case 0x1C: case 0x20: v = s->fal[p]; break;
        case 0x24: v = s->stat[p]; break;
        }
    }
    thd74_debug("gpio", "rd 0x%03" HWADDR_PRIx " = 0x%08x", off, v);
    return v;
}

static void gpio_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    GpioState *s = opaque;
    int p = (off - 0x10) / 0x28, r = (off - 0x10) % 0x28;

    thd74_debug("gpio", "wr 0x%03" HWADDR_PRIx " = 0x%08" PRIx64, off, val);
    if (off == 0x08) {
        s->binten = val;
        gpio_update(s);
        return;
    }
    if (off < 0x10 || p >= 5) {
        return;
    }
    switch (r) {
    case 0x00: s->dir[p] = val; break;
    case 0x04: s->out[p] = val; break;
    case 0x08: s->out[p] |= val; break;
    case 0x0C: s->out[p] &= ~val; break;
    case 0x14: s->ris[p] |= val; break;
    case 0x18: s->ris[p] &= ~val; break;
    case 0x1C: s->fal[p] |= val; break;
    case 0x20: s->fal[p] &= ~val; break;
    case 0x24: s->stat[p] &= ~val; break;
    }
    gpio_update(s);
    gpio_speaker(s);
}

static const MemoryRegionOps gpio_ops = {
    .read = gpio_read,
    .write = gpio_write,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void gpio_reset(DeviceState *dev)
{
    GpioState *s = OMAPL138_GPIO(dev);
    const char *in = getenv("THD74_GPIO_IN");   /* "pair:value,..." input levels */

    s->binten = 0;
    s->speaker = false;
    s->enc_pending = s->enc_phase = 0;
    timer_del(s->enc_timer);
    qatomic_set(&thd74_speaker_on, 0);
    for (int p = 0; p < 5; p++) {
        s->dir[p] = 0xffffffff;
        s->out[p] = s->ris[p] = s->fal[p] = s->stat[p] = 0;
        s->in[p] = 0;
    }
    /*
     * GPIO1[11] (bank pair 0, bit 27) high: the firmware reads it as pin #13 at
     * 0xC0062694 and continues the normal power-on boot only when it is 1; with
     * 0 it parks in a loop (power-off/charge state). Override with
     * THD74_GPIO_IN, which replaces whole bank-pair input words.
     *
     * GPIO1[15] (bank pair 0, bit 31) high: logical port 0x10 of the power
     * manager (read at 0xC0061608, mapped through the table at 0xC00624BC).
     * Low makes the boot orchestrator stop before its last start step
     * (0x01000101 to task 16), and the radio stays on the logo.
     */
    /*
     * GP0[7] high: PTT released (active low; the firmware's logical pin 6).
     * Press it with qom-set /machine/gpio in0 0x8800a000.
     *
     * GP0[13] / GP0[15] high: the PLL lock-detect inputs (LDA/LDB, service
     * manual 2.1.5.4: low = unlocked), the firmware's logical pins 7 and 8
     * (edge messages 0xC08002 / 0xC08102 to task 15). The stand-in PLLs are
     * always locked. Task 15 reads pin 7 before it keys the transmitter
     * (0xC00C3A7E) and waits for a rising edge if it reads 0.
     */
    s->in[0] = 1u << 7 | 1u << 13 | 1u << 15 | 1u << 27 | 1u << 31;
    /* GP6[7] high: IC730 IRQN idle (pulled up, active low) */
    s->in[3] = 1u << 7;
    /*
     * TH-D75: GP8[10] = SD_DET (service manual MAIN UNIT 1/5: ball F2, MMCSD1_DAT[6]/
     * LCD_MCLK pin-muxed as GPIO; firmware logical pin 63). High = card present: only
     * then does the firmware power the slot and probe MMC/SD1. It follows -drive if=sd;
     * override with THD74_GPIO_IN="4:0".
     */
    if (thd7x_model->sd_det && drive_get(IF_SD, 0, 0)) {
        s->in[4] |= 1u << 10;
    }
    while (in && *in) {
        char *end;
        unsigned long p = strtoul(in, &end, 0);
        if (*end != ':' || p >= 5) {
            break;
        }
        s->in[p] = strtoul(end + 1, &end, 0);
        in = *end == ',' ? end + 1 : end;
    }
}

/*
 * Input words "in0".."in4" (one per bank pair, GPIO0/1 .. GPIO8) can be changed
 * while the machine runs, e.g. from the HMP monitor:
 *     qom-set /machine/gpio in0 0x0800a080      (GPIO1[15] low: power key)
 *     qom-set /machine/gpio in0 0x8800a000      (GP0[7] low: PTT pressed)
 *     qom-set /machine/gpio in0 0x8800a080      (all released, PLLs locked)
 * Changes latch edge interrupts the firmware has enabled.
 * "encoder" turns the tuning encoder: qom-set /machine/gpio encoder 3 (three detents
 * clockwise), -3 counter-clockwise; reading it gives the detents not yet played.
 */
static void gpio_prop_get(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    GpioState *s = OMAPL138_GPIO(obj);
    uint32_t val = s->in[name[2] - '0'];

    visit_type_uint32(v, name, &val, errp);
}

static void gpio_prop_set(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    GpioState *s = OMAPL138_GPIO(obj);
    uint32_t val;

    if (visit_type_uint32(v, name, &val, errp)) {
        gpio_set_inputs(s, name[2] - '0', val);
    }
}

static void gpio_init(Object *obj)
{
    GpioState *s = OMAPL138_GPIO(obj);

    memory_region_init_io(&s->iomem, obj, &gpio_ops, s, "gpio", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    for (int b = 0; b < 9; b++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->bank_irq[b]);
    }
    qdev_init_gpio_in_named(DEVICE(obj), gpio_pin_set, "pin", 144);
    for (int p = 0; p < 5; p++) {
        g_autofree char *name = g_strdup_printf("in%d", p);

        object_property_add(obj, name, "uint32", gpio_prop_get, gpio_prop_set, NULL, NULL);
    }
    s->enc_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, gpio_enc_tick, s);
    object_property_add(obj, "encoder", "int32", gpio_enc_get, gpio_enc_set, NULL, NULL);
}

static void gpio_class_init(ObjectClass *oc, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), gpio_reset);
}

/* ------------------------------------------------------------------ */
/* LCD on EMIFA CS4: command port 0x64000000, data port 0x65000000     */

#define LCD_W 240
#define LCD_H 180

OBJECT_DECLARE_SIMPLE_TYPE(LcdState, THD74_LCD)

struct LcdState {
    SysBusDevice parent_obj;
    MemoryRegion cmd, data;
    QemuConsole *con;
    uint16_t fb[LCD_W * LCD_H];
    uint8_t reg[256];
    int sel, x, y, left, right, top, bottom;
    uint64_t pixels;
    bool dirty;
};

static void lcd_cmd_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    LcdState *s = opaque;

    s->sel = val & 0xff;
    if (s->sel == 0x22) {
        s->left = s->reg[2] << 8 | s->reg[3];
        s->right = s->reg[4] << 8 | s->reg[5];
        s->top = s->reg[6] << 8 | s->reg[7];
        s->bottom = s->reg[8] << 8 | s->reg[9];
        if (s->right >= LCD_W || s->bottom >= LCD_H || s->left > s->right || s->top > s->bottom) {
            qemu_log_mask(LOG_GUEST_ERROR, "lcd: bad window %d,%d-%d,%d\n",
                          s->left, s->top, s->right, s->bottom);
            s->left = s->top = 0;
            s->right = LCD_W - 1;
            s->bottom = LCD_H - 1;
        }
        s->x = s->left;
        s->y = s->top;
        thd74_debug("lcd", "window %d,%d-%d,%d", s->left, s->top, s->right, s->bottom);
    } else {
        thd74_debug("lcd", "cmd 0x%02x", s->sel);
    }
}

static void lcd_data_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    LcdState *s = opaque;

    if (s->sel == 0x22) {
        s->fb[s->y * LCD_W + s->x] = val;
        s->pixels++;
        s->dirty = true;
        if (++s->x > s->right) {
            s->x = s->left;
            s->y = s->y == s->bottom ? s->top : s->y + 1;
        }
    } else {
        s->reg[s->sel] = val;
        thd74_debug("lcd", "reg 0x%02x = 0x%04x", s->sel, (unsigned)val);
    }
}

static uint64_t lcd_read(void *opaque, hwaddr off, unsigned size)
{
    LcdState *s = opaque;

    thd74_debug("lcd", "read (sel 0x%02x)", s->sel);
    return s->reg[s->sel];
}

static const MemoryRegionOps lcd_cmd_ops = {
    .read = lcd_read, .write = lcd_cmd_write,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static const MemoryRegionOps lcd_data_ops = {
    .read = lcd_read, .write = lcd_data_write,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static bool lcd_update(void *opaque)
{
    LcdState *s = opaque;
    DisplaySurface *surf = qemu_console_surface(s->con);

    /* true = handled synchronously; false would make screendump wait forever */
    if (!s->dirty || !surf) {
        return true;
    }
    for (int y = 0; y < LCD_H; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)surface_data(surf) + y * surface_stride(surf));
        for (int x = 0; x < LCD_W; x++) {
            uint16_t p = s->fb[y * LCD_W + x];
            uint32_t r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
            row[x] = (r << 19 | (r >> 2) << 16) | (g << 10 | (g >> 4) << 8) | (b << 3 | b >> 2);
        }
    }
    s->dirty = false;
    qemu_console_update_full(s->con);
    return true;
}

static const GraphicHwOps lcd_gfx_ops = {
    .gfx_update = lcd_update,
};

static void lcd_init(Object *obj)
{
    LcdState *s = THD74_LCD(obj);

    memory_region_init_io(&s->cmd, obj, &lcd_cmd_ops, s, "lcd-cmd", 0x1000);
    memory_region_init_io(&s->data, obj, &lcd_data_ops, s, "lcd-data", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->cmd);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->data);
}

static void lcd_realize(DeviceState *dev, Error **errp)
{
    LcdState *s = THD74_LCD(dev);

    s->con = qemu_graphic_console_create(dev, 0, &lcd_gfx_ops, s);
    qemu_console_resize(s->con, LCD_W, LCD_H);
}

static void lcd_reset(DeviceState *dev)
{
    LcdState *s = THD74_LCD(dev);

    if (s->pixels) {
        thd74_debug("lcd", "reset after %" PRIu64 " pixel writes", s->pixels);
    }
    memset(s->fb, 0, sizeof(s->fb));
    memset(s->reg, 0, sizeof(s->reg));
    s->sel = -1;
    s->pixels = 0;
    s->dirty = true;
}

static void lcd_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = lcd_realize;
    device_class_set_legacy_reset(dc, lcd_reset);
}

static const TypeInfo thd74_types[] = {
    {
        .name = TYPE_THD74_REGS, .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RegsState), .class_init = regs_class_init,
    }, {
        .name = TYPE_OMAPL138_GPIO, .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(GpioState), .instance_init = gpio_init,
        .class_init = gpio_class_init,
    }, {
        .name = TYPE_THD74_LCD, .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(LcdState), .instance_init = lcd_init,
        .class_init = lcd_class_init,
    },
};

DEFINE_TYPES(thd74_types)

/* ------------------------------------------------------------------ */
/* Machine                                                              */

static MemoryRegion *add_ram(MemoryRegion *sysmem, const char *name, hwaddr base, hwaddr size)
{
    MemoryRegion *mr = g_new(MemoryRegion, 1);

    memory_region_init_ram(mr, NULL, name, size, &error_fatal);
    memory_region_add_subregion(sysmem, base, mr);
    return mr;
}

/*
 * THD74_RANDRAM=SEED fills every RAM with pseudo-random bytes at power-on (xorshift32 from SEED). QEMU starts RAM
 * zeroed; the radio's RAM powers up with whatever is in it. Code that only works because memory happened to be
 * zero (an IC-705 B-ICAT build blacked out a real radio that way) shows up with this. The application image is
 * still placed in DDR at reset (as the boot program does), and a machine reset (SWRST) keeps RAM, like the radio.
 */
static void thd74_random_fill(MemoryRegion *mr, uint32_t *x)
{
    uint8_t *p = memory_region_get_ram_ptr(mr);
    uint64_t n = memory_region_size(mr);

    for (uint64_t i = 0; i < n; i++) {
        *x ^= *x << 13;
        *x ^= *x >> 17;
        *x ^= *x << 5;
        p[i] = *x >> 24;
    }
    memory_region_set_dirty(mr, 0, n);
}

static DeviceState *add_regs(const char *name, hwaddr base, uint32_t size, uint32_t kind)
{
    DeviceState *dev = qdev_new(TYPE_THD74_REGS);

    qdev_prop_set_string(dev, "name", name);
    qdev_prop_set_uint32(dev, "size", size);
    qdev_prop_set_uint32(dev, "kind", kind);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, base);
    return dev;
}

/*
 * Model strap byte. The radio's boot program, which the machine skips (it
 * loads the application into DDR itself), leaves a hardware-type byte at the
 * end of ARM local RAM. The only reader, 0xC006277C via 0xC00A8150, turns its
 * low four bits (bit 2, 1, 3, 0 -> index bit 0..3) into the model number from
 * table 0xC00A81E4 (09 09 0A 09 02 03 04 0B 05 09 06 07 ...), which CAT "TY"
 * reports after the destination letter and microSD saves store at offset
 * 0x81. With 0 (local RAM's power-on value) the radio called itself type 9
 * and refused to load settings saved by a real TH-D74A (K, 4). Default 0x0A
 * gives index 6 = type 4; THD74_STRAP=0xNN overrides.
 */
#define THD74_STRAP_ADDR    (THD74_ARMRAM_BASE + 0x1FFE)
#define THD74_STRAP_DEFAULT 0x0A

static void thd74_cpu_reset(void *opaque)
{
    CPUState *cs = CPU(opaque);
    const char *env = getenv("THD74_STRAP");
    uint8_t strap = env ? strtoul(env, NULL, 0) : THD74_STRAP_DEFAULT;

    cpu_reset(cs);
    address_space_write(&address_space_memory, THD74_STRAP_ADDR, MEMTXATTRS_UNSPECIFIED,
                        &strap, 1);
    cpu_set_pc(cs, THD74_DDR_BASE);
}

static void thd7x_init(MachineState *machine)
{
    MemoryRegion *sysmem = get_system_memory();
    ARMCPU *cpu = ARM_CPU(cpu_create(machine->cpu_type));
    DriveInfo *dinfo = drive_get(IF_PFLASH, 0, 0);
    BlockBackend *blk = dinfo ? blk_by_legacy_dinfo(dinfo) : NULL;
    DeviceState *aintc, *dev, *ic730, *edma1;
    I2CBus *bus;
    static const struct { hwaddr base; int irq12, irq34; } timers[] = {
        { 0x01C20000, IRQ_T64P0_12, IRQ_T64P0_34 },
        { 0x01C21000, IRQ_T64P1_12, IRQ_T64P1_34 },
        { 0x01F0C000, IRQ_T64P2, IRQ_T64P2 },
        { 0x01F0D000, IRQ_T64P3, IRQ_T64P3 },
    };
    static const struct { hwaddr base; int irq; } uarts[] = {
        { 0x01C42000, IRQ_UART0 }, { 0x01D0C000, IRQ_UART1 }, { 0x01D0D000, IRQ_UART2 },
    };

    if (!blk) {
        error_report("thd74: need -drive if=pflash,format=raw,file=<32 MiB flash image>");
        exit(1);
    }

    /* Memories */
    memory_region_add_subregion(sysmem, THD74_DDR_BASE, machine->ram);
    {
        MemoryRegion *rams[] = {
            machine->ram,
            add_ram(sysmem, "shared-ram", THD74_SHRAM_BASE, 128 * KiB),
            add_ram(sysmem, "arm-local-ram", THD74_ARMRAM_BASE, 8 * KiB),
            add_ram(sysmem, "dsp-l2", THD74_DSPL2_BASE, 256 * KiB),
            add_ram(sysmem, "dsp-l1p", 0x11E00000, 32 * KiB),
            add_ram(sysmem, "dsp-l1d", 0x11F00000, 32 * KiB),
        };
        const char *seed = getenv("THD74_RANDRAM");

        if (seed) {
            uint32_t x = strtoul(seed, NULL, 0) | 1;

            for (size_t i = 0; i < ARRAY_SIZE(rams); i++) {
                thd74_random_fill(rams[i], &x);
            }
            info_report("thd74: RAM filled with pseudo-random bytes (THD74_RANDRAM=%s)", seed);
        }
    }

    /* NOR flash on EMIFA CS2: 256 x 128 KiB sectors, x16, AMD command set */
    pflash_cfi02_register(THD74_NOR_BASE, "nor", THD74_NOR_SIZE, blk, THD74_NOR_SECTOR,
                          1, 2, 0x0001, 0x227E, 0x2222, 0x2201, 0x555, 0x2AA, 0);

    /* High-level boot: the boot program's copy of the app into DDR */
    {
        g_autofree uint8_t *app = g_malloc(THD74_APP_COPY_SIZE);
        if (blk_pread(blk, THD74_APP_FLASH_OFF, THD74_APP_COPY_SIZE, app, 0) < 0) {
            error_report("thd74: cannot read the application from the flash image");
            exit(1);
        }
        if (memcmp(app + 0x80, thd7x_model->fw_header, 16)) {
            error_report("thd74: no %s %.7s header at flash 0x200080 (is this a %s image?)",
                         thd7x_model->name, thd7x_model->fw_header, thd7x_model->name);
            exit(1);
        }
        rom_add_blob_fixed("app-ddr", app, THD74_APP_COPY_SIZE, THD74_DDR_BASE);
    }

    /* Interrupt controller */
    aintc = qdev_new(TYPE_OMAPL138_AINTC);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(aintc), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(aintc), 0, THD74_AINTC_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(aintc), 0, qdev_get_gpio_in(DEVICE(cpu), ARM_CPU_IRQ));
    sysbus_connect_irq(SYS_BUS_DEVICE(aintc), 1, qdev_get_gpio_in(DEVICE(cpu), ARM_CPU_FIQ));

    /* Catch-alls first so the real devices below sit on top of them */
    create_unimplemented_device("omapl138-periph", 0x01C00000, 0x00400000);
    create_unimplemented_device("arm-rom", 0xFFFD0000, 0x10000);
    create_unimplemented_device("emifa-cs3", 0x62000000, 0x02000000);
    create_unimplemented_device("emifa-cs4", 0x64000000, 0x02000000);
    create_unimplemented_device("emifa-cs5", 0x66000000, 0x02000000);

    for (int i = 0; i < 4; i++) {
        dev = qdev_new(TYPE_OMAPL138_TIMER);
        qdev_prop_set_uint32(dev, "index", i);
        if (i >= 2) {
            /*
             * Timer64P2/3 run from ASYNC3 (PLL SYSCLK2). The firmware's own
             * constants fix it: Timer64P2 period 9,280,000 = 100 ms and compare
             * steps 928,000 / 92,800 / 23,200 = 10 ms / 1 ms / 250 us.
             */
            qdev_prop_set_uint64(dev, "clock-hz", 92800000);
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, timers[i].base);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, qdev_get_gpio_in(aintc, timers[i].irq12));
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1, qdev_get_gpio_in(aintc, timers[i].irq34));
        if (i >= 2) {               /* T64P2 CMPINT0-7: 74-81, T64P3: 82-89 */
            for (int n = 0; n < 8; n++) {
                qdev_connect_gpio_out_named(dev, "cmp", n,
                                            qdev_get_gpio_in(aintc, (i == 2 ? 74 : 82) + n));
            }
        }
    }

    dev = qdev_new(TYPE_OMAPL138_I2C);
    qdev_prop_set_uint32(dev, "index", 0);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x01C22000);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, qdev_get_gpio_in(aintc, IRQ_I2C0));
    bus = (I2CBus *)qdev_get_child_bus(dev, "i2c");
    {
        /* IC730 keypad controller; its IRQN goes to GP6[7] (wired below) */
        ic730 = qdev_new(TYPE_THD74_IC730);
        object_property_add_child(OBJECT(machine), "ic730", OBJECT(ic730));
        qdev_prop_set_uint8(ic730, "address", 0x44);
        i2c_slave_realize_and_unref(I2C_SLAVE(ic730), bus, &error_fatal);

        /*
         * Unidentified I2C0 device at 0x09 with 16-bit registers. Boot writes
         * 0x12/0x14/0x15/0x3C/0x3E/0x3F/0x40 and reads 0x3D; a NACK is fatal
         * (code 5). Identity to be confirmed from the service manual.
         */
        DeviceState *u = qdev_new(TYPE_THD74_I2C_DEV);
        qdev_prop_set_string(u, "name", "dev09");
        qdev_prop_set_uint8(u, "address", 0x09);
        qdev_prop_set_uint8(u, "width", 2);
        i2c_slave_realize_and_unref(I2C_SLAVE(u), bus, &error_fatal);

        /*
         * Logging stubs for I2C0 users not modelled yet (TH-D75: one more than the
         * D74). THD7X_I2C_STUBS="addr[:width],..." replaces the model's default list;
         * every access is logged under -d unimp with the PC.
         */
        const char *stubs = getenv("THD7X_I2C_STUBS");
        if (!stubs) {
            stubs = thd7x_model->i2c_stubs;
        }
        for (const char *p = stubs; p && *p;) {
            char *end;
            unsigned a = strtoul(p, &end, 0), w = 1;
            if (*end == ':') {
                w = strtoul(end + 1, &end, 0);
            }
            u = qdev_new(TYPE_THD74_I2C_DEV);
            g_autofree char *nm = g_strdup_printf("stub%02x", a);
            qdev_prop_set_string(u, "name", nm);
            qdev_prop_set_uint8(u, "address", a);
            qdev_prop_set_uint8(u, "width", w);
            i2c_slave_realize_and_unref(I2C_SLAVE(u), bus, &error_fatal);
            p = *end == ',' ? end + 1 : NULL;
        }
    }

    dev = qdev_new(TYPE_OMAPL138_I2C);
    qdev_prop_set_uint32(dev, "index", 1);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x01E28000);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, qdev_get_gpio_in(aintc, IRQ_I2C1));

    dev = qdev_new(TYPE_OMAPL138_GPIO);
    object_property_add_child(OBJECT(machine), "gpio", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x01E26000);
    for (int b = 0; b < 9; b++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), b, qdev_get_gpio_in(aintc, IRQ_GPIO_B0 + b));
    }
    qdev_connect_gpio_out_named(ic730, "irqn", 0, qdev_get_gpio_in_named(dev, "pin", GPIO_PIN(6, 7)));

    /* EDMA3 channel controllers: CC0 at 0x01C00000, CC1 at 0x01E30000 */
    {
        static const struct { hwaddr base; int irq, err; } ccs[] = {
            { 0x01C00000, IRQ_EDMA0_CC0_INT0, IRQ_EDMA0_CC0_ERR },
            { 0x01E30000, IRQ_EDMA1_CC0_INT0, IRQ_EDMA1_CC0_ERR },
        };
        DeviceState *edma[2], *spi;

        for (int i = 0; i < 2; i++) {
            edma[i] = qdev_new(TYPE_OMAPL138_EDMA);
            qdev_prop_set_uint32(edma[i], "index", i);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(edma[i]), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(edma[i]), 0, ccs[i].base);
            sysbus_connect_irq(SYS_BUS_DEVICE(edma[i]), 0, qdev_get_gpio_in(aintc, ccs[i].irq));
            sysbus_connect_irq(SYS_BUS_DEVICE(edma[i]), 1, qdev_get_gpio_in(aintc, ccs[i].err));
        }
        edma1 = edma[1];

        /* SPI0 (EDMA CC0 events 14 RX / 15 TX) and SPI1 (events 18 / 19) */
        for (int i = 0; i < 2; i++) {
            spi = qdev_new(TYPE_OMAPL138_SPI);
            qdev_prop_set_uint32(spi, "index", i);
            qdev_prop_set_bit(spi, "rx-hold", thd7x_model->spi_rx_hold);
            if (i == 0) {
                /*
                 * IC725 ADS7961 on SPI0 CS0.  Mid-scale on most inputs for now;
                 * the firmware's power-on check (0xC0096888) needs
                 * 100 * CH15 / CH1 >= 10 or it reports low battery and never
                 * leaves the logo.  CH2 is the speaker-mic key ladder
                 * (0xC00E9E3E: 0x21-0x51, 0x52-0x7D, 0x7E-0x9B = keys
                 * 0x16-0x18, higher = none); it idles at full scale, the open
                 * jack.  Mid-scale there reads as key 0x18 held from power-on,
                 * and when the UI task saw that press it refused every other
                 * key (0xC004E0DE).  Override with -global omapl138-spi.adc=...
                 * or at run time with qom-set /machine/adc chN.
                 */
                g_autofree char *adc = object_property_get_str(OBJECT(spi), "adc", NULL);

                object_property_add_child(OBJECT(machine), "adc", OBJECT(spi));
                qdev_prop_set_int32(spi, "adc-cs", 0);
                if (!adc || !*adc) {
                    qdev_prop_set_string(spi, "adc", "80,80,ff,80,80,80,80,80,"
                                                     "80,80,80,80,80,80,80,80");
                }
            }
            sysbus_realize_and_unref(SYS_BUS_DEVICE(spi), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(spi), 0, i ? 0x01F0E000 : 0x01C41000);
            sysbus_connect_irq(SYS_BUS_DEVICE(spi), 0, qdev_get_gpio_in(aintc, i ? IRQ_SPI1 : IRQ_SPI0));
            qdev_connect_gpio_out_named(spi, "dma-req", 0, qdev_get_gpio_in(edma[0], i ? 18 : 14));
            qdev_connect_gpio_out_named(spi, "dma-req", 1, qdev_get_gpio_in(edma[0], i ? 19 : 15));
        }

        /*
         * UART0-2: EDMA CC0 events 8/9, 12/13, 30/31 (RX/TX); -serial N binds UART N.
         * UART0 is wired to the sub-MPU (IC661) stand-in unless THD74_SUBMPU=off,
         * which hands it to -serial 0 instead (e.g. to drive it from a script).
         */
        static const int uart_evt[3] = { 8, 12, 30 };
        const char *submpu = getenv("THD74_SUBMPU");
        for (int i = 0; i < 3; i++) {
            DeviceState *u = qdev_new(TYPE_OMAPL138_UART);
            Chardev *chr = serial_hd(i);
            if (i == 0 && !(submpu && !strcmp(submpu, "off"))) {
                chr = qemu_chardev_new("submpu", TYPE_CHARDEV_THD74_SUBMPU, NULL, NULL,
                                       &error_fatal);
            }
            qdev_prop_set_uint32(u, "index", i);
            qdev_prop_set_chr(u, "chardev", chr);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(u), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(u), 0, uarts[i].base);
            sysbus_connect_irq(SYS_BUS_DEVICE(u), 0, qdev_get_gpio_in(aintc, uarts[i].irq));
            qdev_connect_gpio_out_named(u, "dma-evt", 0, qdev_get_gpio_in(edma[0], uart_evt[i]));
            qdev_connect_gpio_out_named(u, "dma-evt", 1, qdev_get_gpio_in(edma[0], uart_evt[i] + 1));
        }
    }

    dev = qdev_new(TYPE_THD74_DSP);         /* DSP stand-in, owns SYSCFG0 CHIPSIG/_CLR */
    object_property_add_child(OBJECT(machine), "dsp", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dev), 0, 0x01C14174, 1);
    for (int n = 0; n < 4; n++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), n, qdev_get_gpio_in(aintc, IRQ_CHIPINT0 + n));
    }
    THD74_REGS(add_regs("psc0", 0x01C10000, 0x1000, REGS_PSC))->dsp = dev;
    add_regs("pllc0", 0x01C11000, 0x1000, REGS_PLLC0);
    add_regs("syscfg0", 0x01C14000, 0x1000, REGS_SYSCFG0);
    sysbus_create_simple(TYPE_OMAPL138_RTC, 0x01C23000,           /* backup-powered RTC */
                         qdev_get_gpio_in(aintc, IRQ_RTC));
    /* USB0 (USB 2.0 OTG) in peripheral mode, with a virtual host: the CAT COM port */
    dev = qdev_new(TYPE_OMAPL138_USB);
    object_property_add_child(OBJECT(machine), "usb0", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x01E00000);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, qdev_get_gpio_in(aintc, IRQ_USB0));
    add_regs("pllc1", 0x01E1A000, 0x1000, REGS_PLLC1);
    add_regs("psc1", 0x01E27000, 0x1000, REGS_PSC);
    add_regs("syscfg1", 0x01E2C000, 0x1000, REGS_PLAIN);
    /*
     * MMC/SD1, the microSD slot (EDMA3_1 events 28 receive, 29 transmit). The
     * card is -drive if=sd,file=card.img,format=raw; without one the slot is
     * empty and the firmware's boot probe ends at the first time-out.
     */
    dev = qdev_new(TYPE_OMAPL138_MMCSD);
    object_property_add_child(OBJECT(machine), "mmcsd1", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x01E1B000);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, qdev_get_gpio_in(aintc, IRQ_MMCSD1));
    qdev_connect_gpio_out_named(dev, "dma-evt", 0, qdev_get_gpio_in(edma1, 28));
    qdev_connect_gpio_out_named(dev, "dma-evt", 1, qdev_get_gpio_in(edma1, 29));
    {
        DriveInfo *di = drive_get(IF_SD, 0, 0);

        if (di) {
            DeviceState *card = qdev_new(TYPE_SD_CARD);

            qdev_prop_set_drive_err(card, "drive", blk_by_legacy_dinfo(di), &error_fatal);
            qdev_realize_and_unref(card, qdev_get_child_bus(dev, "sd-bus"), &error_fatal);
        }
    }
    add_regs("emifa", 0x68000000, 0x8000, REGS_PLAIN);
    add_regs("ddrctl", 0xB0000000, 0x8000, REGS_PLAIN);

    dev = qdev_new(TYPE_THD74_LCD);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    memory_region_add_subregion_overlap(sysmem, THD74_LCD_CMD,
                                        sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0), 10);
    memory_region_add_subregion_overlap(sysmem, THD74_LCD_DATA,
                                        sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 1), 10);

    qemu_register_reset(thd74_cpu_reset, cpu);
}

static void thd74_init(MachineState *machine)
{
    thd7x_model = &thd7x_models[0];
    thd7x_init(machine);
}

static void thd75_init(MachineState *machine)
{
    thd7x_model = &thd7x_models[1];
    thd7x_init(machine);
}

static void thd7x_machine_common(MachineClass *mc)
{
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm926");
    mc->max_cpus = 1;
    mc->default_cpus = 1;
    mc->default_ram_size = THD74_DDR_SIZE;
    mc->default_ram_id = "ddr";
}

static void thd74_machine_init(MachineClass *mc)
{
    mc->desc = "Kenwood TH-D74 (TI OMAP-L138 ARM side, research)";
    mc->init = thd74_init;
    thd7x_machine_common(mc);
}

static void thd75_machine_init(MachineClass *mc)
{
    mc->desc = "Kenwood TH-D75 (TI OMAP-L138 ARM side, research)";
    mc->init = thd75_init;
    thd7x_machine_common(mc);
}

DEFINE_MACHINE_ARM("thd74", thd74_machine_init)
DEFINE_MACHINE_ARM("thd75", thd75_machine_init)
