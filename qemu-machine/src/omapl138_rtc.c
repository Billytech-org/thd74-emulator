/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * OMAP-L138 real-time clock (SPRUH77C chapter 29), as the TH-D74 uses it.
 *
 * Time registers are BCD: SECOND 0x00, MINUTE 0x04, HOUR 0x08, DAY 0x0C,
 * MONTH 0x10, YEAR 0x14 (00-99), DOTW 0x18. CTRL 0x40 bit 0 RUN; STATUS 0x44
 * bit 0 BUSY (always 0 here), bit 1 RUN, bits 2-5 one second / minute / hour
 * / day events (set when that boundary has passed since STATUS was last
 * read). INTERRUPT 0x48 bit 2 pulses the RTC interrupt (AINTC 19) every
 * second, minute, hour or day (bits 1:0); the firmware asks for every minute
 * and redraws the clock from it. Alarm, compensation, oscillator, scratch and
 * kick registers are stored and logged (THD74_DEBUG=rtc).
 *
 * The radio keeps its RTC alive on a backup cell, so the model starts
 * running at power-on with the host's time (QEMU -rtc base=..., default
 * UTC). At boot the V1.11 firmware reads CTRL: 0 means the clock lost power,
 * and it then sets 2020-01-01 00:00:00 and shows "--:--" until the user sets
 * the time. Writes to the time registers move the clock as on the chip;
 * system_reset (the power key) does not stop or reset it.
 */
#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/cutils.h"
#include "qom/object.h"
#include "system/rtc.h"
#include "thd74.h"

OBJECT_DECLARE_SIMPLE_TYPE(RtcState, OMAPL138_RTC)

enum { SECOND = 0x00, MINUTE = 0x04, HOUR = 0x08, DAY = 0x0C, MONTH = 0x10, YEAR = 0x14,
       DOTW = 0x18, CTRL = 0x40, STATUS = 0x44, INTERRUPT = 0x48 };

struct RtcState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    QEMUTimer *tick;                /* next periodic-interrupt boundary */
    uint32_t regs[0x80 / 4];        /* everything but the live time */
    int64_t offset;                 /* seconds from host time (qemu_get_timedate) */
    int64_t frozen;                 /* time while stopped, as seconds since the epoch */
    int64_t last_status;            /* time at the last STATUS read */
    bool running;
};

static unsigned to_bcd(unsigned v) { return (v / 10) << 4 | (v % 10); }
static unsigned from_bcd(unsigned v) { return (v >> 4) * 10 + (v & 0xF); }

static int64_t rtc_now(RtcState *s)
{
    struct tm tm;

    if (!s->running) {
        return s->frozen;
    }
    qemu_get_timedate(&tm, s->offset);
    return mktimegm(&tm);
}

static void rtc_set(RtcState *s, int64_t t)
{
    struct tm tm;

    if (s->running) {
        gmtime_r(&(time_t){ t }, &tm);
        s->offset = qemu_timedate_diff(&tm);
    }
    s->frozen = t;
}

/* INTERRUPT bit 2 (TIMER): pulse the interrupt at every 1 s/min/h/day boundary (bits 1:0) */
static const int64_t rtc_period[4] = { 1, 60, 3600, 86400 };

static void rtc_rearm(RtcState *s)
{
    uint32_t ie = s->regs[INTERRUPT / 4];
    int64_t p = rtc_period[ie & 3], t = rtc_now(s);

    if (!(ie & 4) || !s->running) {
        timer_del(s->tick);
        return;
    }
    /* whole seconds of RTC time map onto QEMU_CLOCK_REALTIME, as qemu_get_timedate does */
    thd74_debug("rtc", "next periodic interrupt in %" PRId64 " s", p - t % p);
    timer_mod(s->tick, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) / 1000 * 1000 +
              (p - t % p) * 1000);
}

static void rtc_tick(void *opaque)
{
    RtcState *s = opaque;

    thd74_debug("rtc", "periodic interrupt");
    qemu_irq_pulse(s->irq);
    rtc_rearm(s);
}

static uint64_t rtc_read(void *opaque, hwaddr off, unsigned size)
{
    RtcState *s = opaque;
    time_t t = rtc_now(s);
    struct tm tm;
    uint32_t v;

    gmtime_r(&t, &tm);
    switch (off) {
    case SECOND: v = to_bcd(tm.tm_sec); break;
    case MINUTE: v = to_bcd(tm.tm_min); break;
    case HOUR:   v = to_bcd(tm.tm_hour); break;
    case DAY:    v = to_bcd(tm.tm_mday); break;
    case MONTH:  v = to_bcd(tm.tm_mon + 1); break;
    case YEAR:   v = to_bcd(tm.tm_year % 100); break;
    case DOTW:   v = tm.tm_wday; break;
    case CTRL:   v = (s->regs[CTRL / 4] & ~1u) | s->running; break;
    case STATUS:
        v = s->running ? 2 : 0;
        if (t / 1 != s->last_status / 1)       { v |= 1 << 2; }
        if (t / 60 != s->last_status / 60)     { v |= 1 << 3; }
        if (t / 3600 != s->last_status / 3600) { v |= 1 << 4; }
        if (t / 86400 != s->last_status / 86400) { v |= 1 << 5; }
        s->last_status = t;
        v |= s->regs[STATUS / 4] & 0x40;      /* alarm flag */
        return v;                             /* polled constantly: not logged */
    default:
        v = off < sizeof(s->regs) ? s->regs[off / 4] : 0;
    }
    thd74_debug("rtc", "rd 0x%02" HWADDR_PRIx " = 0x%02x", off, v);
    return v;
}

static void rtc_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    RtcState *s = opaque;
    time_t t = rtc_now(s);
    struct tm tm;

    thd74_debug("rtc", "wr 0x%02" HWADDR_PRIx " = 0x%02" PRIx64, off, val);
    gmtime_r(&t, &tm);
    switch (off) {
    case SECOND: tm.tm_sec = from_bcd(val & 0x7F); break;
    case MINUTE: tm.tm_min = from_bcd(val & 0x7F); break;
    case HOUR:   tm.tm_hour = from_bcd(val & 0x3F); break;
    case DAY:    tm.tm_mday = from_bcd(val & 0x3F); break;
    case MONTH:  tm.tm_mon = from_bcd(val & 0x1F) - 1; break;
    case YEAR:   tm.tm_year = 100 + from_bcd(val & 0xFF); break;
    case CTRL:
        s->regs[CTRL / 4] = val;
        if ((val & 1) != s->running) {
            s->frozen = t;
            s->running = val & 1;
            rtc_set(s, t);                    /* restart from the frozen time */
        }
        rtc_rearm(s);
        return;
    case INTERRUPT:
        s->regs[INTERRUPT / 4] = val;
        rtc_rearm(s);
        return;
    case STATUS:
        s->regs[STATUS / 4] &= ~(val & 0x40); /* write 1 clears the alarm flag */
        return;
    default:
        if (off < sizeof(s->regs)) {
            s->regs[off / 4] = val;
        }
        return;
    }
    rtc_set(s, mktimegm(&tm));
    rtc_rearm(s);
}

static const MemoryRegionOps rtc_ops = {
    .read = rtc_read,
    .write = rtc_write,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void rtc_init(Object *obj)
{
    RtcState *s = OMAPL138_RTC(obj);

    memory_region_init_io(&s->iomem, obj, &rtc_ops, s, "rtc", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->tick = timer_new_ms(QEMU_CLOCK_REALTIME, rtc_tick, s);
    s->running = true;                        /* kept alive by the backup cell */
    s->regs[CTRL / 4] = 1;
}

static void rtc_class_init(ObjectClass *oc, const void *data)
{
    /* no reset handler: the clock survives system_reset like the real one */
}

static const TypeInfo rtc_info = {
    .name = TYPE_OMAPL138_RTC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RtcState),
    .instance_init = rtc_init,
    .class_init = rtc_class_init,
};

static void rtc_register(void)
{
    type_register_static(&rtc_info);
}

type_init(rtc_register)
