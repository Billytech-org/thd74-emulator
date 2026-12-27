/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * TH-D74 DSP stand-in.
 *
 * QEMU cannot run the OMAP-L138's C674x DSP. The ARM firmware boots it and
 * then talks to it through two mailboxes in shared RAM and the SYSCFG0 CHIPSIG
 * interrupts. This device plays the DSP's side of that protocol, as far as the
 * ARM needs it (protocol read from the V1.11 DSP driver, 0xC00A6800-0xC00A7000):
 *
 *   CHIPSIG (0x01C14174, write 1 to set) / CHIPSIG_CLR (0x01C14178): bit n
 *   raises SYSCFG_CHIPINTn = AINTC 28 + n (SPRUH77C 11.5.20/21). The ARM uses
 *   CHIPINT1 ("DSP took the ARM's message") and CHIPINT2 ("message from the
 *   DSP"), and raises CHIPSIG3 to interrupt the DSP.
 *
 *   Mailbox header word (ARM->DSP at 0x80000000, DSP->ARM at 0x80000080):
 *     [3:0] type  [7] valid  [15:8] command  [23:16] sequence  [31:24] length
 *   followed by the payload (at +4). The receiver clears "valid" when done.
 *
 *   0x8000010C..0x8000011B: DSP status block; byte 0x0C = 1 means "DSP boot
 *   failed" (the ARM then resets and reloads the DSP, up to five times).
 *
 * Releasing the DSP's local reset (PSC0 MDCTL15.LRST 0 -> 1; the PSC model
 * calls thd74_dsp_set_reset) "boots" the DSP: after a short delay it posts the
 * ready message, type 0 command 0x80 with a zero payload, which the system
 * task (15) waits for before it acknowledges its start message.
 *
 * DV (D-STAR) receive, as the ARM sees it (V1.11): each band has a block in
 * shared RAM, band A at 0x80000C00 and band B at 0x80001000. Byte +0 is the
 * band's mode (0 FM, 2 DV), +0x10 the received 41-byte radio header (flags,
 * RPT2, RPT1, UR, MY, suffix, CRC), +0x39 the 20-character message. The DSP
 * reports on the band's message type (4 = A, 5 = B): 0xA0 [01] signal present
 * (S-meter), 0xA4 [n] DV event n (0 header received: the radio shows the
 * caller; 1 message received), 0xA1 signal gone. The DV transmit header
 * (39 bytes; the DSP adds the CRC) is at 0x80000644.
 *
 * The "chardev" property takes DV reports as text lines from a program that
 * plays the DSP's receiver (emu/frank: FRANKEN-Verter decoding a recording):
 *     busy [BAND]                 signal present
 *     header [BAND] HEX           39 header bytes (no CRC), then "header received"
 *     message [BAND] TEXT         up to 20 characters, then "message received"
 *     end [BAND]                  signal gone
 *     post TYPE,CMD[,HEX]  /  poke ADDR,HEX      (as the QOM properties below)
 * BAND is a or b; without it the report goes to the band that is in DV mode.
 * Each line is answered "ok ..." or "err ...". Example:
 *     -chardev socket,id=dv,host=127.0.0.1,port=5590,server=on,wait=off \
 *     -global thd74-dsp.chardev=dv
 *
 * With -global thd74-dsp.sim=on the stand-in steps aside and the real DSP
 * program runs instead, on the C674x simulator (c674x.c) with the DSP
 * subsystem's interrupt controller, EDMA3 region and McASP0 (c6x_dsp.c). It
 * starts when the ARM releases the local reset, at the boot address in SYSCFG0
 * HOST1CFG, on the same L2, shared RAM and DDR the ARM sees, and runs at
 * 288 MHz against QEMU_CLOCK_VIRTUAL. Its CHIPSIG writes come here; the ARM's
 * CHIPSIG3 becomes DSP event 67. THD74_DEBUG=dsp logs the DSP's load (time
 * outside IDLE) every simulated second; qom-get /machine/dsp stats shows it.
 * -global thd74-dsp.sim-cache=on also counts L1P/L1D misses and adds a stall
 * estimate to the report (penalties assumed in c6x_dsp.h, not measured).
 * -global thd74-dsp.overlay=FILE loads the allocated sections of the ELF file FILE
 * over the DSP's memory each time the ARM releases the DSP from reset, after the
 * ARM has loaded the DSP program (c6x_dsp_overlay). Code patched in this way, such
 * as a module that is not part of this program, stays a separate file read at run
 * time. A bad file is reported and the DSP runs without it.
 * qom-set /machine/dsp audio-in FILE plays FILE (s16le mono, 48 kHz) into
 * McASP0 receive serializer audio-in-ser, TDM slot audio-in-slot, shifted
 * left by audio-in-shift (default: the top 16 bits of the 32-bit slot);
 * everything else the DSP receives is silence. AXR0 slot 0 is band A's FM
 * detector output, slot 1 (going by the code that reads it) band B's; the
 * defaults feed band A. The DSP's D-STAR receiver stays idle until the band's
 * noise reading, ADC CH6 (A) or CH7 (B), which the ARM copies into band word
 * +0x130, is at or below the squelch threshold: `qom-set /machine/adc ch6
 * 0x20` opens band A. Test signal: emu/dstar_gen.py.
 * qom-set /machine/dsp audio-out FILE records every McASP0 transmit word
 * (s32le, 48 kHz frames of 4: first serializer slots 0 and 1, second
 * serializer slots 0 and 1, each word under the slot it plays in); an empty
 * string stops. AXR1 slot 0 is the speaker, AXR1 slot 1 the transmit
 * modulation, AXR14 slot 0 the Bluetooth headset (emu/audio_out.py).
 * If FILE is a FIFO, audio-out streams instead (emu/panel/panel.py): the FIFO
 * must already have a reader, writes never block, and blocks of 64 frames are
 * dropped while the reader is behind. Likewise an audio-in FIFO is read as data
 * arrives (a live microphone) and plays silence while it is empty.
 * FILE = tcp:HOST:PORT (an IPv4 address, e.g. tcp:127.0.0.1:50123) streams the
 * same way over a TCP connection the DSP opens to a listener that must already be
 * there: the portable transport, and the only one on Windows, which has no FIFOs.
 * A block the socket cannot take whole is finished before the next one is sent,
 * so the 16-byte frames stay aligned; while it is still pending, new blocks are
 * dropped. audio-in over TCP keeps a small receive buffer (~85 ms) so a live
 * microphone cannot queue up latency.
 * -global thd74-dsp.audio-out-gate=on zeroes channel 0 (the speaker) while the
 * radio's speaker gate (AFBS/SPMI GPIOs, thd74.c gpio_speaker) is shut, so a
 * recording holds what the loudspeaker would play.
 * qom-set /machine/dsp watch ADDR+LEN[@PC+LEN] (hex) counts DSP loads and stores
 * in a range by PC, optionally only from code in a PC range (dsp debug log, every
 * DSP second).
 * qom-set /machine/dsp probe PC+N[@ADDR] logs registers (and the words at A4,
 * B4, A6, B6, and ADDR if given) the next N times the DSP reaches PC.
 *
 * qom-set /machine/dsp profile FILE starts a PC profile of the busy cycles
 * (32-byte blocks, busiest first), rewritten to FILE every DSP second.
 *
 * THD74_DSP_REC=FILE (environment) records everything the DSP receives, for a
 * deterministic replay with emu/c6x/dsprun -r (see "Input recording" below).
 *
 * Stand-in mode: ARM->DSP messages are logged (THD74_DEBUG=dsp), consumed and acknowledged.
 * Most are settings and need nothing more. Requests whose completion the ARM
 * tracks get the reply its handler table (0xC011EA40) expects, command | 0x80,
 * after a delay (see dsp_rules). Bulk data travels in shared-RAM blocks the
 * ARM writes before the command (e.g. a sound descriptor at 0x80000480).
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "chardev/char-fe.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/thread.h"
#include "qemu/main-loop.h"
#include "qemu/lockable.h"
#include "qemu/atomic.h"
#include "qemu/rcu.h"
#include "qom/object.h"
#include "system/address-spaces.h"
#include "thd74.h"
#include "c6x_dsp.h"

/*
 * Live audio streams (emu/panel): a POSIX FIFO, or (everywhere, and the only way on
 * Windows) a TCP connection named tcp:HOST:PORT. Windows has no FIFOs; there a path that
 * is not tcp: names an ordinary file (record, play back).
 */
#ifdef _WIN32
#define THD74_IS_FIFO(mode) 0
#ifndef O_NONBLOCK
#define O_NONBLOCK 0
#endif
#else
#define THD74_IS_FIFO(mode) S_ISFIFO(mode)
#endif
#include "qemu/sockets.h"
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/*
 * "tcp:A.B.C.D:PORT" -> a connected, non-blocking TCP socket (-1 if the name is not
 * tcp:, -2 if it is and the connection failed). rcvbuf > 0 limits the receive buffer.
 */
static int stream_tcp_open(const char *path, int rcvbuf)
{
    g_autofree char *host = NULL;
    const char *colon;
    struct sockaddr_in sa = { .sin_family = AF_INET };
    unsigned long port;
    char *end;
    int fd;

    if (!g_str_has_prefix(path, "tcp:")) {
        return -1;
    }
    colon = strrchr(path + 4, ':');
    if (!colon) {
        return -2;
    }
    host = g_strndup(path + 4, colon - (path + 4));
    port = strtoul(colon + 1, &end, 10);
    if (*end || port == 0 || port > 65535 || !inet_aton(host, &sa.sin_addr)) {
        return -2;
    }
    sa.sin_port = htons(port);
    fd = qemu_socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -2;
    }
    if (rcvbuf > 0) {
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    }
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
        !qemu_set_blocking(fd, false, NULL)) {
        close(fd);
        return -2;
    }
    socket_set_nodelay(fd);
    return fd;
}

OBJECT_DECLARE_SIMPLE_TYPE(DspState, THD74_DSP)

#define DSP_HZ        288000000ull
#define HOST1CFG      0x01C14044u       /* SYSCFG0: DSP boot address */
#define CHIPSIG_ADDR  0x01C14174u

#define MBOX_TO_DSP   (THD74_SHRAM_BASE + 0x00)
#define MBOX_TO_ARM   (THD74_SHRAM_BASE + 0x80)
#define DSP_STATUS    (THD74_SHRAM_BASE + 0x10C)
#define MBOX_VALID    0x80u
#define MBOX_PAYLOAD  0x7C          /* bytes after the header word */
#define QLEN          8
#define BOOT_DELAY_NS (2 * SCALE_MS)
#define POLL_NS       (1 * SCALE_MS)
/*
 * The DSP's reaction time to CHIPSIG3. It must not be zero: the ARM sends
 * straight away while the mailbox is free and queues otherwise, and every
 * CHIPINT1 posts a message from a 10-block pool. With an instant answer a
 * burst of sends floods task 15 before it runs, the pool runs dry and the
 * firmware's RTOS error check resets the chip.
 */
#define ACK_NS        (2 * SCALE_MS)

typedef struct {
    int64_t due;                /* QEMU_CLOCK_VIRTUAL ns */
    uint8_t type, cmd, len;
    uint8_t data[MBOX_PAYLOAD];
} DspMsg;

/*
 * Requests that need an answer, read from the ARM's reply handlers. The ARM
 * keeps an "operation pending" bit (mask at 0xC235DE7C) until the reply comes;
 * task 13 clears it via 0xC00942C0 (reply 0x90 -> operation 2, 0x96 -> 7).
 */
static const struct {
    uint8_t type, cmd;          /* ARM request */
    bool if_arg;                /* only when the request's first byte is non-zero */
    uint8_t rcmd, rlen, rval;   /* reply: command, length, first byte */
    uint16_t ms;                /* how long the DSP takes */
    const char *what;
} dsp_rules[] = {
    /*
     * 0x10 [1] starts the sound described at 0x80000480, 0x10 [0] stops it. The
     * DSP reports the end of a started sound; the ARM's clean-up then sends the
     * stop, which must not be answered (that would end "operation 2" again).
     */
    { 1, 0x10, true,  0x90, 1, 0, 150, "sound finished" },
    { 1, 0x16, false, 0x96, 1, 0, 150, "operation 7 finished" },
    /*
     * Task 13 posts 0xF30001 to task 15 before SD-card work; task 15 sets byte
     * 0x8000012C = 1, sends type 0 0x10 and defers its queue (array 0xC235D1E8)
     * until this reply (handler 0xC0093CCC flushes it). Unanswered, every later
     * post takes a pool-13 block that never comes back, task 13 blocks in the
     * allocator and the software watchdog resets the radio about a minute on.
     * The real DSP program answers 0x90 [00] in about 5 ms (chapter 29).
     */
    { 0, 0x10, false, 0x90, 1, 0, 5, "card-work pause acknowledged" },
};

struct DspState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq chipint[4];
    QEMUTimer *timer;
    uint32_t chipsig, signalled;
    bool running;
    uint8_t seq;
    int64_t ack_due;            /* when the DSP takes the ARM's message, or -1 */
    DspMsg q[QLEN];             /* replies, sorted by due time */
    unsigned qcount;
    CharFrontend chr;           /* DV reports from a receiver program */
    char line[256];
    int llen;

    /* sim=on: the DSP program on the C674x simulator */
    bool sim;
    C6xDsp *core;
    QemuThread sim_thr;
    QemuSemaphore sim_sem;      /* wakes the DSP thread */
    QemuMutex sim_lock;         /* stats */
    int sim_req;                /* 1 reset released, 2 held (to the thread) */
    uint32_t sim_entry;
    uint32_t sim_inbox;         /* INBOX_* events for the DSP */
    int64_t sim_t0;             /* virtual ns at DSP cycle 0 (thread) */
    int64_t sim_lag_ns;         /* DSP time given up when too slow */
    uint64_t rep_cycle, rep_idle, rep_ints;
    char stats[400];
    bool sim_cache;             /* count L1 misses, report a stall estimate */
    char *overlay;              /* ELF file loaded over the DSP program at each reset release */
    uint8_t *ov_img;
    gsize ov_len;
    /* audio-in: s16le mono 48 kHz played into one McASP0 serializer and slot */
    char *ain_path;             /* sim_lock */
    int ain_req;                /* 1: (re)load ain_path (to the thread) */
    /* audio-out: every McASP0 transmit word, s32le, frames of {ser0 s0, ser0 s1, ser1 s0, ser1 s1} */
    char *aout_path;            /* sim_lock */
    int aout_req;               /* 1: (re)open aout_path (to the thread) */
    FILE *aout;                 /* thread only */
    int32_t aout_frame[4];
    uint64_t aout_frames;
    bool aout_gate;             /* property: zero the speaker channel while the speaker gate is shut */
    bool aout_stream;           /* thread only: aout_fd is a FIFO or socket, written without blocking */
    bool aout_sock;             /* thread only: aout_fd is a TCP socket (send, not write) */
    int aout_fd;
    size_t aout_pend;           /* socket: bytes of the last block still to send (aout_buf tail) */
    size_t aout_poff;
    uint8_t aout_pbuf[64 * 16];
    uint8_t aout_buf[64 * 16];  /* 64 frames (1.3 ms): one atomic pipe write */
    size_t aout_bn;
    uint64_t aout_dropped;      /* frames dropped because the FIFO reader was behind */
    bool ain_stream;            /* thread only: ain_fd is a FIFO or socket read as it arrives (live mic) */
    bool ain_sock;              /* thread only: ain_fd is a TCP socket (recv, not read) */
    int ain_fd;
    uint8_t ain_buf[4096];
    size_t ain_bn, ain_bp;
    int ain_idle;               /* samples to play as silence before trying an empty FIFO again */
    uint8_t ain_ser, ain_slot;
    int ain_shift;
    int16_t *ain;               /* thread only */
    size_t ain_n, ain_pos;
    C6xCacheSim *rep_cache;     /* miss counts at the last report */
    char *prof_path;            /* PC profile file (sim_lock), rewritten every DSP second */
    int prof_req;               /* 1 start, 2 stop (to the thread) */
    /* watch: loads and stores in [lo, lo+len) by PC, reported every DSP second */
    uint32_t watch_new[4];      /* {lo, len, pc lo, pc len} (sim_lock); watch_req 1 = apply */
    uint32_t watch_pc_lo, watch_pc_len; /* thread: only accesses by code in this range */
    int watch_req;
    struct { uint32_t pc, off; bool ld; uint32_t n; } watch_tab[1024]; /* thread */
    int watch_n;
    /* probe: registers and the words they point to, at a PC, for the next hits */
    uint32_t probe_new[3];      /* {pc, hits, addr} (sim_lock); probe_req 1 = apply */
    int probe_req;
    uint32_t probe_left;        /* thread */
    uint32_t probe_addr;        /* thread: extra address to dump, 0 = none */
    /* THD74_DSP_REC=FILE: record the DSP's inputs for emu/c6x/dsprun -r (thread only) */
    FILE *rec;
    uint8_t *rec_shadow[2];
    struct { uint32_t a, v; } rec_x[64];
    int rec_nx;
};

#define BAND_BLOCK(b)   (THD74_SHRAM_BASE + ((b) ? 0x1000 : 0xC00))
#define DV_MODE         2

static uint32_t rd32(hwaddr a)
{
    uint32_t v = 0;

    address_space_read(&address_space_memory, a, MEMTXATTRS_UNSPECIFIED, &v, 4);
    return le32_to_cpu(v);
}

static void wr32(hwaddr a, uint32_t v)
{
    v = cpu_to_le32(v);
    address_space_write(&address_space_memory, a, MEMTXATTRS_UNSPECIFIED, &v, 4);
}

/*
 * A CHIPSIG bit going 0 -> 1 pulses its CHIPINT line. The AINTC latches system
 * interrupts as events (Linux drives cp_intc with handle_edge_irq), and the
 * firmware's dispatcher clears SICR before the handler clears CHIPSIG, so a
 * level that stayed high would run every mailbox handler twice.
 */
static void dsp_update(DspState *s)
{
    uint32_t rising = s->chipsig & ~s->signalled;

    for (int n = 0; n < 4; n++) {
        if (rising & (1u << n)) {
            qemu_irq_pulse(s->chipint[n]);
        }
    }
    s->signalled = s->chipsig;
}

static int64_t now_ns(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

/* Arm the timer for the next thing to do: take the ARM's message, or post a reply */
static void dsp_rearm(DspState *s)
{
    int64_t next = s->ack_due;

    if (s->qcount) {
        int64_t q = MAX(s->q[0].due, now_ns() + POLL_NS / 4);
        next = next < 0 ? q : MIN(next, q);
    }
    if (next < 0) {
        timer_del(s->timer);
    } else {
        timer_mod(s->timer, next);
    }
}

static void dsp_queue(DspState *s, int64_t delay_ns, uint8_t type, uint8_t cmd,
                      const void *data, uint8_t len)
{
    DspMsg *m;
    unsigned i;
    int64_t due = now_ns() + delay_ns;

    if (s->qcount == QLEN) {
        qemu_log_mask(LOG_GUEST_ERROR, "thd74-dsp: reply queue full\n");
        return;
    }
    for (i = s->qcount; i > 0 && s->q[i - 1].due > due; i--) {
        s->q[i] = s->q[i - 1];
    }
    s->qcount++;
    m = &s->q[i];
    m->due = due;
    m->type = type;
    m->cmd = cmd;
    m->len = MIN(len, MBOX_PAYLOAD);
    memset(m->data, 0, sizeof(m->data));
    if (data) {
        memcpy(m->data, data, m->len);
    }
}

/* ARM->DSP: take the ARM's message, if any, acknowledge it on CHIPINT1, answer it */
static void dsp_receive(DspState *s)
{
    uint32_t h = rd32(MBOX_TO_DSP);
    uint8_t type = h & 0xF, cmd = (h >> 8) & 0xFF, len = MIN(h >> 24, MBOX_PAYLOAD);
    uint8_t buf[MBOX_PAYLOAD];

    if (!(h & MBOX_VALID)) {
        return;
    }
    address_space_read(&address_space_memory, MBOX_TO_DSP + 4, MEMTXATTRS_UNSPECIFIED, buf, len);
    if (thd74_debug_on("dsp")) {
        g_autoptr(GString) hex = g_string_new("");

        for (int i = 0; i < len; i++) {
            g_string_append_printf(hex, " %02x", buf[i]);
        }
        thd74_debug("dsp", "ARM->DSP type %u cmd 0x%02x seq %u len %u:%s",
                    type, cmd, (h >> 16) & 0xFF, h >> 24, hex->str);
    }
    wr32(MBOX_TO_DSP, h & ~MBOX_VALID);
    s->chipsig |= 1u << 1;

    for (unsigned i = 0; i < ARRAY_SIZE(dsp_rules); i++) {
        if (dsp_rules[i].type == type && dsp_rules[i].cmd == cmd &&
            (!dsp_rules[i].if_arg || (len && buf[0]))) {
            uint8_t r[4] = { dsp_rules[i].rval };

            thd74_debug("dsp", "  -> reply cmd 0x%02x in %u ms (%s)", dsp_rules[i].rcmd,
                        dsp_rules[i].ms, dsp_rules[i].what);
            dsp_queue(s, dsp_rules[i].ms * SCALE_MS, type, dsp_rules[i].rcmd, r,
                      dsp_rules[i].rlen);
        }
    }
}

/* DSP->ARM: post the next queued message once the ARM has read the last one */
static void dsp_send(DspState *s)
{
    DspMsg *m;

    if (!s->qcount || s->q[0].due > now_ns() || (rd32(MBOX_TO_ARM) & MBOX_VALID)) {
        return;
    }
    m = &s->q[0];
    address_space_write(&address_space_memory, MBOX_TO_ARM + 4, MEMTXATTRS_UNSPECIFIED,
                        m->data, m->len);
    wr32(MBOX_TO_ARM, (m->type & 0xF) | MBOX_VALID | m->cmd << 8 | s->seq << 16 |
                      (uint32_t)m->len << 24);
    thd74_debug("dsp", "DSP->ARM type %u cmd 0x%02x seq %u len %u", m->type, m->cmd, s->seq, m->len);
    s->seq++;
    s->chipsig |= 1u << 2;
    memmove(&s->q[0], &s->q[1], --s->qcount * sizeof(s->q[0]));
}

static void dsp_tick(void *opaque)
{
    DspState *s = opaque;

    if (!s->running) {
        return;
    }
    if (s->ack_due >= 0 && s->ack_due <= now_ns()) {
        s->ack_due = -1;
        dsp_receive(s);
    }
    dsp_send(s);
    dsp_update(s);
    dsp_rearm(s);
}

/* ---- sim=on: the DSP program on the C674x simulator ----
 *
 * The core runs in its own thread, paced against QEMU_CLOCK_VIRTUAL (it
 * sleeps when ahead; when the simulator is slower than real time, DSP time
 * falls behind and the lag is reported). It reaches L2, shared RAM and DDR
 * through host pointers without the BQL, as concurrently as the real chip.
 * It takes the BQL for everything else it touches (GPIO, SYSCFG, CHIPSIG).
 * The ARM's CHIPSIG bits reach it through an atomic inbox, and reset/hold
 * requests are carried out by the thread itself, so the vCPU never waits on it.
 */

#define SIM_CHUNK  (DSP_HZ / 4000)      /* 0.25 ms of DSP time between checks */
#define SIM_LAG_NS (100 * SCALE_MS)     /* behind by more: give the time up */
#define INBOX_CHIPINT2 1u
#define INBOX_CHIPINT3 2u
#define INBOX_NMI      4u

static void sim_mbox_log(C6xDsp *core, const char *dir, hwaddr a)
{
    uint8_t buf[MBOX_PAYLOAD];
    uint32_t h = rd32(a);
    unsigned len = MIN(h >> 24, MBOX_PAYLOAD);
    g_autoptr(GString) hex = g_string_new("");

    if (!(h & MBOX_VALID) || !thd74_debug_on("dsp")) {
        return;
    }
    address_space_read(&address_space_memory, a + 4, MEMTXATTRS_UNSPECIFIED, buf, len);
    for (unsigned i = 0; i < len; i++) {
        g_string_append_printf(hex, " %02x", buf[i]);
    }
    thd74_debug("dsp", "[DSP cycle %" PRIu64 "] %s type %u cmd 0x%02x seq %u len %u:%s",
                core ? core->cpu.cycle : 0, dir, h & 0xF,
                (h >> 8) & 0xFF, (h >> 16) & 0xFF, h >> 24, hex->str);
}

/*
 * CHIPSIG bits set by either side (BQL held). Every write of 1 to bit 2, 3 or
 * 4 is a DSP event, not only a 0 -> 1 change: neither program ever clears
 * CHIPSIG3 (the DSP's mailbox handler at 0x80002AA0 only pulses CHIPSIG1 and
 * the ARM only clears bits 1 and 2), yet the ARM sends message after message
 * by writing CHIPSIG3 = 1. (Inferred from both programs; SPRUH77C 11.5.20
 * says only that writing 1 "sets the interrupt".)
 */
#ifdef THD7X_LITE
/* THD7X_DSP_SPLIT_MS experiment (see thd74_dsp_lite_poll) */
static struct {
    int ms;
    bool dirty;                 /* a CHIPSIG event since the last merge */
    uint64_t last;              /* DSP cycle of the last merge */
    uint8_t *arm[2], *dsp[2], *shadow[2];
    uint64_t merges, bytes_arm, bytes_dsp, conflicts, outside;
    struct { uint32_t page; uint64_t rd, wr; } pages[16];   /* outside accesses by 64 KiB page */
} split;

static void split_outside(uint32_t a, bool wr)
{
    int i;
    split.outside++;
    for (i = 0; i < 16 && split.pages[i].page && split.pages[i].page != (a >> 16); i++) {
    }
    if (i < 16) {
        split.pages[i].page = a >> 16;
        if (wr) {
            split.pages[i].wr++;
        } else {
            split.pages[i].rd++;
        }
    }
}
#endif

static void sim_chipsig(DspState *s, uint32_t val, bool from_dsp)
{
    uint32_t rise = val & 0x1F, in = 0;

    thd74_debug("dspsig", "%s sets CHIPSIG %02x (was %02x)", from_dsp ? "DSP" : "ARM",
                val & 0x1F, s->chipsig);

    s->chipsig |= val & 0x1F;
#ifdef THD7X_LITE
    split.dirty = true;
#endif
    if (rise & (1u << 2)) {
        sim_mbox_log(s->core, "DSP->ARM", MBOX_TO_ARM);
        in |= INBOX_CHIPINT2;
    }
    if (rise & (1u << 3)) {
        sim_mbox_log(s->core, "ARM->DSP", MBOX_TO_DSP);
        in |= INBOX_CHIPINT3;
    }
    if (rise & (1u << 4)) {
        in |= INBOX_NMI;
    }
    if (in) {
        qatomic_or(&s->sim_inbox, in);
        if (!from_dsp) {
            qemu_sem_post(&s->sim_sem);
        }
    }
    dsp_update(s);
}

/*
 * Input recording for a deterministic replay in emu/c6x/dsprun (-r), so the
 * simulator can be benchmarked on a real workload (a D-STAR call) without
 * QEMU. THD74_DSP_REC=FILE writes, from the DSP thread, records of
 * {u8 type, u64 DSP cycle, payload}:
 *   'R' reset: u32 entry, then L2 (256 KiB), shared RAM (128 KiB) and the DDR
 *       window 0xC2000000 (640 KiB, the DSP program's .ddr) as they are now
 *   'H' held in reset
 *   'M' memory changed since the last check (ARM or DSP): u32 addr, u32 len, bytes;
 *       shared RAM and the DDR window are compared before every run chunk
 *   'E' CHIPSIG events delivered to the DSP: u32 INBOX_* bits
 *   'X' a device read returned a new value for its address: u32 addr, size, value
 *   'A' audio-in started (u8 1, u8 ser, u8 slot, u8 shift) or stopped (u8 0, ...)
 *   'O' audio-out started (u8 1) or stopped (u8 0)
 */
static const struct { uint32_t base, size; } rec_win[2] = {
    { THD74_SHRAM_BASE, 0x20000 }, { 0xC2000000u, 0xA0000 },
};

static void rec_head(DspState *s, char type)
{
    uint64_t cyc = s->core->cpu.cycle;

    fputc(type, s->rec);
    fwrite(&cyc, 8, 1, s->rec);
}

static uint8_t *rec_host(DspState *s, uint32_t a)
{
    C6xMem *m = &s->core->cpu.mem;

    for (int i = 0; i < m->nram; i++) {
        if (a - m->ram[i].base < m->ram[i].size) {
            return m->ram[i].host + (a - m->ram[i].base);
        }
    }
    return NULL;
}

static void rec_reset(DspState *s, uint32_t entry)
{
    static const struct { uint32_t base, size; } full[3] = {
        { THD74_DSPL2_BASE, 0x40000 }, { THD74_SHRAM_BASE, 0x20000 }, { 0xC2000000u, 0xA0000 },
    };

    rec_head(s, 'R');
    fwrite(&entry, 4, 1, s->rec);
    for (int i = 0; i < 3; i++) {
        fwrite(rec_host(s, full[i].base), 1, full[i].size, s->rec);
    }
    for (int i = 0; i < 2; i++) {
        if (!s->rec_shadow[i]) {
            s->rec_shadow[i] = g_malloc(rec_win[i].size);
        }
        memcpy(s->rec_shadow[i], rec_host(s, rec_win[i].base), rec_win[i].size);
    }
}

static void rec_mem(DspState *s)
{
    for (int w = 0; w < 2; w++) {
        uint8_t *live = rec_host(s, rec_win[w].base), *sh = s->rec_shadow[w];
        uint32_t n = rec_win[w].size, i = 0, j, a, len;

        while (i < n) {
            if (!(i & 63) && !memcmp(live + i, sh + i, 64)) {
                i += 64;
                continue;
            }
            if (live[i] == sh[i]) {
                i++;
                continue;
            }
            for (j = i + 1; j < n && live[j] != sh[j]; j++) {
            }
            len = j - i;
            a = rec_win[w].base + i;
            rec_head(s, 'M');
            fwrite(&a, 4, 1, s->rec);
            fwrite(&len, 4, 1, s->rec);
            memcpy(sh + i, live + i, len);      /* the bytes recorded are the shadow's */
            fwrite(sh + i, 1, len, s->rec);
            i = j;
        }
    }
}

static void rec_ext(DspState *s, uint32_t a, int size, uint32_t v)
{
    int i;
    uint32_t sz = size;

    for (i = 0; i < s->rec_nx && s->rec_x[i].a != a; i++) {
    }
    if (i < s->rec_nx && s->rec_x[i].v == v) {
        return;
    }
    if (i == s->rec_nx && s->rec_nx < 64) {
        s->rec_nx++;
    }
    if (i < 64) {
        s->rec_x[i].a = a;
        s->rec_x[i].v = v;
    }
    rec_head(s, 'X');
    fwrite(&a, 4, 1, s->rec);
    fwrite(&sz, 4, 1, s->rec);
    fwrite(&v, 4, 1, s->rec);
}

static uint32_t sim_ext_read(void *opaque, uint32_t a, int size)
{
    DspState *s = opaque;
    uint32_t v = 0;

    BQL_LOCK_GUARD();
#ifdef THD7X_LITE
    if (split.ms && a - THD74_DDR_BASE < THD74_DDR_SIZE) {
        split_outside(a, false);
    }
#endif
    if (a == CHIPSIG_ADDR || a == CHIPSIG_ADDR + 4) {
        v = s->chipsig;
    } else {
        address_space_read(&address_space_memory, a, MEMTXATTRS_UNSPECIFIED, &v, size);
        v = le32_to_cpu(v);
    }
    if (s->rec) {
        rec_ext(s, a, size, v);
    }
    return v;
}

static void sim_ext_write(void *opaque, uint32_t a, uint32_t v, int size)
{
    DspState *s = opaque;

    BQL_LOCK_GUARD();
#ifdef THD7X_LITE
    if (split.ms && a - THD74_DDR_BASE < THD74_DDR_SIZE) {
        split_outside(a, true);
    }
#endif
    if (a == CHIPSIG_ADDR) {
        sim_chipsig(s, v, true);
        return;
    }
    if (a == CHIPSIG_ADDR + 4) {
        thd74_debug("dspsig", "DSP clears CHIPSIG %02x (was %02x)", v & 0x1F, s->chipsig);
        s->chipsig &= ~(v & 0x1F);
        dsp_update(s);
        return;
    }
    v = cpu_to_le32(v);
    address_space_write(&address_space_memory, a, MEMTXATTRS_UNSPECIFIED, &v, size);
}

/*
 * DSP thread: send the full block in aout_buf over the socket without blocking. A
 * stream socket may take part of it; the rest (kept in aout_pbuf) goes first next time,
 * and a block that arrives while some is still pending is dropped whole.
 */
static void aout_send_block(DspState *s)
{
    ssize_t n;

    if (s->aout_pend) {
        n = send(s->aout_fd, s->aout_pbuf + s->aout_poff, s->aout_pend, MSG_NOSIGNAL);
        if (n > 0) {
            s->aout_poff += n;
            s->aout_pend -= n;
        }
        if (s->aout_pend) {
            s->aout_dropped += s->aout_bn / sizeof(s->aout_frame);
            return;
        }
    }
    n = send(s->aout_fd, s->aout_buf, s->aout_bn, MSG_NOSIGNAL);
    if (n < 0) {
        n = 0;
    }
    if (n == 0) {
        s->aout_dropped += s->aout_bn / sizeof(s->aout_frame);
    } else if ((size_t)n < s->aout_bn) {
        memcpy(s->aout_pbuf, s->aout_buf + n, s->aout_bn - n);
        s->aout_poff = 0;
        s->aout_pend = s->aout_bn - n;
    }
}

/* DSP thread: one transmit word; a frame is written after the last serializer's last slot */
#ifdef THD7X_LITE
/* lite build: every complete audio frame (4 channels, s32) also goes to this hook when set */
void (*thd74_dsp_lite_audio)(const int32_t *frame);
#define LITE_AUDIO (thd74_dsp_lite_audio != NULL)
#else
#define LITE_AUDIO 0
#endif

static void sim_audio_out(void *opaque, int slot, int ser, uint32_t v)
{
    DspState *s = opaque;
    C6xDsp *d = s->core;
    int i;

    if ((!s->aout && !s->aout_stream && !LITE_AUDIO) || slot > 1 || !d->mcasp.ntx) {
        return;
    }
    i = ser == d->mcasp.tx_ser[0] ? 0 : 1;
    s->aout_frame[i * 2 + slot] = (int32_t)v;
    if (ser == d->mcasp.tx_ser[d->mcasp.ntx - 1] && slot == d->mcasp.nslots - 1) {
        if (s->aout_gate && !qatomic_read(&thd74_speaker_on)) {
            s->aout_frame[0] = 0;               /* speaker: the AF amplifier is off or muted */
        }
        if (s->aout_stream) {
            memcpy(s->aout_buf + s->aout_bn, s->aout_frame, sizeof(s->aout_frame));
            s->aout_bn += sizeof(s->aout_frame);
            if (s->aout_bn == sizeof(s->aout_buf)) {
                /* never stall the DSP for a slow reader: a full pipe drops the block */
                if (s->aout_sock) {
                    aout_send_block(s);
                } else if (write(s->aout_fd, s->aout_buf, s->aout_bn) != (ssize_t)s->aout_bn) {
                    s->aout_dropped += s->aout_bn / sizeof(s->aout_frame);
                }
                s->aout_bn = 0;
            }
        } else if (s->aout) {
            fwrite(s->aout_frame, sizeof(s->aout_frame), 1, s->aout);
        }
#ifdef THD7X_LITE
        if (thd74_dsp_lite_audio) {
            thd74_dsp_lite_audio(s->aout_frame);
        }
#endif
        memset(s->aout_frame, 0, sizeof(s->aout_frame));
        s->aout_frames++;
    }
}

/* lite build: when set, audio-in (audio-in-ser / audio-in-slot) takes its samples from this hook,
 * which returns 1 with a sample or 0 for silence (the web worker's rx / mic PCM) */
int (*thd74_dsp_lite_audio_in)(int16_t *x);

static uint32_t sim_audio_in(void *opaque, int slot, int ser)
{
    DspState *s = opaque;
    uint32_t v;

    if (thd74_dsp_lite_audio_in && ser == s->ain_ser && slot == s->ain_slot) {
        int16_t x;
        return thd74_dsp_lite_audio_in(&x) ? (uint32_t)(int32_t)x << s->ain_shift : 0;
    }

    if (s->ain_stream && ser == s->ain_ser && slot == s->ain_slot) {
        int16_t x;

        if (s->ain_bn - s->ain_bp < 2) {        /* refill; an empty pipe plays silence */
            ssize_t n;

            if (s->ain_idle > 0) {
                s->ain_idle--;
                return 0;
            }
            if (s->ain_bp < s->ain_bn) {
                s->ain_buf[0] = s->ain_buf[s->ain_bp];
                s->ain_bn = 1;
            } else {
                s->ain_bn = 0;
            }
            s->ain_bp = 0;
            if (s->ain_sock) {
                n = recv(s->ain_fd, s->ain_buf + s->ain_bn, sizeof(s->ain_buf) - s->ain_bn, 0);
            } else {
                n = read(s->ain_fd, s->ain_buf + s->ain_bn, sizeof(s->ain_buf) - s->ain_bn);
            }
            if (n > 0) {
                s->ain_bn += n;
            }
            if (s->ain_bn < 2) {
                s->ain_idle = 240;              /* 5 ms: no read() per sample while nobody talks */
                return 0;
            }
        }
        memcpy(&x, s->ain_buf + s->ain_bp, 2);
        s->ain_bp += 2;
        return (uint32_t)(int32_t)le16_to_cpu(x) << s->ain_shift;
    }
    if (!s->ain || ser != s->ain_ser || slot != s->ain_slot) {
        return 0;
    }
    if (s->ain_pos >= s->ain_n) {
        g_free(s->ain);
        s->ain = NULL;
        BQL_LOCK_GUARD();
        thd74_debug("dsp", "audio-in finished");
        return 0;
    }
    v = (uint32_t)(int32_t)s->ain[s->ain_pos++] << s->ain_shift;
    return v;
}

static void sim_log(void *opaque, const char *msg)
{
    BQL_LOCK_GUARD();
    thd74_debug("dsp", "%s", msg);
}

/* host pointer and length of the RAM at base, or NULL */
static uint8_t *sim_ram(hwaddr base, uint32_t *size)
{
    MemoryRegionSection sec = memory_region_find(get_system_memory(), base, 1);
    uint8_t *p = NULL;

    if (sec.mr && memory_region_is_ram(sec.mr)) {
        p = (uint8_t *)memory_region_get_ram_ptr(sec.mr) + sec.offset_within_region;
        *size = memory_region_size(sec.mr) - sec.offset_within_region;
    }
    if (sec.mr) {
        memory_region_unref(sec.mr);
    }
    return p;
}

/* DSP thread: count one load or store in the watched range by (PC, 32-byte block) */
static void sim_watch(C674x *c, uint32_t addr, int size, bool ld)
{
    DspState *s = c->hook_opaque;
    uint32_t off = (addr - c->watch_lo) & ~31u, pc = c->pc;

    if (s->watch_pc_len) {
        /* code filter: count by 256-byte blocks of code and of data */
        if (pc - s->watch_pc_lo >= s->watch_pc_len) {
            return;
        }
        pc &= ~255u;
        off &= ~255u;
    }
    for (int i = 0; i < s->watch_n; i++) {
        if (s->watch_tab[i].pc == pc && s->watch_tab[i].off == off && s->watch_tab[i].ld == ld) {
            s->watch_tab[i].n++;
            return;
        }
    }
    if (s->watch_n < ARRAY_SIZE(s->watch_tab)) {
        s->watch_tab[s->watch_n++] = (typeof(s->watch_tab[0])){ pc, off, ld, 1 };
    }
}

/* DSP thread, at a probe hit: one line of registers, then 16 words at A4 B4 A6 B6 (and ADDR) */
static void sim_probe_hit(DspState *s)
{
    C674x *c = &s->core->cpu;
    static const int show[] = { 4, 36, 6, 38, -1 };
    g_autoptr(GString) g = g_string_new(NULL);

    g_string_append_printf(g, "probe %08x cycle %" PRIu64 ":", c->pc, c->cycle);
    for (int r = 0; r < 16; r++) {
        g_string_append_printf(g, " A%d=%x", r, c->r[r]);
    }
    for (int r = 0; r < 16; r++) {
        g_string_append_printf(g, " B%d=%x", r, c->r[32 + r]);
    }
    for (int i = 0; i < ARRAY_SIZE(show); i++) {
        uint32_t a = show[i] < 0 ? s->probe_addr : c->r[show[i]];
        if (show[i] < 0 && !a) {
            break;
        }
        for (int m = 0; m < c->mem.nram; m++) {
            if (a - c->mem.ram[m].base < c->mem.ram[m].size - 64) {
                const uint32_t *w = (const uint32_t *)(c->mem.ram[m].host + a - c->mem.ram[m].base);
                if (show[i] < 0) {
                    g_string_append_printf(g, "\n    @ %08x:", a);
                } else {
                    g_string_append_printf(g, "\n    *%c%d %08x:", show[i] < 32 ? 'A' : 'B', show[i] & 31, a);
                }
                for (int k = 0; k < 16; k++) {
                    g_string_append_printf(g, " %08x", le32_to_cpu(w[k]));
                }
                break;
            }
        }
    }
    BQL_LOCK_GUARD();
    thd74_debug("dsp", "%s", g->str);
}

static void sim_watch_report(DspState *s)
{
    C674x *c = &s->core->cpu;

    if (!c->watch || !thd74_debug_on("dsp")) {
        s->watch_n = 0;
        return;
    }
    BQL_LOCK_GUARD();
    thd74_debug("dsp", "watch %08x+%x: %d (pc, block) pairs this second",
                c->watch_lo, c->watch_hi - c->watch_lo, s->watch_n);
    for (int i = 0; i < s->watch_n; i++) {
        thd74_debug("dsp", "  %s +%04x at pc %08x: %u", s->watch_tab[i].ld ? "load " : "store",
                    s->watch_tab[i].off, s->watch_tab[i].pc, s->watch_tab[i].n);
    }
    s->watch_n = 0;
}

static void sim_report(DspState *s, int64_t now)
{
    C674x *c = &s->core->cpu;
    uint64_t dc = c->cycle - s->rep_cycle, di = c->idle_cycles - s->rep_idle;
    char buf[sizeof(s->stats)];

    int n = snprintf(buf, sizeof(buf),
             "t=%.1f s load %.1f %% (%" PRIu64 " of %" PRIu64 " cycles busy), "
             "%" PRIu64 " interrupts, behind %.1f ms (+%.1f ms given up)",
             (double)c->cycle / DSP_HZ, 100.0 * (dc - di) / dc, dc - di, dc,
             c->ints_taken - s->rep_ints,
             (now - s->sim_t0 - (double)c->cycle * 1e9 / DSP_HZ) / 1e6, s->sim_lag_ns / 1e6);
    if (c->cache && s->rep_cache) {
        char miss[200];
        uint64_t st = c6x_dsp_stall_estimate(s->core, s->rep_cache, miss, sizeof(miss));

        snprintf(buf + n, sizeof(buf) - n, "; cache stalls (estimate) +%.1f %%: %s",
                 100.0 * st / dc, miss);
        *s->rep_cache = *c->cache;
    }
    qemu_mutex_lock(&s->sim_lock);
    memcpy(s->stats, buf, sizeof(buf));
    qemu_mutex_unlock(&s->sim_lock);
    if (thd74_debug_on("dsp")) {
        BQL_LOCK_GUARD();
        thd74_debug("dsp", "DSP %s", buf);
    }
    s->rep_cycle = c->cycle;
    s->rep_idle = c->idle_cycles;
    s->rep_ints = c->ints_taken;
    sim_watch_report(s);
    if (s->aout) {
        fflush(s->aout);
    }
    if (s->core->prof.step) {
        g_autofree char *path = NULL;
        FILE *f;

        WITH_QEMU_LOCK_GUARD(&s->sim_lock) {
            path = g_strdup(s->prof_path);
        }
        if (path && (f = fopen(path, "w"))) {
            c6x_dsp_profile_write(s->core, f);
            fclose(f);
        }
    }
}

/*
 * One step of the DSP simulation: take the ARM's requests, then run the DSP up to the guest's
 * time (at most SIM_CHUNK cycles). Returns what the caller should do next: SIM_IDLE (held in
 * reset: wait for a request), SIM_AHEAD (caught up with the guest: wait a little), SIM_RAN.
 */
typedef enum { SIM_RAN, SIM_IDLE, SIM_AHEAD } SimStep;

static SimStep sim_step(DspState *s, bool *run)
{
    int req = qatomic_xchg(&s->sim_req, 0);
    uint32_t in;
    int64_t now;
    uint64_t target;
    C674x *c = &s->core->cpu;

    if (req == 1) {                         /* reset released */
        uint32_t entry = qatomic_read(&s->sim_entry);
        if (s->ov_img) {
            const char *err;
            int nseg = c6x_dsp_overlay(s->core, s->ov_img, s->ov_len, NULL, 0, &err);
            if (nseg < 0) {
                error_report("thd74-dsp: overlay %s: %s; running without it", s->overlay, err);
            } else {
                info_report("thd74-dsp: overlay %s: %d sections loaded", s->overlay, nseg);
            }
        }
        c6x_dsp_reset(s->core, entry);
        qatomic_set(&s->sim_inbox, 0);
        if (s->rec) {
            rec_reset(s, entry);
        }
        /* keep the cycle count running: DSP time 0 is now minus it */
        s->sim_t0 = now_ns() - muldiv64(c->cycle, NANOSECONDS_PER_SECOND, DSP_HZ);
        s->sim_lag_ns = 0;
        s->rep_cycle = c->cycle;
        s->rep_idle = c->idle_cycles;
        s->rep_ints = c->ints_taken;
        if (c->cache && s->rep_cache) {
            *s->rep_cache = *c->cache;
        }
        *run = true;
    } else if (req == 2) {                  /* held in reset */
        *run = false;
        if (s->rec) {
            rec_head(s, 'H');
        }
    }
    if (!*run) {
        return SIM_IDLE;
    }
    if (qatomic_xchg(&s->aout_req, 0)) {
        g_autofree char *path = NULL;

        WITH_QEMU_LOCK_GUARD(&s->sim_lock) {
            path = g_strdup(s->aout_path);
        }
        if (s->aout) {
            fclose(s->aout);
            s->aout = NULL;
        }
        if (s->aout_stream) {
            close(s->aout_fd);
            s->aout_stream = s->aout_sock = false;
        }
        s->aout_bn = s->aout_pend = 0;
        if (path) {
            struct stat st;
            int fd = stream_tcp_open(path, 0);

            if (fd >= 0) {
                /* live stream over TCP (emu/panel; the way on Windows) */
                s->aout_fd = fd;
                s->aout_stream = s->aout_sock = true;
            } else if (fd == -2) {
                error_report("thd74-dsp: audio-out %s: cannot connect", path);
            } else if (stat(path, &st) == 0 && THD74_IS_FIFO(st.st_mode)) {
                /* live stream (emu/panel): needs a reader already, never blocks */
                s->aout_fd = open(path, O_WRONLY | O_NONBLOCK);
                s->aout_stream = s->aout_fd >= 0;
            } else {
                s->aout = fopen(path, "wb");
            }
        }
        s->aout_frames = s->aout_dropped = 0;
        if (s->rec) {
            rec_head(s, 'O');
            fputc(s->aout != NULL || s->aout_stream, s->rec);
        }
        BQL_LOCK_GUARD();
        thd74_debug("dsp", "audio-out %s: %s (transmit serializers AXR%d, AXR%d)",
                    path ? path : "-",
                    s->aout_stream ? "streaming" : s->aout ? "recording" : "stopped",
                    s->core->mcasp.ntx ? s->core->mcasp.tx_ser[0] : -1,
                    s->core->mcasp.ntx > 1 ? s->core->mcasp.tx_ser[1] : -1);
    }
    if (qatomic_xchg(&s->ain_req, 0)) {
        g_autofree char *path = NULL;
        gchar *data = NULL;
        gsize len = 0;

        WITH_QEMU_LOCK_GUARD(&s->sim_lock) {
            path = g_strdup(s->ain_path);
        }
        g_free(s->ain);
        s->ain = NULL;
        if (s->ain_stream) {
            close(s->ain_fd);
            s->ain_stream = s->ain_sock = false;
        }
        s->ain_bn = s->ain_bp = 0;
        s->ain_idle = 0;
        struct stat st;
        /* ~85 ms at 48 kHz s16: a live mic must not queue up latency in the socket */
        int fd = path ? stream_tcp_open(path, 8192) : -1;
        if (fd >= 0) {
            s->ain_fd = fd;
            s->ain_stream = s->ain_sock = true;
        } else if (fd == -2) {
            error_report("thd74-dsp: audio-in %s: cannot connect", path);
        } else if (path && stat(path, &st) == 0 && THD74_IS_FIFO(st.st_mode)) {
            /* live stream (emu/panel microphone): read as it arrives, silence when empty */
            s->ain_fd = open(path, O_RDONLY | O_NONBLOCK);
            s->ain_stream = s->ain_fd >= 0;
        } else if (path && g_file_get_contents(path, &data, &len, NULL)) {
            s->ain = (int16_t *)data;
            s->ain_n = len / 2;
            s->ain_pos = 0;
        }
        if (s->rec) {
            rec_head(s, 'A');
            fputc(s->ain != NULL || s->ain_stream, s->rec);
            fputc(s->ain_ser, s->rec);
            fputc(s->ain_slot, s->rec);
            fputc(s->ain_shift, s->rec);
        }
        BQL_LOCK_GUARD();
        thd74_debug("dsp", "audio-in %s: %s%zu samples into AXR%u slot %u", path ? path : "-",
                    s->ain_stream ? "live stream, " : "",
                    s->ain ? s->ain_n : 0, s->ain_ser, s->ain_slot);
    }
    if (qatomic_xchg(&s->watch_req, 0)) {
        WITH_QEMU_LOCK_GUARD(&s->sim_lock) {
            c->watch_lo = s->watch_new[0];
            c->watch_hi = s->watch_new[0] + s->watch_new[1];
            s->watch_pc_lo = s->watch_new[2];
            s->watch_pc_len = s->watch_new[3];
        }
        c->hook_opaque = s;
        c->watch = c->watch_hi > c->watch_lo ? sim_watch : NULL;
        s->watch_n = 0;
    }
    if (qatomic_xchg(&s->probe_req, 0)) {
        WITH_QEMU_LOCK_GUARD(&s->sim_lock) {
            c->bp[0] = s->probe_new[0];
            s->probe_left = s->probe_new[1];
            s->probe_addr = s->probe_new[2];
        }
        c->nbp = s->probe_left ? 1 : 0;
    }
    req = qatomic_xchg(&s->prof_req, 0);
    if (req) {
        c6x_dsp_profile(s->core, req == 1 ? 997 : 0);
    }
    in = qatomic_xchg(&s->sim_inbox, 0);
    if (in && s->rec) {
        rec_head(s, 'E');
        fwrite(&in, 4, 1, s->rec);
    }
    if (in & INBOX_CHIPINT2) {
        c6x_dsp_event(s->core, C6X_DSP_EVT_CHIPINT2);
    }
    if (in & INBOX_CHIPINT3) {
        c6x_dsp_event(s->core, C6X_DSP_EVT_CHIPINT3);
    }
    if (in & INBOX_NMI) {
        c674x_set_irq(c, 1, 1);
    }
    now = now_ns();
    target = muldiv64(MAX(now - s->sim_t0, 0), DSP_HZ, NANOSECONDS_PER_SECOND);
    if (target <= c->cycle) {
        return SIM_AHEAD;                   /* ahead of the guest: wait */
    }
    if (target - c->cycle > muldiv64(SIM_LAG_NS, DSP_HZ, NANOSECONDS_PER_SECOND)) {
        uint64_t give = target - c->cycle - muldiv64(SIM_LAG_NS / 2, DSP_HZ,
                                                     NANOSECONDS_PER_SECOND);
        int64_t ns = muldiv64(give, NANOSECONDS_PER_SECOND, DSP_HZ);
        s->sim_t0 += ns;                     /* slower than real time */
        s->sim_lag_ns += ns;
        target -= give;
    }
    if (s->rec) {
        rec_mem(s);
    }
    c6x_dsp_run(s->core, MIN(target - c->cycle, SIM_CHUNK));
    if (c->bp_hit) {
        sim_probe_hit(s);
        c->bp_hit = false;
        c->bp_skip = true;                  /* step over it next time */
        if (--s->probe_left == 0) {
            c->nbp = 0;
        }
    }
    if (c->halted) {
        BQL_LOCK_GUARD();
        error_report("thd74-dsp: DSP stopped at 0x%08x after %" PRIu64 " cycles: %s",
                     c->pc, c->cycle, c->halt_reason);
        *run = false;
        return SIM_RAN;
    }
    if (c->cycle - s->rep_cycle >= DSP_HZ) {
        sim_report(s, now);
    }
    return SIM_RAN;
}

static void *sim_thread(void *opaque)
{
    DspState *s = opaque;
    bool run = false;

    rcu_register_thread();
    for (;;) {
        switch (sim_step(s, &run)) {
        case SIM_IDLE:
            qemu_sem_wait(&s->sim_sem);
            break;
        case SIM_AHEAD:
            qemu_sem_timedwait(&s->sim_sem, 1);
            break;
        default:
            break;
        }
    }
    return NULL;
}

#ifdef THD7X_LITE
/* Single-threaded lite build: no DSP thread; the machine loop calls this after each slice of ARM time. */
static DspState *lite_dsp;
static bool lite_dsp_run;

/*
 * Per mille of guest time the DSP runs (default 1000: all of it). Below 1000, the rest of each slice is
 * given up, as the threaded build does when the DSP falls behind: the web worker lowers it while it
 * cannot keep real time with the DSP on, so the radio's UI stays at real time and the sound gets gaps.
 */
int thd74_dsp_lite_share = 1000;

/*
 * Experiment for a DSP in a second web worker (no shared memory there): with
 * THD7X_DSP_SPLIT_MS=P the DSP works on its own copies of the two windows it
 * shares with the ARM (shared RAM, the DDR window of its program; see rec_win),
 * and the copies are merged byte by byte (the side that changed a byte since
 * the last merge wins) every P ms of DSP time and whenever CHIPSIG signals
 * either way, as messages between two workers would carry them. DDR outside
 * the window goes through ext_read/ext_write and is counted: a split needs it
 * to be unused. Statistics go to stderr at exit.
 */

static void split_merge(void)
{
    for (int w = 0; w < 2; w++) {
        uint8_t *a = split.arm[w], *d = split.dsp[w], *sh = split.shadow[w];
        uint32_t n = rec_win[w].size;
        for (uint32_t i = 0; i < n; i += 8) {
            uint64_t va, vd, vs;
            memcpy(&va, a + i, 8);
            memcpy(&vd, d + i, 8);
            memcpy(&vs, sh + i, 8);
            if (va == vs && vd == vs) {
                continue;
            }
            for (int j = i; j < i + 8; j++) {
                if (a[j] != sh[j]) {
                    split.bytes_arm++;
                    if (d[j] != sh[j] && d[j] != a[j]) {
                        split.conflicts++;
                    }
                    sh[j] = d[j] = a[j];
                } else if (d[j] != sh[j]) {
                    split.bytes_dsp++;
                    sh[j] = a[j] = d[j];
                }
            }
        }
    }
    split.merges++;
    split.dirty = false;
    if (lite_dsp && lite_dsp->core) {
        split.last = lite_dsp->core->cpu.cycle;
    }
}

static void split_report(void)
{
    fprintf(stderr, "dsp split %d ms: %" PRIu64 " merges, %" PRIu64 " bytes from the ARM, %" PRIu64
            " from the DSP, %" PRIu64 " conflicts, %" PRIu64 " DSP accesses to DDR outside the window\n",
            split.ms, split.merges, split.bytes_arm, split.bytes_dsp, split.conflicts, split.outside);
    for (int i = 0; i < 16 && split.pages[i].page; i++) {
        fprintf(stderr, "  outside the window: 0x%04x0000 +64K: %" PRIu64 " reads, %" PRIu64 " writes\n",
                split.pages[i].page, split.pages[i].rd, split.pages[i].wr);
    }
}

/* sim_start: give the DSP its own copies of the windows (ram/host as for c6x_dsp_init) */
static int split_setup(uint32_t (*ram)[2], uint8_t **host, int n)
{
    const char *e = getenv("THD7X_DSP_SPLIT_MS");
    uint8_t *sh = host[1], *ddr = host[2];

    if (!e || atoi(e) <= 0 || n != 4) {
        return n;
    }
    split.ms = atoi(e);
    split.arm[0] = sh;
    split.arm[1] = ddr + (rec_win[1].base - THD74_DDR_BASE);
    for (int w = 0; w < 2; w++) {
        split.dsp[w] = g_malloc(rec_win[w].size);
        split.shadow[w] = g_malloc(rec_win[w].size);
        memcpy(split.dsp[w], split.arm[w], rec_win[w].size);
        memcpy(split.shadow[w], split.arm[w], rec_win[w].size);
    }
    /* L2, its alias, shared RAM (copy), the DDR window (copy); the rest of DDR is not RAM to the DSP */
    ram[1][1] = rec_win[0].size;
    host[1] = split.dsp[0];
    ram[2][0] = rec_win[1].base;
    ram[2][1] = rec_win[1].size;
    host[2] = split.dsp[1];
    atexit(split_report);
    return n;
}

/*
 * Remote DSP (web: the DSP runs in a second worker, no shared memory). Set by the engine before the
 * machine is made. The DSP's windows (DSPLINK_WIN: shared RAM, its program's DDR window, two DDR pages
 * it reads) are compared with a shadow copy and the changed bytes go to the DSP side as messages, one in
 * flight at a time: e_dsp_out (this side) -> worker -> e_dspw_in (the DSP side) -> e_dspw_out -> e_dsp_in.
 * Records: 'R' u32 entry, u32 chipsig, L2 + windows; 'H' held in reset; 'M' u32 addr, u32 len, bytes;
 * 'S' / 'C' u32 CHIPSIG bits set / cleared; 'X' u32 addr, u32 value of a device register (rm_dev); 'T' u64 DSP cycle to run to, u8 speaker on; from the DSP
 * also 'W' u32 addr, u32 size, u32 value (a write outside the windows) and 'Q' u64 cycle, u64 cycles given up.
 * A byte both sides changed keeps the ARM's value (the ARM's change is the later one in guest time).
 */
int thd74_dsp_lite_remote;
#define RM_NWIN 4
static const struct { uint32_t base, size; } rm_win[RM_NWIN] = {
    { THD74_SHRAM_BASE, 0x20000 }, { 0xC2000000u, 0xA0000 }, { 0xC2A00000u, 0x10000 }, { 0xC3B20000u, 0x10000 },
};
/* the devices the DSP program reads (seen: 6 reads in 20 s), their values go with every 'T' as 'X' u32 addr, u32 value */
static const uint32_t rm_dev[] = { 0x01C14128u, 0x01E26010u };
static struct {
    DspState *s;
    uint8_t *arm[RM_NWIN], *shadow[RM_NWIN];
    uint8_t *out;
    size_t on, cap;
    bool inflight, dirty;
    int64_t t0, last;            /* virtual ns of the reset release, of the last message */
    uint64_t sent, bytes_out, bytes_in, conflicts, given;
} rm;

static void rm_put(const void *p, size_t n)
{
    if (rm.on + n > rm.cap) {
        rm.cap = MAX(rm.cap * 2, rm.on + n + 65536);
        rm.out = g_realloc(rm.out, rm.cap);
    }
    memcpy(rm.out + rm.on, p, n);
    rm.on += n;
}
static void rm_u32(char type, uint32_t v)
{
    rm_put(&type, 1);
    rm_put(&v, 4);
}

static void rm_start(DspState *s, uint32_t entry)
{
    uint32_t sz;
    uint8_t *l2 = sim_ram(THD74_DSPL2_BASE, &sz);
    rm.s = s;
    lite_dsp = s;
    for (int w = 0; w < RM_NWIN; w++) {
        if (!rm.arm[w]) {
            uint32_t base = rm_win[w].base >= THD74_DDR_BASE ? THD74_DDR_BASE : rm_win[w].base;
            rm.arm[w] = sim_ram(base, &sz) + (rm_win[w].base - base);
            rm.shadow[w] = g_malloc(rm_win[w].size);
        }
        memcpy(rm.shadow[w], rm.arm[w], rm_win[w].size);
    }
    rm_u32('R', entry);
    rm_put(&s->chipsig, 4);
    rm_put(l2, 0x40000);
    for (int w = 0; w < RM_NWIN; w++) {
        rm_put(rm.shadow[w], rm_win[w].size);
    }
    rm.t0 = now_ns();
    rm.dirty = true;
}

static void rm_diffs(void)
{
    for (int w = 0; w < RM_NWIN; w++) {
        uint8_t *live = rm.arm[w], *sh = rm.shadow[w];
        uint32_t n = rm_win[w].size, i = 0, j, a, len;
        while (i < n) {
            uint64_t x, y;
            if (!(i & 127) && i + 128 <= n) {      /* whole equal blocks first: most of every window */
                uint64_t d = 0;
                for (int k = 0; k < 128; k += 8) {
                    memcpy(&x, live + i + k, 8);
                    memcpy(&y, sh + i + k, 8);
                    d |= x ^ y;
                }
                if (!d) {
                    i += 128;
                    continue;
                }
            }
            memcpy(&x, live + i, 8);
            memcpy(&y, sh + i, 8);
            if (!(i & 7) && x == y) {
                i += 8;
                continue;
            }
            if (live[i] == sh[i]) {
                i++;
                continue;
            }
            for (j = i + 1; j < n && (live[j] != sh[j] || (j + 1 < n && live[j + 1] != sh[j + 1])); j++) {
            }
            len = j - i;
            a = rm_win[w].base + i;
            rm_u32('M', a);
            rm_put(&len, 4);
            memcpy(sh + i, live + i, len);
            rm_put(sh + i, len);
            rm.bytes_out += len;
            i = j;
        }
    }
}

/*
 * The message for the DSP side, made when the worker takes it (so that every memory change made before a
 * CHIPSIG write is in the same message as the write): NULL when one is in flight or nothing is due yet.
 * The caller copies rm.on bytes, then calls thd74_dsp_remote_sent.
 */
uint8_t *thd74_dsp_remote_out(size_t *len)
{
    int64_t now = now_ns();
    DspState *s = rm.s;

    *len = 0;
    if (rm.inflight || !s) {
        return NULL;
    }
    if (s->running && now > rm.last && (rm.dirty || now - rm.last >= 5 * SCALE_MS)) {
        uint64_t target = muldiv64(MAX(now - rm.t0, 0), DSP_HZ, NANOSECONDS_PER_SECOND);
        uint8_t spk = !s->aout_gate || qatomic_read(&thd74_speaker_on);
        char t = 'T';
        rm_diffs();
        for (int i = 0; i < ARRAY_SIZE(rm_dev); i++) {
            uint32_t v = 0;
            address_space_read(&address_space_memory, rm_dev[i], MEMTXATTRS_UNSPECIFIED, &v, 4);
            rm_u32('X', rm_dev[i]);
            rm_put(&v, 4);
        }
        rm_put(&t, 1);
        rm_put(&target, 8);
        rm_put(&spk, 1);
    }
    if (!rm.on) {
        return NULL;
    }
    rm.inflight = true;
    rm.last = now;
    rm.dirty = false;
    rm.sent++;
    *len = rm.on;
    return rm.out;
}
void thd74_dsp_remote_sent(void)
{
    rm.on = 0;
}

/* the DSP side's reply: apply it; the next message may go */
void thd74_dsp_remote_in(const uint8_t *p, size_t n)
{
    DspState *s = rm.s;
    const uint8_t *e = p + n;
    uint32_t a, v, len, sz;

    rm.inflight = false;
    while (s && p < e) {
        char t = *p++;
        switch (t) {
        case 'M':
            memcpy(&a, p, 4);
            memcpy(&len, p + 4, 4);
            p += 8;
            for (int w = 0; w < RM_NWIN; w++) {
                if (a - rm_win[w].base < rm_win[w].size) {
                    uint32_t o = a - rm_win[w].base;
                    for (uint32_t k = 0; k < len; k++) {
                        if (rm.arm[w][o + k] != rm.shadow[w][o + k]) {
                            rm.conflicts++;         /* the ARM wrote it since: keep the ARM's */
                        } else {
                            rm.arm[w][o + k] = p[k];
                        }
                        rm.shadow[w][o + k] = p[k];
                    }
                }
            }
            rm.bytes_in += len;
            p += len;
            break;
        case 'W':
            memcpy(&a, p, 4);
            memcpy(&sz, p + 4, 4);
            memcpy(&v, p + 8, 4);
            p += 12;
            address_space_write(&address_space_memory, a, MEMTXATTRS_UNSPECIFIED, &v, sz);
            break;
        case 'S':
            memcpy(&v, p, 4);
            p += 4;
            s->chipsig |= v & 0x1F;
            dsp_update(s);
            rm.dirty = true;
            break;
        case 'C':
            memcpy(&v, p, 4);
            p += 4;
            s->chipsig &= ~(v & 0x1F);
            dsp_update(s);
            break;
        case 'Q':
            memcpy(&rm.given, p + 8, 8);
            p += 16;
            break;
        default:
            error_report("thd74-dsp: remote: bad record %d", t);
            return;
        }
    }
}

uint64_t thd74_dsp_remote_given(void)
{
    return rm.given;
}

void thd74_dsp_lite_poll(void)
{
    DspState *s = lite_dsp;

    if (thd74_dsp_lite_remote) {
        return;                                 /* the worker moves the messages (thd74_dsp_remote_out) */
    }

    if (!s) {
        return;
    }
    if (lite_dsp_run && s->core && thd74_dsp_lite_share < 1000 && !qatomic_read(&s->sim_req)) {
        int64_t behind = now_ns() - s->sim_t0 -
                         (int64_t)muldiv64(s->core->cpu.cycle, NANOSECONDS_PER_SECOND, DSP_HZ);
        if (behind > 0) {
            int64_t give = behind * (1000 - MAX(thd74_dsp_lite_share, 0)) / 1000;
            s->sim_t0 += give;
            s->sim_lag_ns += give;
        }
    }
    if (split.ms && split.dirty) {
        split_merge();                          /* the ARM's message reaches the DSP */
    }
    while (sim_step(s, &lite_dsp_run) == SIM_RAN) {
    }
    if (split.ms && s->core &&
        (split.dirty || s->core->cpu.cycle - split.last >= (uint64_t)split.ms * (DSP_HZ / 1000))) {
        split_merge();
    }
}
#endif

/* reset released (BQL held): set the core up once, then let the thread reset it */
static void sim_start(DspState *s)
{
    uint32_t entry = rd32(HOST1CFG);
#ifdef THD7X_LITE
    if (thd74_dsp_lite_remote) {
        rm_start(s, entry ? entry : THD74_DSPL2_BASE);
        return;
    }
#endif

    if (!s->core) {
        static const hwaddr bases[] = { THD74_DSPL2_BASE, THD74_SHRAM_BASE, THD74_DDR_BASE };
        uint32_t ram[4][2];
        uint8_t *host[4];
        int n = 0;
        C6xDspHooks h = { .opaque = s, .ext_read = sim_ext_read, .ext_write = sim_ext_write,
                          .audio_in = sim_audio_in, .audio_out = sim_audio_out,
                          .log = sim_log };

        for (int i = 0; i < ARRAY_SIZE(bases); i++) {
            host[n] = sim_ram(bases[i], &ram[n][1]);
            if (!host[n]) {
                error_report("thd74-dsp: no RAM at 0x%08" HWADDR_PRIx, bases[i]);
                return;
            }
            ram[n++][0] = bases[i];
        }
        ram[n][0] = 0x00800000;                 /* L2 at its local address too */
        ram[n][1] = ram[0][1];
        host[n++] = host[0];
#ifdef THD7X_LITE
        n = split_setup(ram, host, n);
#endif
        s->core = g_new0(C6xDsp, 1);
        c6x_dsp_init(s->core, &h, DSP_HZ, (const uint32_t (*)[2])ram, host, n);
        if (getenv("THD74_DSP_REC")) {
            s->rec = fopen(getenv("THD74_DSP_REC"), "wb");
        }
        if (s->overlay && *s->overlay) {
            GError *gerr = NULL;
            if (!g_file_get_contents(s->overlay, (gchar **)&s->ov_img, &s->ov_len, &gerr)) {
                error_report("thd74-dsp: overlay: %s", gerr->message);
                g_error_free(gerr);
                s->ov_img = NULL;
            }
        }
        if (s->sim_cache) {
            c6x_dsp_cache_sim(s->core, true);
            s->rep_cache = g_new0(C6xCacheSim, 1);
        }
        qemu_sem_init(&s->sim_sem, 0);
        qemu_mutex_init(&s->sim_lock);
#ifdef THD7X_LITE
        lite_dsp = s;
#else
        qemu_thread_create(&s->sim_thr, "thd74-dsp", sim_thread, s, QEMU_THREAD_DETACHED);
#endif
    }
    if (!entry) {
        entry = THD74_DSPL2_BASE;
    }
    thd74_debug("dsp", "DSP local reset released: running the DSP program at 0x%08x", entry);
    qatomic_set(&s->sim_entry, entry);
    qatomic_set(&s->sim_req, 1);
    qemu_sem_post(&s->sim_sem);
}

static void sim_hold(DspState *s)
{
#ifdef THD7X_LITE
    if (thd74_dsp_lite_remote) {
        if (rm.s) {
            char h = 'H';
            rm_put(&h, 1);
        }
        return;
    }
#endif
    if (s->core) {
        qatomic_set(&s->sim_req, 2);
        qemu_sem_post(&s->sim_sem);
    }
}

/* qom-set /machine/dsp profile FILE: profile from now on, FILE rewritten every DSP second */
static void dsp_set_profile(Object *obj, const char *value, Error **errp)
{
    DspState *s = THD74_DSP(obj);

    if (!s->sim || !s->core) {
        error_setg(errp, "profile: needs sim=on and a running DSP");
        return;
    }
    WITH_QEMU_LOCK_GUARD(&s->sim_lock) {
        g_free(s->prof_path);
        s->prof_path = *value ? g_strdup(value) : NULL;
    }
    qatomic_set(&s->prof_req, *value ? 1 : 2);
}

/*
 * qom-set /machine/dsp watch ADDR+LEN[@PC+LEN] (hex; HMP splits at spaces): count
 * DSP loads and stores in [ADDR, ADDR+LEN) by PC and 32-byte block; listed in the
 * dsp debug log every DSP second. With @PC+LEN, only accesses made by code in that
 * range count, by 256-byte blocks of code and data. An empty string or LEN 0 stops it.
 */
static void dsp_set_watch(Object *obj, const char *value, Error **errp)
{
    DspState *s = THD74_DSP(obj);
    unsigned lo = 0, len = 0, plo = 0, plen = 0;

    if (!s->sim || !s->core) {
        error_setg(errp, "watch: needs sim=on and a running DSP");
        return;
    }
    if (*value && sscanf(value, "%x%*[ ,:+]%x%*[ ,:@]%x%*[ ,:+]%x", &lo, &len, &plo, &plen) < 2) {
        error_setg(errp, "watch: expected ADDR+LEN[@PC+LEN] in hex");
        return;
    }
    WITH_QEMU_LOCK_GUARD(&s->sim_lock) {
        s->watch_new[0] = lo;
        s->watch_new[1] = len;
        s->watch_new[2] = plo;
        s->watch_new[3] = plen;
    }
    qatomic_set(&s->watch_req, 1);
}

/*
 * qom-set /machine/dsp probe PC+N[@ADDR] (hex): at the next N times the DSP
 * reaches PC, log its registers and 16 words at A4, B4, A6, B6, and at ADDR if
 * given (dsp debug log).
 */
static void dsp_set_probe(Object *obj, const char *value, Error **errp)
{
    DspState *s = THD74_DSP(obj);
    unsigned pc = 0, n = 0, addr = 0;

    if (!s->sim || !s->core) {
        error_setg(errp, "probe: needs sim=on and a running DSP");
        return;
    }
    if (*value && sscanf(value, "%x%*[ ,:+]%x%*[ ,:@]%x", &pc, &n, &addr) < 2) {
        error_setg(errp, "probe: expected PC+N[@ADDR] in hex");
        return;
    }
    WITH_QEMU_LOCK_GUARD(&s->sim_lock) {
        s->probe_new[0] = pc;
        s->probe_new[1] = n;
        s->probe_new[2] = addr;
    }
    qatomic_set(&s->probe_req, 1);
}

/* qom-set /machine/dsp audio-in FILE: play FILE (s16le mono 48 kHz) from now on */
/* qom-set /machine/dsp audio-out FILE: record the transmit serializers from now on ("" stops) */
static void dsp_set_audio_out(Object *obj, const char *value, Error **errp)
{
    DspState *s = THD74_DSP(obj);

    if (!s->sim || !s->core) {
        error_setg(errp, "audio-out: needs sim=on and a running DSP");
        return;
    }
    WITH_QEMU_LOCK_GUARD(&s->sim_lock) {
        g_free(s->aout_path);
        s->aout_path = *value ? g_strdup(value) : NULL;
    }
    qatomic_set(&s->aout_req, 1);
}

static void dsp_set_audio_in(Object *obj, const char *value, Error **errp)
{
    DspState *s = THD74_DSP(obj);

    if (!s->sim || !s->core) {
        error_setg(errp, "audio-in: needs sim=on and a running DSP");
        return;
    }
    WITH_QEMU_LOCK_GUARD(&s->sim_lock) {
        g_free(s->ain_path);
        s->ain_path = *value ? g_strdup(value) : NULL;
    }
    qatomic_set(&s->ain_req, 1);
}

static char *dsp_get_stats(Object *obj, Error **errp)
{
    DspState *s = THD74_DSP(obj);

    if (!s->sim) {
        return g_strdup("stand-in (sim=off)");
    }
    if (!s->core) {
        return g_strdup("DSP not started");
    }
    WITH_QEMU_LOCK_GUARD(&s->sim_lock) {
        return g_strdup(s->stats[0] ? s->stats : "no full second simulated yet");
    }
    return NULL;
}

void thd74_dsp_set_reset(DeviceState *dev, bool released)
{
    DspState *s = THD74_DSP(dev);
    static const uint8_t ready[4];

    if (released == s->running) {
        return;
    }
    if (s->sim) {
        s->running = released;
        if (released) {
            sim_start(s);
        } else {
            sim_hold(s);
            thd74_debug("dsp", "DSP held in local reset");
        }
        return;
    }
    s->running = released;
    s->qcount = 0;
    s->ack_due = -1;
    if (!released) {
        timer_del(s->timer);
        thd74_debug("dsp", "DSP held in local reset");
        return;
    }
    thd74_debug("dsp", "DSP local reset released: booting the stand-in");
    for (int i = 0; i < 16; i += 4) {
        wr32(DSP_STATUS + i, 0);                /* status byte 0x0C = 0: boot OK */
    }
    dsp_queue(s, BOOT_DELAY_NS, 0, 0x80, ready, sizeof(ready));
    dsp_rearm(s);
}

static uint64_t dsp_read(void *opaque, hwaddr off, unsigned size)
{
    DspState *s = opaque;

    return off == 0 ? s->chipsig : 0;           /* CHIPSIG; CHIPSIG_CLR reads 0 */
}

static void dsp_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    DspState *s = opaque;

    if (s->sim) {
#ifdef THD7X_LITE
        if (thd74_dsp_lite_remote && s->running && rm.s) {
            if (off == 0) {
                s->chipsig |= val & 0x1F;
                rm_u32('S', val & 0x1F);
                rm.dirty = true;
            } else {
                s->chipsig &= ~(val & 0x1F);
                rm_u32('C', val & 0x1F);
            }
            dsp_update(s);
            return;
        }
#endif
        if (off == 0) {
            if (s->core && s->running) {
                sim_chipsig(s, val, false);
                return;
            }
            s->chipsig |= val & 0x1F;
        } else {
            thd74_debug("dspsig", "ARM clears CHIPSIG %02x (was %02x)", (unsigned)val & 0x1F,
                        s->chipsig);
            s->chipsig &= ~(val & 0x1F);
        }
        dsp_update(s);
        return;
    }
    if (off == 0) {
        s->chipsig |= val & 0x1F;
        if (val & (1u << 3) && s->running) {
            s->chipsig &= ~(1u << 3);           /* the DSP's ISR clears its own bit */
            if (s->ack_due < 0) {
                s->ack_due = now_ns() + ACK_NS;
            }
            dsp_rearm(s);
        }
    } else {
        s->chipsig &= ~(val & 0x1F);
        if (s->running && (val & (1u << 2))) {
            dsp_rearm(s);   /* the ARM took CHIPINT2; more replies may be waiting */
        }
    }
    dsp_update(s);
}

static const MemoryRegionOps dsp_ops = {
    .read = dsp_read,
    .write = dsp_write,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void dsp_init(Object *obj)
{
    DspState *s = THD74_DSP(obj);

    memory_region_init_io(&s->iomem, obj, &dsp_ops, s, "syscfg0-chipsig", 8);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    for (int n = 0; n < 4; n++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->chipint[n]);
    }
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dsp_tick, s);
}

static void dsp_reset(DeviceState *dev)
{
    DspState *s = THD74_DSP(dev);

    timer_del(s->timer);
    if (s->sim) {
        sim_hold(s);
    }
    s->chipsig = s->signalled = 0;
    s->running = false;
    s->seq = 0;
    s->qcount = 0;
    s->ack_due = -1;
    dsp_update(s);
}

/* "AA BB CC" or "aabbcc" -> bytes; returns the count or -1 */
static int parse_hex(const char *t, uint8_t *out, int max)
{
    int n = 0;

    while (*t) {
        if (g_ascii_isspace(*t)) {
            t++;
            continue;
        }
        if (!g_ascii_isxdigit(t[0]) || !g_ascii_isxdigit(t[1]) || n == max) {
            return -1;
        }
        out[n++] = g_ascii_xdigit_value(t[0]) << 4 | g_ascii_xdigit_value(t[1]);
        t += 2;
    }
    return n;
}

/*
 * Debug hooks, for working out what the real DSP reports (monitor):
 *   qom-set /machine/dsp poke "80000c10,4e3043414c4c2020"   write bytes to memory
 *   qom-set /machine/dsp post "4,a0,01"                      post a DSP->ARM message
 * (type, command and payload in hex)
 */
static void dsp_set_poke(Object *obj, const char *value, Error **errp)
{
    g_auto(GStrv) f = g_strsplit(value, ",", 2);
    uint8_t buf[512];
    int n;

    if (!f[0] || !f[1] || (n = parse_hex(f[1], buf, sizeof(buf))) < 0) {
        error_setg(errp, "poke: \"ADDR,HEXBYTES\"");
        return;
    }
    address_space_write(&address_space_memory, g_ascii_strtoull(f[0], NULL, 16),
                        MEMTXATTRS_UNSPECIFIED, buf, n);
}

static void dsp_set_post(Object *obj, const char *value, Error **errp)
{
    DspState *s = THD74_DSP(obj);
    g_auto(GStrv) f = g_strsplit(value, ",", 3);
    uint8_t buf[MBOX_PAYLOAD];
    int n = 0;

    if (!f[0] || !f[1] || (f[2] && (n = parse_hex(f[2], buf, sizeof(buf))) < 0)) {
        error_setg(errp, "post: \"TYPE,CMD[,HEXBYTES]\"");
        return;
    }
    if (!s->running) {
        error_setg(errp, "post: the DSP is not running");
        return;
    }
    dsp_queue(s, 0, g_ascii_strtoull(f[0], NULL, 16), g_ascii_strtoull(f[1], NULL, 16), buf, n);
    dsp_rearm(s);
}

/* ---- DV reports over the chardev ---- */

static void dv_reply(DspState *s, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static void dv_reply(DspState *s, const char *fmt, ...)
{
    va_list ap;
    g_autofree char *t = NULL;

    va_start(ap, fmt);
    t = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    thd74_debug("dsp", "DV report: %s", t);
    qemu_chr_fe_write_all(&s->chr, (const uint8_t *)t, strlen(t));
    qemu_chr_fe_write_all(&s->chr, (const uint8_t *)"\n", 1);
}

/* CRC of the D-STAR radio header: CRC-16/X.25 (CCITT, reflected), low byte first */
static uint16_t dstar_crc(const uint8_t *d, int n)
{
    uint16_t c = 0xFFFF;

    while (n--) {
        c ^= *d++;
        for (int i = 0; i < 8; i++) {
            c = c & 1 ? (c >> 1) ^ 0x8408 : c >> 1;
        }
    }
    return c ^ 0xFFFF;
}

static int dv_band(const char *t)
{
    uint8_t mode;

    if (t && (!strcmp(t, "a") || !strcmp(t, "0"))) {
        return 0;
    }
    if (t && (!strcmp(t, "b") || !strcmp(t, "1"))) {
        return 1;
    }
    for (int b = 0; b < 2; b++) {
        address_space_read(&address_space_memory, BAND_BLOCK(b), MEMTXATTRS_UNSPECIFIED, &mode, 1);
        if (mode == DV_MODE) {
            return b;
        }
    }
    return -1;
}

static void dv_line(DspState *s, char *line)
{
    g_auto(GStrv) w = g_strsplit_set(g_strstrip(line), " \t", 3);
    const char *cmd = w[0], *arg = NULL, *rest = NULL;
    Error *err = NULL;
    int band;

    if (!cmd || !*cmd) {
        return;
    }
    if (!strcmp(cmd, "post") || !strcmp(cmd, "poke")) {
        g_autofree char *v = g_strjoinv(" ", w + 1);

        object_property_set_str(OBJECT(s), cmd, v, &err);
        if (err) {
            dv_reply(s, "err %s", error_get_pretty(err));
            error_free(err);
        } else {
            dv_reply(s, "ok %s", cmd);
        }
        return;
    }
    /* optional band word */
    if (w[1] && (!strcmp(w[1], "a") || !strcmp(w[1], "b"))) {
        arg = w[1];
        rest = w[2];
    } else if (w[1]) {
        rest = w[2] ? g_strconcat(w[1], " ", w[2], NULL) : g_strdup(w[1]);
    }
    band = dv_band(arg);
    if (band < 0) {
        dv_reply(s, "err %s: no band is in DV mode", cmd);
        goto out;
    }
    if (!s->running) {
        dv_reply(s, "err %s: the DSP is not running", cmd);
        goto out;
    }
    if (!strcmp(cmd, "busy")) {
        static const uint8_t on = 1;

        dsp_queue(s, 0, 4 + band, 0xA0, &on, 1);
    } else if (!strcmp(cmd, "end")) {
        dsp_queue(s, 0, 4 + band, 0xA1, NULL, 0);
    } else if (!strcmp(cmd, "header")) {
        uint8_t h[41], ev = 0;
        uint16_t crc;

        if (!rest || parse_hex(rest, h, 39) != 39) {
            dv_reply(s, "err header: 39 bytes of hex expected");
            goto out;
        }
        crc = dstar_crc(h, 39);
        h[39] = crc & 0xFF;
        h[40] = crc >> 8;
        address_space_write(&address_space_memory, BAND_BLOCK(band) + 0x10,
                            MEMTXATTRS_UNSPECIFIED, h, sizeof(h));
        dsp_queue(s, 0, 4 + band, 0xA4, &ev, 1);
    } else if (!strcmp(cmd, "message")) {
        uint8_t m[20], ev = 1;
        size_t n = rest ? MIN(strlen(rest), sizeof(m)) : 0;

        memset(m, ' ', sizeof(m));
        memcpy(m, rest ? rest : "", n);
        address_space_write(&address_space_memory, BAND_BLOCK(band) + 0x39,
                            MEMTXATTRS_UNSPECIFIED, m, sizeof(m));
        dsp_queue(s, 0, 4 + band, 0xA4, &ev, 1);
    } else {
        dv_reply(s, "err unknown command %s", cmd);
        goto out;
    }
    dsp_rearm(s);
    dv_reply(s, "ok %s %c", cmd, band ? 'b' : 'a');
out:
    if (rest && rest != w[2]) {
        g_free((char *)rest);
    }
}

static int dv_can_receive(void *opaque)
{
    return 64;
}

static void dv_receive(void *opaque, const uint8_t *buf, int size)
{
    DspState *s = opaque;

    for (int i = 0; i < size; i++) {
        if (buf[i] == '\n' || buf[i] == '\r') {
            s->line[s->llen] = 0;
            s->llen = 0;
            dv_line(s, s->line);
        } else if (s->llen < (int)sizeof(s->line) - 1) {
            s->line[s->llen++] = buf[i];
        }
    }
}

static void dsp_realize(DeviceState *dev, Error **errp)
{
    DspState *s = THD74_DSP(dev);

    qemu_chr_fe_set_handlers(&s->chr, dv_can_receive, dv_receive, NULL, NULL, s, NULL, true);
}

static const Property dsp_props[] = {
    DEFINE_PROP_CHR("chardev", DspState, chr),
    DEFINE_PROP_BOOL("sim", DspState, sim, false),
    DEFINE_PROP_BOOL("sim-cache", DspState, sim_cache, false),
    DEFINE_PROP_STRING("overlay", DspState, overlay),
    DEFINE_PROP_UINT8("audio-in-ser", DspState, ain_ser, 0),
    DEFINE_PROP_UINT8("audio-in-slot", DspState, ain_slot, 0),
    DEFINE_PROP_INT32("audio-in-shift", DspState, ain_shift, 16),
    DEFINE_PROP_BOOL("audio-out-gate", DspState, aout_gate, false),
};

static void dsp_class_init(ObjectClass *oc, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), dsp_reset);
    DEVICE_CLASS(oc)->realize = dsp_realize;
    device_class_set_props(DEVICE_CLASS(oc), dsp_props);
    object_class_property_add_str(oc, "poke", NULL, dsp_set_poke);
    object_class_property_add_str(oc, "post", NULL, dsp_set_post);
    object_class_property_add_str(oc, "stats", dsp_get_stats, NULL);
    object_class_property_add_str(oc, "profile", NULL, dsp_set_profile);
    object_class_property_add_str(oc, "audio-in", NULL, dsp_set_audio_in);
    object_class_property_add_str(oc, "watch", NULL, dsp_set_watch);
    object_class_property_add_str(oc, "audio-out", NULL, dsp_set_audio_out);
    object_class_property_add_str(oc, "probe", NULL, dsp_set_probe);
}

static const TypeInfo dsp_info = {
    .name = TYPE_THD74_DSP,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(DspState),
    .instance_init = dsp_init,
    .class_init = dsp_class_init,
};

static void dsp_register(void)
{
    type_register_static(&dsp_info);
}

type_init(dsp_register)
