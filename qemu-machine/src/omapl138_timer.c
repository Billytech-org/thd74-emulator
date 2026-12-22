/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * OMAP-L138 Timer64P (SPRUH77C chapter 30), driven by QEMU's virtual clock.
 *
 * Modes (TGCR.TIMMODE): 0 = 64-bit general purpose, 1 = dual 32-bit
 * unchained, 2 = 64-bit watchdog, 3 = dual 32-bit chained (treated as 64-bit).
 * TCR.ENAMODE12/34: 0 off, 1 one-shot, 2 continuous, 3 continuous with
 * reload from REL12/REL34. A period match pulses the half's output line and
 * sets INTCTLSTAT.PRDINTSTATn. The input clock is the "clock-hz" property
 * (default 24 MHz OSCIN; the machine sets 92.8 MHz for Timer64P2/3), or
 * THD74_TIMER_HZ for every timer.
 * Watchdog expiry is logged, not acted on.
 *
 * TGCR.PLUSEN in dual 32-bit unchained mode: TIM12 is compared with CMP0-7;
 * each non-zero match pulses output "cmp"[n] (Timer64P2: AINTC 74-81,
 * Timer64P3: 82-89) without affecting the count (SPRUH77C 31.1.6). With PLUSEN
 * set, period interrupts are gated by INTCTLSTAT.PRDINTEN12/34.
 *
 * Every compare the counter passes fires, as on the chip: the model keeps the
 * count up to which matches were delivered (cmp_seen) and, whenever it runs
 * (its callback, a register write, a period wrap), fires each CMPn in
 * (cmp_seen, count]. Two compares a few ticks apart both fire even when QEMU
 * runs the callback late. (Scheduling only the earliest match lost the later
 * one: the firmware's 5 ms ADC timer on CMP2 sat 236 ticks behind the 10 ms
 * tick on CMP0, was pushed to the counter's next period, 100 ms late, and the
 * firmware's timer chain never recovered.)
 *
 * A compare written just behind the count still fires ("late re-arm"). The
 * firmware chains its 1 ms tick on CMP5 (and its 10 ms tick on CMP0) as
 * CMPn = previous match + interval, written from the match interrupt. On the
 * chip that interrupt runs microseconds after the match; under QEMU the
 * virtual clock is host time and the handler can run more than 1 ms late
 * (host load, the DSP simulator, monitor commands), so the new value is
 * already behind the count and, compared for equality, would match only
 * after the next 100 ms wrap: each such miss cost the firmware ~99 ms of its
 * millisecond clock. Idle, 10-60 % of the CMP5 ticks were lost, the clock ran
 * ~1.7x slow, and with the USB COM port on, task 10's 20 s CDC read timeout
 * outlasted the 30 s task watchdog (fatal 12, task 10: SWRST after 35-170 s).
 * So a value the count passed after that channel's previous match (less than
 * half a period ago) is delivered as a late match, CMP_LATE_GAP_NS after the
 * write: a chain that fell behind catches up one tick per gap instead of in a
 * burst of back-to-back interrupts (delivered at once, bursts of up to 50
 * ticks overflowed an RTOS message queue, E-33 posting to task 5, in 3 of 4
 * Frank Mode runs).
 * Rewriting the value that just matched (CMP1, once per period) is not late
 * and waits for the wrap, as on the chip.
 */
#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "hw/core/qdev-properties.h"
#include "thd74.h"

OBJECT_DECLARE_SIMPLE_TYPE(Timer64State, OMAPL138_TIMER)

typedef struct {
    QEMUTimer *t;
    bool running;
    uint64_t base;      /* counter value at start_ns */
    int64_t start_ns;
} Half;

struct Timer64State {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq out[2], cmp_out[8];
    QEMUTimer *cmp_timer;
    uint32_t cmp[8];
    uint64_t cmp_seen;          /* TIM12 count up to which matches are delivered */
    uint64_t cmp_ref[8];        /* count at channel n's last match, UINT64_MAX none */
    QEMUTimer *late_timer;      /* delivers late re-arms (cmp_late) */
    uint8_t late_pend;          /* channels with a late match waiting for late_timer */
    uint32_t index;
    uint64_t hz;
    Half h[2];
    uint32_t tim34_latch;
    uint32_t emumgt, gpint, gpdat, prd[2], rel[2], tcr, tgcr, wdtcr, intctl;
};

static void cmp_schedule(Timer64State *s);

static bool wide(Timer64State *s)
{
    return ((s->tgcr >> 2) & 3) != 1;
}

static int enamode(Timer64State *s, int n)
{
    return (s->tcr >> (n ? 22 : 6)) & 3;
}

/* Last count value before the period match (the counter runs 0..last). */
static uint64_t last(Timer64State *s, int n)
{
    if (wide(s)) {
        return (uint64_t)s->prd[1] << 32 | s->prd[0];
    }
    return s->prd[n];
}

static uint64_t ticks_since(Timer64State *s, int64_t ns)
{
    return muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - ns, s->hz, NANOSECONDS_PER_SECOND);
}

static uint64_t counter(Timer64State *s, int n)
{
    Half *h = &s->h[n];
    uint64_t v = h->base, l = last(s, n);

    if (h->running) {
        v += ticks_since(s, h->start_ns);
        if (enamode(s, n) >= 2) {
            if (l != UINT64_MAX) {
                v %= l + 1;
            }
        } else if (v > l) {
            v = l;
        }
    }
    return v;
}

static void schedule(Timer64State *s, int n)
{
    Half *h = &s->h[n];
    uint64_t l = last(s, n), left;

    if (!h->running || h->base > l || l - h->base >= (1ull << 50)) {
        timer_del(h->t);        /* stopped, or no match for centuries */
        return;
    }
    left = l - h->base + 1;
    timer_mod(h->t, h->start_ns + muldiv64(left, NANOSECONDS_PER_SECOND, s->hz));
}

static void start(Timer64State *s, int n, uint64_t from)
{
    Half *h = &s->h[n];

    h->base = from;
    h->start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    h->running = enamode(s, n) != 0 && (s->tgcr & (n ? 2 : 1));
    if (wide(s) && n == 1) {
        h->running = false;
    }
    schedule(s, n);
    if (n == 0 && s->cmp_timer) {
        s->cmp_seen = from;     /* (re)started: no matches behind the new count */
        memset(s->cmp_ref, 0xff, sizeof(s->cmp_ref));
        cmp_schedule(s);
    }
}

#define TGCR_PLUSEN (1u << 4)

static bool cmp_active(Timer64State *s)
{
    return (s->tgcr & TGCR_PLUSEN) && ((s->tgcr >> 2) & 3) == 1 && s->h[0].running;
}

/* Fire every non-zero CMPn that TIM12 has passed since cmp_seen, wraps included */
static void cmp_catch_up(Timer64State *s)
{
    uint64_t c = counter(s, 0), seen = s->cmp_seen, l = last(s, 0);

    s->cmp_seen = c;
    if (!cmp_active(s) || c == seen) {
        return;
    }
    for (int i = 0; i < 8; i++) {
        uint64_t v = s->cmp[i];

        if (!v || v > l) {
            continue;
        }
        if (seen < c ? (v > seen && v <= c) : (v > seen || v <= c)) {
            thd74_debug("timer", "t64p%u CMP%d match (0x%x)", s->index, i, s->cmp[i]);
            s->cmp_ref[i] = v;
            qemu_irq_pulse(s->cmp_out[i]);
        }
    }
}

/*
 * CMPn was just written with v at count c (matches up to c delivered): is v a
 * match the count passed after the channel's previous match, within half a
 * period (see the header: a re-arm that QEMU made late)?
 */
static bool cmp_is_late(Timer64State *s, int i)
{
    uint64_t v = s->cmp[i], ref = s->cmp_ref[i], c = s->cmp_seen, l = last(s, 0);

    if (!cmp_active(s) || !v || v > l || ref > l || v == ref || l == UINT64_MAX) {
        return false;
    }
    uint64_t p = l + 1;
    uint64_t to_v = (v + p - ref) % p, to_c = (c + p - ref) % p;
    return to_v <= to_c && to_c < p / 2;
}

/*
 * Late matches are delivered CMP_LATE_GAP_NS after the write, not at once: a
 * chain that fell k intervals behind then catches up one match per gap (plus
 * the handler's own time) instead of k back-to-back interrupts, so the tasks
 * those ticks wake still get to run between them.
 */
#define CMP_LATE_GAP_NS 250000

static void cmp_late_fire(void *opaque)
{
    Timer64State *s = opaque;
    uint8_t pend = s->late_pend;

    s->late_pend = 0;
    cmp_catch_up(s);
    for (int i = 0; i < 8; i++) {
        if ((pend & (1u << i)) && cmp_is_late(s, i)) {
            thd74_debug("timer", "t64p%u CMP%d late match (0x%x, TIM12 0x%x)", s->index, i,
                        s->cmp[i], (uint32_t)s->cmp_seen);
            s->cmp_ref[i] = s->cmp[i];
            qemu_irq_pulse(s->cmp_out[i]);
        }
    }
}

static void cmp_late(Timer64State *s, int i)
{
    if (!cmp_is_late(s, i)) {
        return;
    }
    s->late_pend |= 1u << i;
    if (!timer_pending(s->late_timer)) {
        timer_mod(s->late_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CMP_LATE_GAP_NS);
    }
}

/* Deliver what is due, then arm the callback for the next non-zero CMPn match */
static void cmp_schedule(Timer64State *s)
{
    uint64_t c, l = last(s, 0), best = UINT64_MAX;

    cmp_catch_up(s);
    if (!cmp_active(s)) {
        timer_del(s->cmp_timer);
        return;
    }
    c = s->cmp_seen;
    for (int i = 0; i < 8; i++) {
        uint64_t v = s->cmp[i];

        if (!v || v > l) {
            continue;
        }
        if (v > c) {
            best = MIN(best, v - c);
        } else if (enamode(s, 0) >= 2) {
            best = MIN(best, l + 1 - c + v);    /* after the wrap */
        }
    }
    if (best == UINT64_MAX) {
        timer_del(s->cmp_timer);
        return;
    }
    /* round up: firing a hair early would find the count one tick short */
    timer_mod(s->cmp_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              muldiv64(best, NANOSECONDS_PER_SECOND, s->hz) + 1);
}

static void cmp_fire(void *opaque)
{
    cmp_schedule(opaque);
}

static void expire(void *opaque, int n)
{
    Timer64State *s = opaque;
    Half *h = &s->h[n];

    s->intctl |= n ? (1u << 17) : (1u << 1);
    thd74_debug("timer", "t64p%u.%s expired", s->index, n ? "34" : "12");
    if (((s->tgcr >> 2) & 3) == 2 && (s->wdtcr & (1u << 14))) {
        qemu_log_mask(LOG_GUEST_ERROR, "t64p%u: watchdog expired (not acted on)\n", s->index);
    }
    if (!(s->tgcr & TGCR_PLUSEN) || (s->intctl & (n ? (1u << 16) : 1u))) {
        qemu_irq_pulse(s->out[n]);
    }
    if (enamode(s, n) == 1) {
        h->base = last(s, n);
        h->running = false;
        return;
    }
    /*
     * The next period starts at this one's scheduled end, not at "now": QEMU
     * may run this callback late, and restarting from now would set the count
     * back (re-firing compares) and let the period drift.
     */
    h->start_ns += muldiv64(last(s, n) - h->base + 1, NANOSECONDS_PER_SECOND, s->hz);
    if (enamode(s, n) == 3) {
        s->prd[n] = s->rel[n];
    }
    h->base = 0;
    schedule(s, n);
    if (n == 0) {
        cmp_schedule(s);
    }
}

static void expire12(void *opaque) { expire(opaque, 0); }
static void expire34(void *opaque) { expire(opaque, 1); }

static uint64_t timer_read(void *opaque, hwaddr off, unsigned size)
{
    Timer64State *s = opaque;

    switch (off) {
    case 0x00: return 0x44720211;                 /* PID12 */
    case 0x04: return s->emumgt;
    case 0x08: return s->gpint;
    case 0x0C: return s->gpdat;
    case 0x10:
        if (wide(s)) {
            uint64_t c = counter(s, 0);
            s->tim34_latch = c >> 32;   /* TIM12 read latches TIM34 (64-bit mode) */
            return (uint32_t)c;
        }
        return (uint32_t)counter(s, 0);
    case 0x14: return wide(s) ? s->tim34_latch : (uint32_t)counter(s, 1);
    case 0x18: return s->prd[0];
    case 0x1C: return s->prd[1];
    case 0x20: return s->tcr;
    case 0x24: return s->tgcr;
    case 0x28: return s->wdtcr;
    case 0x34: return s->rel[0];
    case 0x38: return s->rel[1];
    case 0x44: return s->intctl;
    }
    if (off >= 0x60 && off < 0x80) {
        return s->cmp[(off - 0x60) >> 2];
    }
    qemu_log_mask(LOG_UNIMP, "t64p%u: read 0x%02" HWADDR_PRIx "\n", s->index, off);
    return 0;
}

static void timer_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    Timer64State *s = opaque;
    uint32_t old;

    switch (off) {
    case 0x04: s->emumgt = val; break;
    case 0x08: s->gpint = val; break;
    case 0x0C: s->gpdat = val; break;
    case 0x10:
        if (wide(s)) {
            start(s, 0, (counter(s, 0) & ~0xffffffffull) | (uint32_t)val);
        } else {
            start(s, 0, (uint32_t)val);
        }
        break;
    case 0x14:
        if (wide(s)) {
            start(s, 0, (counter(s, 0) & 0xffffffffull) | ((uint64_t)val << 32));
        } else {
            start(s, 1, (uint32_t)val);
        }
        break;
    case 0x18: case 0x1C:
        s->prd[(off - 0x18) >> 2] = val;
        thd74_debug("timer", "t64p%u PRD%s = %u", s->index, off == 0x18 ? "12" : "34", (uint32_t)val);
        for (int n = 0; n < 2; n++) {
            start(s, n, counter(s, n));
        }
        break;
    case 0x20:
        old = s->tcr;
        for (int n = 0; n < 2; n++) {
            uint64_t c = counter(s, n);
            s->tcr = val;
            if (((old ^ val) >> (n ? 22 : 6)) & 3) {
                start(s, n, c);
            }
            s->tcr = old;
        }
        s->tcr = val;
        thd74_debug("timer", "t64p%u TCR = 0x%08x TGCR = 0x%08x", s->index, s->tcr, s->tgcr);
        break;
    case 0x24:
        s->tgcr = val;
        for (int n = 0; n < 2; n++) {
            if (!(val & (n ? 2 : 1))) {
                s->h[n].base = 0;
                s->h[n].running = false;
                timer_del(s->h[n].t);
            } else {
                start(s, n, counter(s, n));
            }
        }
        cmp_schedule(s);
        break;
    case 0x28:
        s->wdtcr = (s->wdtcr & 0xffff) | (val & 0xffff);
        if ((val >> 16) == 0xDA7E && (s->wdtcr & (1u << 14))) {
            start(s, 0, 0);       /* watchdog service */
        }
        break;
    case 0x34: s->rel[0] = val; break;
    case 0x38: s->rel[1] = val; break;
    case 0x44:                      /* enables replace, status bits are w1c */
        s->intctl = (s->intctl & 0x000a000a & ~val) | (val & 0x00050005);
        break;
    case 0x60 ... 0x7C:
        cmp_catch_up(s);            /* matches due under the old value still fire */
        s->cmp[(off - 0x60) >> 2] = val;
        cmp_late(s, (off - 0x60) >> 2);
        thd74_debug("timer", "t64p%u CMP%d = 0x%x (active %d, TIM12 0x%x)", s->index,
                    (int)((off - 0x60) >> 2), (uint32_t)val, cmp_active(s), (uint32_t)counter(s, 0));
        cmp_schedule(s);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "t64p%u: write 0x%02" HWADDR_PRIx " = 0x%" PRIx64 "\n",
                      s->index, off, val);
    }
}

static const MemoryRegionOps timer_ops = {
    .read = timer_read,
    .write = timer_write,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void t64_reset(DeviceState *dev)
{
    Timer64State *s = OMAPL138_TIMER(dev);

    for (int n = 0; n < 2; n++) {
        timer_del(s->h[n].t);
        s->h[n].running = false;
        s->h[n].base = 0;
        s->prd[n] = s->rel[n] = 0;
    }
    timer_del(s->cmp_timer);
    timer_del(s->late_timer);
    s->late_pend = 0;
    memset(s->cmp, 0, sizeof(s->cmp));
    memset(s->cmp_ref, 0xff, sizeof(s->cmp_ref));
    s->cmp_seen = 0;
    s->emumgt = s->gpint = s->gpdat = s->tcr = s->tgcr = s->wdtcr = s->intctl = 0;
}

static void t64_realize(DeviceState *dev, Error **errp)
{
    Timer64State *s = OMAPL138_TIMER(dev);
    const char *hz = getenv("THD74_TIMER_HZ");

    if (hz) {
        s->hz = strtoull(hz, NULL, 0);     /* THD74_TIMER_HZ overrides every timer */
    }
    s->h[0].t = timer_new_ns(QEMU_CLOCK_VIRTUAL, expire12, s);
    s->h[1].t = timer_new_ns(QEMU_CLOCK_VIRTUAL, expire34, s);
    s->cmp_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cmp_fire, s);
    s->late_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cmp_late_fire, s);
}

static void t64_instance_init(Object *obj)
{
    Timer64State *s = OMAPL138_TIMER(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &timer_ops, s, "timer64p", 0x1000);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->out[0]);
    sysbus_init_irq(sbd, &s->out[1]);
    qdev_init_gpio_out_named(DEVICE(obj), s->cmp_out, "cmp", 8);
}

static const Property timer_props[] = {
    DEFINE_PROP_UINT32("index", Timer64State, index, 0),
    DEFINE_PROP_UINT64("clock-hz", Timer64State, hz, 24000000),
};

static void timer_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = t64_realize;
    device_class_set_legacy_reset(dc, t64_reset);
    device_class_set_props(dc, timer_props);
}

static const TypeInfo timer_info = {
    .name = TYPE_OMAPL138_TIMER,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Timer64State),
    .instance_init = t64_instance_init,
    .class_init = timer_class_init,
};

static void timer_register(void)
{
    type_register_static(&timer_info);
}

type_init(timer_register)
