/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * OMAP-L138 MMC/SD card controller (SPRUH77C chapter 27), as MMC/SD1: the
 * TH-D74's microSD slot.
 *
 * The card is QEMU's sd-card on this controller's "sd-bus" (machine option
 * -drive if=sd,file=card.img,format=raw). Without a drive the slot is empty
 * and every command that expects a response times out (MMCST0.TOUTRS), which
 * is what the firmware's boot probe needs to give up at once.
 *
 * Commands complete without delay. Data moves through a FIFO of FIFOLEV
 * bytes (MMCFIFOCTL.FIFOLEV: 0 = 32, 1 = 64): for a read the model fills it
 * from the card, sets MMCST0.DRRDY and pulses the receive DMA event; for a
 * write it sets DXRDY and pulses the transmit event, and passes the bytes to
 * the card once the FIFO holds a full level (or the rest of the transfer).
 * The EDMA3 model runs a transfer synchronously on the event; the model then
 * moves on to the next level at once, one block (BURST) per timer tick
 * (CHUNK_NS), about 100 MB/s. PIO through MMCDRR/MMCDXR gets one level per
 * tick, paced by the firmware's own accesses. DATDNE and TRNDNE mark the end of
 * the transfer.
 *
 * Response registers (tables 27-21, 27-22): a 48-bit response's 32-bit body
 * goes to MMCRSP67 and its CRC7 + end bit to MMCRSP45 bits 23-16; a 136-bit
 * response's bits 127-0 go to MMCRSP67 (high) down to MMCRSP01 (low).
 * MMCCIDX holds the response's command-index field: the command for R1/R6/R7,
 * all ones (0x3F) for R2 and R3, as on the wire.
 *
 * Outputs: MMCSD_INT (MMCST0 & MMCIM), DMA events "dma-evt" 0 = receive
 * (EDMA3_1 event 28), 1 = transmit (event 29).
 * Debug category: mmc (commands), mmcdata (FIFO and data stages).
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "hw/sd/sd.h"
#include "qemu/module.h"
#include "qom/object.h"
#include "thd74.h"

OBJECT_DECLARE_SIMPLE_TYPE(MmcsdState, OMAPL138_MMCSD)

enum {
    MMCCTL = 0x00, MMCCLK = 0x04, MMCST0 = 0x08, MMCST1 = 0x0C, MMCIM = 0x10,
    MMCTOR = 0x14, MMCTOD = 0x18, MMCBLEN = 0x1C, MMCNBLK = 0x20, MMCNBLC = 0x24,
    MMCDRR = 0x28, MMCDXR = 0x2C, MMCCMD = 0x30, MMCARGHL = 0x34,
    MMCRSP01 = 0x38, MMCRSP23 = 0x3C, MMCRSP45 = 0x40, MMCRSP67 = 0x44,
    MMCDRSP = 0x48, MMCCIDX = 0x50, SDIOCTL = 0x64, SDIOST0 = 0x68,
    SDIOIEN = 0x6C, SDIOIST = 0x70, MMCFIFOCTL = 0x74, NREGS = 0x80,
};

/* MMCST0 */
#define ST0_DATDNE  (1u << 0)
#define ST0_BSYDNE  (1u << 1)
#define ST0_RSPDNE  (1u << 2)
#define ST0_TOUTRS  (1u << 4)
#define ST0_DXRDY   (1u << 9)
#define ST0_DRRDY   (1u << 10)
#define ST0_TRNDNE  (1u << 12)

/* MMCCMD */
#define CMD_BSYEXP  (1u << 8)
#define CMD_RSPFMT(v) (((v) >> 9) & 3)
#define CMD_DTRW    (1u << 11)
#define CMD_WDATX   (1u << 13)
#define CMD_DCLR    (1u << 15)

#define CHUNK_NS    5000            /* timer tick between FIFO levels (PIO) or blocks (EDMA) */
#define START_NS    20000           /* data stage starts 20 us after the command */
#define BURST       512             /* bytes per tick when EDMA drains the FIFO at once */

struct MmcsdState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    SDBus sdbus;
    qemu_irq irq;
    qemu_irq dma[2];
    QEMUTimer *timer;
    uint32_t r[NREGS / 4];
    uint32_t st0;
    /* data stage */
    bool active, writing;
    uint32_t remaining;             /* bytes still to move between card and FIFO */
    uint32_t block_bytes;           /* bytes of the current block already moved */
    uint8_t fifo[64];
    uint32_t fifo_len, fifo_pos;
};

static void mmcsd_update(MmcsdState *s)
{
    qemu_set_irq(s->irq, (s->st0 & s->r[MMCIM >> 2]) != 0);
}

static uint8_t crc7(const uint8_t *p, size_t n)
{
    uint8_t crc = 0;

    for (size_t i = 0; i < n; i++) {
        for (int b = 7; b >= 0; b--) {
            bool in = ((p[i] >> b) & 1) ^ ((crc >> 6) & 1);
            crc = (crc << 1) & 0x7F;
            if (in) {
                crc ^= 0x09;
            }
        }
    }
    return crc;
}

static uint32_t fifo_level(MmcsdState *s)
{
    return s->r[MMCFIFOCTL >> 2] & 4 ? 64 : 32;
}

static void fifo_reset(MmcsdState *s)
{
    s->fifo_len = s->fifo_pos = 0;
}

/* Ends a data stage. The FIFO is kept: a write's first level is queued before its command. */
static void data_reset(MmcsdState *s)
{
    timer_del(s->timer);
    s->active = s->writing = false;
    s->remaining = s->block_bytes = 0;
}

static void count_blocks(MmcsdState *s, uint32_t n)
{
    uint32_t blen = s->r[MMCBLEN >> 2] & 0xFFF;

    s->block_bytes += n;
    while (blen && s->block_bytes >= blen) {
        s->block_bytes -= blen;
        if (s->r[MMCNBLC >> 2]) {
            s->r[MMCNBLC >> 2]--;
        }
    }
}

static void data_done(MmcsdState *s)
{
    thd74_debug("mmcdata", "%s done, %u blocks left", s->writing ? "write" : "read",
                s->r[MMCNBLC >> 2]);
    s->active = false;
    s->st0 |= ST0_DATDNE | ST0_TRNDNE;
    s->st0 &= ~(ST0_DRRDY | ST0_DXRDY);
    mmcsd_update(s);
}

/* Timer: the next chunk of a data stage, or its end. */
static bool write_flush(MmcsdState *s);

static void data_step(void *opaque)
{
    MmcsdState *s = opaque;

    if (!s->active) {
        return;
    }
    /*
     * EDMA serves an event synchronously, inside qemu_irq_pulse(). When it has
     * emptied (or filled) the FIFO by the time the pulse returns, go straight
     * on with the next level, up to BURST bytes per timer tick; otherwise (PIO)
     * the firmware's MMCDRR/MMCDXR accesses schedule the next tick.
     */
    for (uint32_t moved = 0; moved < BURST && s->active; ) {
        uint32_t before = s->remaining;

        if (s->writing) {
            if (write_flush(s)) {           /* a level queued before the command */
                moved += before - s->remaining;
                continue;
            }
            if (!s->remaining) {
                data_done(s);
                return;
            }
            s->st0 |= ST0_DXRDY;            /* FIFO free for the next level: ask for it */
            mmcsd_update(s);
            qemu_irq_pulse(s->dma[1]);
        } else {
            if (s->fifo_pos < s->fifo_len) {
                return;                     /* firmware has not emptied the FIFO yet */
            }
            if (!s->remaining) {
                data_done(s);
                return;
            }
            s->fifo_len = MIN(fifo_level(s), s->remaining);
            s->fifo_pos = 0;
            sdbus_read_data(&s->sdbus, s->fifo, s->fifo_len);
            s->remaining -= s->fifo_len;
            count_blocks(s, s->fifo_len);
            s->st0 |= ST0_DRRDY;
            mmcsd_update(s);
            qemu_irq_pulse(s->dma[0]);
            if (s->fifo_pos < s->fifo_len) {
                return;                     /* PIO: wait for the firmware */
            }
        }
        if (s->remaining == before) {
            return;                         /* nothing moved: wait for the firmware */
        }
        moved += before - s->remaining;
    }
}

static void schedule(MmcsdState *s, int64_t ns)
{
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ns);
}

static uint32_t drr_read(MmcsdState *s, unsigned size)
{
    uint32_t v = 0;

    for (unsigned i = 0; i < size; i++) {
        if (s->fifo_pos < s->fifo_len) {
            v |= (uint32_t)s->fifo[s->fifo_pos++] << (8 * i);
        }
    }
    if (s->active && !s->writing && s->fifo_pos >= s->fifo_len) {
        s->st0 &= ~ST0_DRRDY;
        mmcsd_update(s);
        schedule(s, s->remaining ? CHUNK_NS : 1000);
    }
    return v;
}

/*
 * During a write, pass one level (or the rest of the transfer) from the FIFO
 * to the card once the FIFO holds it, and schedule the next request.
 */
static bool write_flush(MmcsdState *s)
{
    uint32_t want = MIN(fifo_level(s), s->remaining);

    if (!s->active || !s->writing || !want || s->fifo_len < want) {
        return false;
    }
    sdbus_write_data(&s->sdbus, s->fifo, want);
    s->remaining -= want;
    count_blocks(s, want);
    s->fifo_len -= want;
    memmove(s->fifo, s->fifo + want, s->fifo_len);
    s->st0 &= ~ST0_DXRDY;
    mmcsd_update(s);
    schedule(s, s->remaining ? CHUNK_NS : 1000);
    return true;
}

static void dxr_write(MmcsdState *s, uint32_t v, unsigned size)
{
    if (!(s->r[MMCFIFOCTL >> 2] & 2)) {
        thd74_debug("mmcdata", "MMCDXR write 0x%08x with the FIFO set to receive", v);
        return;
    }
    /* Outside a data stage this queues data for the next write command (SPRUH77C 27.3.2, step 11). */
    for (unsigned i = 0; i < size && s->fifo_len < sizeof(s->fifo); i++) {
        s->fifo[s->fifo_len++] = v >> (8 * i);
    }
    write_flush(s);
}

static void do_command(MmcsdState *s, uint32_t cmd)
{
    SDRequest req = { .cmd = cmd & 0x3F, .arg = s->r[MMCARGHL >> 2] };
    uint8_t rsp[16];
    size_t len;
    unsigned fmt = CMD_RSPFMT(cmd);

    if (cmd & CMD_DCLR) {
        data_reset(s);
    }
    len = sdbus_do_command(&s->sdbus, &req, rsp, sizeof(rsp));
    s->r[MMCCIDX >> 2] = fmt >= 2 ? 0x3F : req.cmd;
    if (fmt && !len) {
        thd74_debug("mmc", "CMD%u arg 0x%08x: no response (time-out)", req.cmd, req.arg);
        s->st0 |= ST0_TOUTRS;
        mmcsd_update(s);
        return;
    }
    if (len == 16) {
        for (int i = 0; i < 4; i++) {
            s->r[(MMCRSP67 >> 2) - i] = ldl_be_p(rsp + 4 * i);
        }
    } else if (len == 4) {
        uint8_t frame[5] = { req.cmd };
        uint8_t end;

        memcpy(frame + 1, rsp, 4);
        end = fmt == 3 ? 0xFF : (crc7(frame, 5) << 1) | 1;     /* R3 has no CRC */
        s->r[MMCRSP67 >> 2] = ldl_be_p(rsp);
        s->r[MMCRSP45 >> 2] = end << 16;
    }
    thd74_debug("mmc", "CMD%u arg 0x%08x -> %zu bytes%s%08x", req.cmd, req.arg, len,
                len ? " 0x" : "", len ? s->r[MMCRSP67 >> 2] : 0);
    s->st0 |= ST0_RSPDNE | (cmd & CMD_BSYEXP ? ST0_BSYDNE : 0);
    if (cmd & CMD_WDATX) {
        uint32_t blen = s->r[MMCBLEN >> 2] & 0xFFF;
        uint32_t nblk = s->r[MMCNBLK >> 2] & 0xFFFF;

        data_reset(s);
        s->active = true;
        s->writing = cmd & CMD_DTRW;
        if (!s->writing) {
            fifo_reset(s);
        }
        s->remaining = blen * nblk;
        s->r[MMCNBLC >> 2] = nblk;
        thd74_debug("mmcdata", "%s %u x %u bytes, FIFO level %u", s->writing ? "write" : "read",
                    nblk, blen, fifo_level(s));
        schedule(s, START_NS);
    }
    mmcsd_update(s);
}

static uint64_t mmcsd_read(void *opaque, hwaddr off, unsigned size)
{
    MmcsdState *s = opaque;
    uint32_t v;

    switch (off & ~3) {
    case MMCST0:
        v = s->st0;
        s->st0 &= ~(ST0_DATDNE | ST0_BSYDNE | ST0_RSPDNE | ST0_TOUTRS | ST0_TRNDNE | 0xE8);
        mmcsd_update(s);
        break;
    case MMCST1: {
        bool empty = s->fifo_pos >= s->fifo_len;

        v = (s->r[MMCCLK >> 2] & 0x100 ? 0 : 0x02)          /* CLKSTP */
            | (empty ? 0x24 : 0)                              /* FIFOEMP, DXEMP */
            | (!s->writing && !empty ? 0x08 : 0)              /* DRFUL */
            | (sdbus_get_inserted(&s->sdbus) ? 0x10 : 0);     /* DAT3ST */
        break;
    }
    case MMCDRR:
        return drr_read(s, size);
    default:
        v = off < NREGS ? s->r[off >> 2] : 0;
        break;
    }
    thd74_debug("mmcreg", "rd 0x%02" HWADDR_PRIx " = 0x%08x", off, v);
    return v;
}

static void mmcsd_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    MmcsdState *s = opaque;

    thd74_debug("mmcreg", "wr 0x%02" HWADDR_PRIx " = 0x%08" PRIx64, off, val);
    switch (off & ~3) {
    case MMCCTL:
        s->r[MMCCTL >> 2] = val;
        if (val & 3) {                                       /* DATRST / CMDRST */
            data_reset(s);
            fifo_reset(s);
            s->st0 = 0;
            mmcsd_update(s);
        }
        break;
    case MMCST0:
    case MMCST1:
    case MMCNBLC:
    case MMCDRR:
        break;
    case MMCDXR:
        dxr_write(s, val, size);
        break;
    case MMCIM:
        s->r[MMCIM >> 2] = val;
        mmcsd_update(s);
        break;
    case MMCCMD:
        s->r[MMCCMD >> 2] = val;
        do_command(s, val);
        break;
    case MMCFIFOCTL:
        s->r[MMCFIFOCTL >> 2] = val & ~1;
        if (val & 1) {                                       /* FIFORST */
            fifo_reset(s);
        }
        break;
    default:
        if (off < NREGS) {
            s->r[off >> 2] = val;
        }
        break;
    }
}

static const MemoryRegionOps mmcsd_ops = {
    .read = mmcsd_read,
    .write = mmcsd_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void mmcsd_reset(DeviceState *dev)
{
    MmcsdState *s = OMAPL138_MMCSD(dev);

    data_reset(s);
    fifo_reset(s);
    memset(s->r, 0, sizeof(s->r));
    s->r[MMCTOR >> 2] = 0x1FFF;     /* reset values (table 27-11, 27-12) */
    s->r[MMCTOD >> 2] = 0xFFFF;
    s->st0 = 0;
    mmcsd_update(s);
}

static void mmcsd_init(Object *obj)
{
    MmcsdState *s = OMAPL138_MMCSD(obj);

    memory_region_init_io(&s->iomem, obj, &mmcsd_ops, s, "omapl138-mmcsd", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), s->dma, "dma-evt", 2);
    qbus_init(&s->sdbus, sizeof(s->sdbus), TYPE_SD_BUS, DEVICE(obj), "sd-bus");
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, data_step, s);
}

static void mmcsd_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_legacy_reset(dc, mmcsd_reset);
}

static const TypeInfo mmcsd_info = {
    .name = TYPE_OMAPL138_MMCSD,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(MmcsdState),
    .instance_init = mmcsd_init,
    .class_init = mmcsd_class_init,
};

static void mmcsd_register(void)
{
    type_register_static(&mmcsd_info);
}

type_init(mmcsd_register)
