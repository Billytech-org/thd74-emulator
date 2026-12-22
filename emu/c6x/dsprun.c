/*
 * dsprun: run the TH-D74 DSP program on the C674x core with the DSP subsystem
 * (qemu-machine/src/c6x_dsp.c) and a minimal ARM side, and measure CPU load.
 *
 *   dsprun [options] dsp.elf
 *     -s SECONDS        simulated time (default 2)
 *     -m CYC:T,C[,HEX]  at cycle CYC, post ARM->DSP message type T command C
 *                       (hex numbers) with payload HEX; repeatable
 *     -p FILE           write a PC profile of busy cycles (32-byte blocks) to FILE
 *     -P CYC            start the profile at cycle CYC (default 0)
 *     -c                count L1 cache misses and estimate their stall cycles
 *     -w ADDR LEN       log the first 400000 loads/stores in [ADDR, ADDR+LEN) (hex)
 *     -W CYC            start that log at cycle CYC (default 0)
 *     -b ADDR           print the registers the first time execution reaches ADDR (hex)
 *     -B CYC            arm -b only from cycle CYC (default 0)
 *     -H N              report the first N hits of -b, not just one
 *     -v                log device accesses and mailbox traffic
 *     -t CYC            instruction trace from cycle CYC (stderr)
 *     -D ADDR LEN FILE  at the end, write LEN bytes of DSP memory from ADDR (hex) to FILE
 *                       (repeatable, up to 4)
 *     -X ELF            overlay: after the DSP image (and after a replay's reset images or a
 *                       -L state) also load the allocated sections of ELF (repeatable, up to 4).
 *                       Code that is not part of this repository, e.g. a patched-in module,
 *                       stays a separate file loaded at run time. Replayed ARM writes that
 *                       land on an overlay are counted and reported.
 *     -E ADDR VALUE     write the 32-bit VALUE (hex) to ADDR (hex) wherever -X overlays are applied,
 *                       after them (repeatable, up to 8): a setting inside a patched-in module, say
 *     -K ADDR LEN       with -r: do not apply replayed memory changes inside [ADDR, ADDR+LEN) (hex;
 *                       repeatable, up to 8). The recording's 'M' records hold every change to shared
 *                       RAM and the DDR window, the DSP's own writes included. When an overlay changes
 *                       what the DSP writes to memory that only the DSP writes (a voice ring, say), the
 *                       replay would put the recorded values back over it; -K keeps the live ones.
 *
 *   Replay of a QEMU run (a D-STAR call, say), deterministic, for benchmarks:
 *     -r FILE           replay the inputs QEMU recorded with THD74_DSP_REC=FILE
 *                       (thd74_dsp.c): memory images at reset, shared-RAM and DDR
 *                       changes, CHIPSIG events, device reads, audio-in start/stop.
 *                       -s counts from cycle 0 as before; the ARM side only prints
 *                       the DSP's messages (the recording takes them).
 *     -i FILE           the audio-in file QEMU played (s16le mono)
 *     -o FILE           write audio-out (s32le frames of 4, as QEMU's audio-out)
 *     -S CYC FILE       save the state at the first quiet moment (IDLE, nothing in
 *                       flight) at or after cycle CYC to FILE, and stop
 *     -L FILE           start from a state saved with -S (same -r file)
 *     -T CYC            print the wall time from the first chunk at or after CYC to
 *                       the end of the run (stderr)
 *
 * The ARM side: SYSCFG CHIPSIG (bit 1 "DSP took the ARM's message", bit 2
 * "message from the DSP", bit 3 ARM -> DSP), the mailboxes in shared RAM
 * (ARM->DSP at 0x80000000, DSP->ARM at 0x80000080; see thd74_dsp.c). DSP
 * messages are printed and acknowledged. Other registers outside the DSP
 * subsystem read back what was written.
 *
 * Load = 1 - (cycles in IDLE) / (cycles), per simulated second. The ARM side here
 * does not configure the bands; for radio states use QEMU (thd74-dsp.sim=on).
 *
 * Build (from emu/c6x, S=../../qemu-machine/src):
 *   gcc -O2 -I$S -o ../build/c6x/dsprun dsprun.c $S/c6x_dsp.c $S/c674x.c -lm
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>
#include <time.h>
#include "c6x_dsp.h"

#define CPU_HZ 288000000.0
#define L2_BASE 0x11800000u
#define SH_BASE 0x80000000u
#define DDR_BASE 0xc0000000u
#define CHIPSIG 0x01c14174u
#define CHIPSIG_CLR 0x01c14178u

static uint8_t *l2, *shram, *ddr;
static C6xDsp dsp;
static int verbose;
static uint32_t chipsig;
static uint64_t trace_from = UINT64_MAX;

/* replay (-r) */
static FILE *rec;
static bool replay, rec_have, rec_running;
static uint64_t rec_cyc;            /* cycle of the next record */
static int rec_type;
static long rec_off;                /* file offset of the next record */
static struct { uint32_t a, v; } rx[256];
static int nrx;
static int16_t *ain;
static size_t ain_n;
static FILE *aout;
static struct {
    uint64_t ain_pos;
    int32_t aout_frame[4];
    uint8_t ain_on, ain_ser, ain_slot, ain_shift, aout_on;
} rp;

/* registers outside the subsystem: a small store */
static struct { uint32_t a, v; } ext[4096];
static int next_;

static uint32_t *ext_slot(uint32_t a, bool create)
{
    for (int i = 0; i < next_; i++) {
        if (ext[i].a == a) {
            return &ext[i].v;
        }
    }
    if (!create || next_ >= 4096) {
        return NULL;
    }
    ext[next_].a = a;
    ext[next_].v = 0;
    if (verbose) {
        fprintf(stderr, "dsprun: first use of %08x\n", a);
    }
    return &ext[next_++].v;
}

static void set_chipsig(uint32_t bits);

static uint32_t ext_read(void *o, uint32_t a, int size)
{
    if (replay) {
        for (int i = 0; i < nrx; i++) {
            if (rx[i].a == a) {
                return rx[i].v;
            }
        }
    }
    if (a == CHIPSIG || a == CHIPSIG_CLR) {
        return chipsig;
    }
    uint32_t *p = ext_slot(a & ~3u, false);
    return p ? *p : 0;
}

static void ext_write(void *o, uint32_t a, uint32_t v, int size)
{
    if (verbose && (a >> 12) == 0x01c14) {
        fprintf(stderr, "[%11llu] DSP writes SYSCFG0+%03x = %08x (pc %08x)\n",
                (unsigned long long)dsp.cpu.cycle, a & 0xfff, v, dsp.cpu.pc);
    }
    if (a == CHIPSIG) {
        set_chipsig(v & 0x1f);
        return;
    }
    if (a == CHIPSIG_CLR) {
        chipsig &= ~v;
        return;
    }
    uint32_t *p = ext_slot(a & ~3u, true);
    if (p) {
        *p = v;
    }
}

static void dlog(void *o, const char *m)
{
    fprintf(stderr, "[%11llu] %s\n", (unsigned long long)dsp.cpu.cycle, m);
}

/* ---------------------------------------------------------------- ARM side */

static uint32_t rd32(uint32_t a) { return c674x_rd(&dsp.cpu, a, 4); }
static void wr32(uint32_t a, uint32_t v) { c674x_wr(&dsp.cpu, a, v, 4); }

static uint64_t dsp_msgs, took;

static void arm_take_message(void)
{
    uint32_t h = rd32(SH_BASE + 0x80);
    if (h & 0x80) {
        int len = h >> 24;
        printf("[%11llu] DSP->ARM type %u cmd %02x seq %u len %u:",
               (unsigned long long)dsp.cpu.cycle, h & 15, (h >> 8) & 0xff, (h >> 16) & 0xff, len);
        for (int i = 0; i < len && i < 0x7c; i++) {
            printf(" %02x", c674x_rd(&dsp.cpu, SH_BASE + 0x84 + i, 1));
        }
        printf("\n");
        if (!replay) {                          /* replay: the recording takes it */
            wr32(SH_BASE + 0x80, h & ~0x80u);
        }
        dsp_msgs++;
    }
}

static void set_chipsig(uint32_t bits)
{
    uint32_t rise = bits & ~chipsig;
    if (replay) {
        /* events and CHIPSIG reads come from the recording */
        if (bits & 4) {
            arm_take_message();
        }
        return;
    }
    chipsig |= bits;
    if (rise & 2) {                             /* DSP took the ARM's message */
        took++;
        chipsig &= ~2u;
        if (verbose) {
            dlog(NULL, "CHIPSIG1: DSP took the ARM's message");
        }
    }
    if (rise & 4) {                             /* message from the DSP */
        arm_take_message();
        chipsig &= ~4u;
    }
    if (bits & 8) {                             /* every write of 1 (see thd74_dsp.c) */
        c6x_dsp_event(&dsp, C6X_DSP_EVT_CHIPINT3);
    }
    if (bits & 16) {
        c674x_set_irq(&dsp.cpu, 1, 1);          /* NMI */
    }
}

typedef struct { uint64_t at; int type, cmd, len; uint8_t data[0x7c]; bool sent; } Msg;
static Msg msgs[64];
static int nmsgs;
static uint8_t seq;

static void arm_post_due(void)
{
    for (int i = 0; i < nmsgs; i++) {
        Msg *m = &msgs[i];
        if (m->sent || dsp.cpu.cycle < m->at) {
            continue;
        }
        if (rd32(SH_BASE) & 0x80) {
            return;                             /* mailbox busy: try later */
        }
        for (int k = 0; k < m->len; k++) {
            c674x_wr(&dsp.cpu, SH_BASE + 4 + k, m->data[k], 1);
        }
        wr32(SH_BASE, (m->type & 15) | 0x80 | m->cmd << 8 | (uint32_t)++seq << 16 |
             (uint32_t)m->len << 24);
        printf("[%11llu] ARM->DSP type %d cmd %02x len %d\n", (unsigned long long)dsp.cpu.cycle,
               m->type, m->cmd, m->len);
        m->sent = true;
        set_chipsig(8);                         /* stays set: nobody clears it */
        return;
    }
}

static void parse_msg(const char *s)
{
    Msg *m = &msgs[nmsgs++];
    char hex[300] = "";
    memset(m, 0, sizeof(*m));
    if (sscanf(s, "%llu:%x,%x,%299s", (unsigned long long *)&m->at, &m->type, &m->cmd, hex) < 3) {
        fprintf(stderr, "bad -m %s\n", s);
        exit(2);
    }
    for (int i = 0; hex[2 * i] && hex[2 * i + 1] && i < 0x7c; i++) {
        unsigned v;
        sscanf(hex + 2 * i, "%2x", &v);
        m->data[m->len++] = v;
    }
}

/* ------------------------------------------------------------------ loader */

static uint32_t load_elf(const char *path)
{
    FILE *f = fopen(path, "rb");
    long len;
    uint8_t *b;
    if (!f) {
        perror(path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc(len);
    if (fread(b, 1, len, f) != (size_t)len) {
        exit(1);
    }
    fclose(f);
    uint32_t entry = *(uint32_t *)(b + 24), phoff = *(uint32_t *)(b + 28);
    int phnum = *(uint16_t *)(b + 44);
    for (int i = 0; i < phnum; i++) {
        uint32_t *p = (uint32_t *)(b + phoff + 32 * i);
        if (p[0] == 1) {
            for (uint32_t k = 0; k < p[4]; k++) {
                c674x_wr(&dsp.cpu, p[2] + k, b[p[1] + k], 1);
            }
        }
    }
    free(b);
    return entry;
}

static int nwatch;
static uint64_t watch_from;
static void watch(C674x *c, uint32_t a, int size, bool ld)
{
    if (c->cycle >= watch_from && nwatch++ < 400000) {
        fprintf(stderr, "[%11llu] %s %08x (+%3u) size %d at pc %08x\n",
                (unsigned long long)c->cycle, ld ? "load " : "store", a, a - c->watch_lo, size, c->pc);
    }
}

static void tr(C674x *c, const C6xInsn *const *ep, int n)
{
    char buf[128];
    if (c->cycle < trace_from) {
        return;
    }
    for (int i = 0; i < n; i++) {
        c674x_disasm(ep[i], buf, sizeof(buf));
        fprintf(stderr, "%10llu %08x %s %s\n", (unsigned long long)c->cycle, ep[i]->addr,
                i ? "||" : "  ", buf);
    }
}

/* ------------------------------------------------------------------ replay */

static uint8_t *host_ptr(uint32_t a, uint32_t len)
{
    if (a - L2_BASE < 0x40000 && a - L2_BASE + len <= 0x40000) return l2 + (a - L2_BASE);
    if (a - SH_BASE < 0x20000 && a - SH_BASE + len <= 0x20000) return shram + (a - SH_BASE);
    if (a - DDR_BASE < 0x4000000 && a - DDR_BASE + len <= 0x4000000) return ddr + (a - DDR_BASE);
    fprintf(stderr, "dsprun: replay: no RAM at %08x+%x\n", a, len);
    exit(1);
}

/* -X overlays: allocated sections of extra ELF files, applied over the DSP image */
#define MAX_OV 4
static struct { const char *path; uint8_t *img; uint32_t len; uint32_t lo[32], hi[32]; int nseg; } ov[MAX_OV];
static int nov;
static uint64_t ov_hits;
static struct { uint32_t a, n; const char *path; } dumps[4];
static int ndumps;

static void ov_read(int k)
{
    FILE *f = fopen(ov[k].path, "rb");
    long len;
    if (!f) {
        perror(ov[k].path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    ov[k].img = malloc(len);
    ov[k].len = (uint32_t)len;
    if (fread(ov[k].img, 1, len, f) != (size_t)len || len < 52 || memcmp(ov[k].img, "\177ELF", 4)) {
        fprintf(stderr, "dsprun: -X %s: not an ELF file\n", ov[k].path);
        exit(1);
    }
    fclose(f);
}

#define MAX_POKE 8
static struct { uint32_t a, v; } pokes[MAX_POKE];
static int npoke;

static void ov_apply(void)
{
    for (int k = 0; k < nov; k++) {
        uint32_t seg[32][2];
        const char *err;
        int n = c6x_dsp_overlay(&dsp, ov[k].img, ov[k].len, seg, 32, &err);
        if (n < 0) {
            fprintf(stderr, "dsprun: -X %s: %s\n", ov[k].path, err);
            exit(1);
        }
        ov[k].nseg = n < 32 ? n : 32;
        for (int i = 0; i < ov[k].nseg; i++) {
            ov[k].lo[i] = seg[i][0];
            ov[k].hi[i] = seg[i][1];
        }
    }
    for (int k = 0; k < npoke; k++) {
        uint8_t *p = host_ptr(pokes[k].a, 4);
        if (!p) {
            fprintf(stderr, "dsprun: -E %08x: not DSP memory\n", pokes[k].a);
            exit(1);
        }
        memcpy(p, &pokes[k].v, 4);
    }
}

/* -K: ranges where replayed memory changes are not applied */
#define MAX_KEEP 8
static struct { uint32_t lo, hi; } keep[MAX_KEEP];
static int nkeep;
static uint64_t keep_skipped;

static int kept(uint32_t a)
{
    for (int k = 0; k < nkeep; k++) {
        if (a - keep[k].lo < keep[k].hi - keep[k].lo) {
            return 1;
        }
    }
    return 0;
}

/* a replayed write [a, a+n): does it touch an overlay? */
static void ov_check(uint32_t a, uint32_t n)
{
    for (int k = 0; k < nov; k++) {
        for (int i = 0; i < ov[k].nseg; i++) {
            if (a < ov[k].hi[i] && a + n > ov[k].lo[i]) {
                if (!ov_hits++) {
                    fprintf(stderr, "dsprun: replay writes %08x+%x over the -X image %s\n", a, n, ov[k].path);
                }
            }
        }
    }
}

static void rec_read(void *p, size_t n)
{
    if (fread(p, 1, n, rec) != n) {
        fprintf(stderr, "dsprun: replay: short record\n");
        exit(1);
    }
}

/* read the next record's header */
static void rec_peek(void)
{
    rec_off = ftell(rec);
    rec_type = fgetc(rec);
    rec_have = rec_type != EOF && fread(&rec_cyc, 8, 1, rec) == 1;
}

static void rec_apply(void)
{
    uint32_t a, n, v, entry;
    uint8_t b[4];

    switch (rec_type) {
    case 'R':
        rec_read(&entry, 4);
        rec_read(l2, 0x40000);
        rec_read(shram, 0x20000);
        rec_read(host_ptr(0xc2000000u, 0xa0000), 0xa0000);
        ov_apply();
        c6x_dsp_reset(&dsp, entry);
        rec_running = true;
        break;
    case 'H':
        rec_running = false;
        break;
    case 'M':
        rec_read(&a, 4);
        rec_read(&n, 4);
        if (nkeep) {
            uint8_t *t = malloc(n), *p = host_ptr(a, n);
            rec_read(t, n);
            for (uint32_t i = 0; i < n; i++) {
                if (kept(a + i)) {
                    keep_skipped++;
                } else {
                    p[i] = t[i];
                }
            }
            free(t);
        } else {
            rec_read(host_ptr(a, n), n);
        }
        if (nov) {
            ov_check(a, n);
        }
        break;
    case 'E':
        rec_read(&v, 4);
        if (v & 1) c6x_dsp_event(&dsp, C6X_DSP_EVT_CHIPINT2);
        if (v & 2) c6x_dsp_event(&dsp, C6X_DSP_EVT_CHIPINT3);
        if (v & 4) c674x_set_irq(&dsp.cpu, 1, 1);
        break;
    case 'X': {
        int i;
        rec_read(&a, 4);
        rec_read(&n, 4);
        rec_read(&v, 4);
        for (i = 0; i < nrx && rx[i].a != a; i++) {
        }
        if (i == nrx && nrx < 256) {
            nrx++;
        }
        rx[i].a = a;
        rx[i].v = v;
        break;
    }
    case 'A':
        rec_read(b, 4);
        rp.ain_on = b[0] && ain;
        rp.ain_ser = b[1];
        rp.ain_slot = b[2];
        rp.ain_shift = b[3];
        rp.ain_pos = 0;
        break;
    case 'O':
        rec_read(b, 1);
        rp.aout_on = b[0];
        memset(rp.aout_frame, 0, sizeof(rp.aout_frame));
        break;
    default:
        fprintf(stderr, "dsprun: replay: bad record type %d at %ld\n", rec_type, rec_off);
        exit(1);
    }
    rec_peek();
}

static uint32_t audio_in(void *o, int slot, int ser)
{
    if (!rp.ain_on || ser != rp.ain_ser || slot != rp.ain_slot) {
        return 0;
    }
    if (rp.ain_pos >= ain_n) {
        rp.ain_on = 0;
        return 0;
    }
    return (uint32_t)(int32_t)ain[rp.ain_pos++] << rp.ain_shift;
}

/* as thd74_dsp.c sim_audio_out */
static void audio_out(void *o, int slot, int ser, uint32_t v)
{
    C6xDsp *d = &dsp;
    if (!rp.aout_on || !aout || slot > 1 || !d->mcasp.ntx) {
        return;
    }
    rp.aout_frame[(ser == d->mcasp.tx_ser[0] ? 0 : 1) * 2 + slot] = (int32_t)v;
    if (ser == d->mcasp.tx_ser[d->mcasp.ntx - 1] && slot == d->mcasp.nslots - 1) {
        fwrite(rp.aout_frame, sizeof(rp.aout_frame), 1, aout);
        memset(rp.aout_frame, 0, sizeof(rp.aout_frame));
    }
}

/*
 * Saved state (-S/-L). Taken only when the CPU is in IDLE with nothing in
 * flight, so the CPU part is its registers; the C674x struct itself is not
 * saved and may change between simulator versions.
 */
typedef struct {
    uint32_t magic, cr_count;
    uint32_t r[64], cr[CR_COUNT], pc, tsch_latch;
    uint64_t cycle, tsc_base, insns, packets, nop_cycles, idle_cycles, ints_taken;
    long rec_off;
    uint8_t rec_running;
    uint32_t chipsig, nrx, next_, dev_len;
    uint8_t seq;
    uint64_t dsp_msgs, took;
    uint64_t last[5];
} SaveHdr;

static uint64_t rep_last[5];        /* idle, cycles, ints, frames, edma at the last report */

#define DEV_OFF offsetof(C6xDsp, cpu_hz)
#define DEV_LEN (offsetof(C6xDsp, prof) - offsetof(C6xDsp, cpu_hz))

static bool quiet(void)
{
    const C674x *c = &dsp.cpu;
    return rec_running && c->idle && !c->npend && !c->nbr && !c->ndfr && !c->sp.active &&
           !c->nop_left;
}

static void save_state(const char *path)
{
    FILE *f = fopen(path, "wb");
    SaveHdr h = { .magic = 0x53343744, .cr_count = CR_COUNT };
    if (!f) {
        perror(path);
        exit(1);
    }
    memcpy(h.r, dsp.cpu.r, sizeof(h.r));
    memcpy(h.cr, dsp.cpu.cr, sizeof(h.cr));
    h.pc = dsp.cpu.pc;
    h.tsch_latch = dsp.cpu.tsch_latch;
    h.cycle = dsp.cpu.cycle;
    h.tsc_base = dsp.cpu.tsc_base;
    h.insns = dsp.cpu.insns;
    h.packets = dsp.cpu.packets;
    h.nop_cycles = dsp.cpu.nop_cycles;
    h.idle_cycles = dsp.cpu.idle_cycles;
    h.ints_taken = dsp.cpu.ints_taken;
    h.rec_off = rec_off;
    h.rec_running = rec_running;
    h.chipsig = chipsig;
    h.nrx = nrx;
    h.next_ = next_;
    h.dev_len = DEV_LEN;
    h.seq = seq;
    h.dsp_msgs = dsp_msgs;
    h.took = took;
    memcpy(h.last, rep_last, sizeof(h.last));
    fwrite(&h, sizeof(h), 1, f);
    fwrite((uint8_t *)&dsp + DEV_OFF, DEV_LEN, 1, f);
    fwrite(&rp, sizeof(rp), 1, f);
    fwrite(rx, sizeof(rx[0]), nrx, f);
    fwrite(ext, sizeof(ext[0]), next_, f);
    fwrite(l2, 0x40000, 1, f);
    fwrite(shram, 0x20000, 1, f);
    for (uint32_t pg = 0; pg < 0x4000000 / 4096; pg++) {
        static const uint8_t zero[4096];
        if (memcmp(ddr + 4096 * pg, zero, 4096)) {
            fwrite(&pg, 4, 1, f);
            fwrite(ddr + 4096 * pg, 4096, 1, f);
        }
    }
    fclose(f);
}

static void load_state(const char *path)
{
    FILE *f = fopen(path, "rb");
    SaveHdr h;
    uint32_t pg;
    bool ok;
    if (!f) {
        perror(path);
        exit(1);
    }
    ok = fread(&h, sizeof(h), 1, f) == 1 && h.magic == 0x53343744 && h.cr_count == CR_COUNT &&
         h.dev_len == DEV_LEN && h.nrx <= 256 && h.next_ <= 4096;
    ok = ok && fread((uint8_t *)&dsp + DEV_OFF, DEV_LEN, 1, f) == 1 &&
         fread(&rp, sizeof(rp), 1, f) == 1 &&
         fread(rx, sizeof(rx[0]), h.nrx, f) == h.nrx &&
         fread(ext, sizeof(ext[0]), h.next_, f) == h.next_ &&
         fread(l2, 0x40000, 1, f) == 1 && fread(shram, 0x20000, 1, f) == 1;
    while (ok && fread(&pg, 4, 1, f) == 1) {
        ok = pg < 0x4000000 / 4096 && fread(ddr + 4096 * pg, 4096, 1, f) == 1;
    }
    fclose(f);
    if (!ok) {
        fprintf(stderr, "dsprun: %s: not a saved state of this build\n", path);
        exit(1);
    }
    memcpy(dsp.cpu.r, h.r, sizeof(h.r));
    memcpy(dsp.cpu.cr, h.cr, sizeof(h.cr));
    dsp.cpu.pc = h.pc;
    dsp.cpu.tsch_latch = h.tsch_latch;
    dsp.cpu.cycle = h.cycle;
    dsp.cpu.tsc_base = h.tsc_base;
    dsp.cpu.insns = h.insns;
    dsp.cpu.packets = h.packets;
    dsp.cpu.nop_cycles = h.nop_cycles;
    dsp.cpu.idle_cycles = h.idle_cycles;
    dsp.cpu.ints_taken = h.ints_taken;
    dsp.cpu.idle = true;
    c674x_flush_decode(&dsp.cpu);
    rec_running = h.rec_running;
    chipsig = h.chipsig;
    nrx = h.nrx;
    next_ = h.next_;
    seq = h.seq;
    dsp_msgs = h.dsp_msgs;
    took = h.took;
    memcpy(rep_last, h.last, sizeof(h.last));
    fseek(rec, h.rec_off, SEEK_SET);
    rec_peek();
}

/* -------------------------------------------------------------------- main */

int main(int argc, char **argv)
{
    double secs = 2;
    int cache = 0;
    uint32_t wlo = 0, whi = 0, bpa = 0;
    uint64_t bp_from = 0; int bp_hits = 1, bp_armed = 0;
    C6xCacheSim last_k;
    uint64_t prof_from = 0;
    const char *path = NULL, *prof_path = NULL;
    const char *rec_path = NULL, *ain_path = NULL, *aout_path = NULL, *save_path = NULL;
    const char *load_path = NULL;
    uint64_t save_from = 0, time_from = UINT64_MAX, t_cyc0 = 0;
    struct timespec t_start = { 0, 0 };
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-s") && i + 1 < argc) secs = atof(argv[++i]);
        else if (!strcmp(argv[i], "-r") && i + 1 < argc) rec_path = argv[++i];
        else if (!strcmp(argv[i], "-i") && i + 1 < argc) ain_path = argv[++i];
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) aout_path = argv[++i];
        else if (!strcmp(argv[i], "-L") && i + 1 < argc) load_path = argv[++i];
        else if (!strcmp(argv[i], "-T") && i + 1 < argc) time_from = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "-S") && i + 2 < argc) {
            save_from = strtoull(argv[++i], NULL, 0);
            save_path = argv[++i];
        }
        else if (!strcmp(argv[i], "-m") && i + 1 < argc) parse_msg(argv[++i]);
        else if (!strcmp(argv[i], "-p") && i + 1 < argc) prof_path = argv[++i];
        else if (!strcmp(argv[i], "-P") && i + 1 < argc) prof_from = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "-t") && i + 1 < argc) trace_from = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "-X") && i + 1 < argc && nov < MAX_OV) ov[nov++].path = argv[++i];
        else if (!strcmp(argv[i], "-E") && i + 2 < argc && npoke < MAX_POKE) {
            pokes[npoke].a = strtoul(argv[i + 1], 0, 16);
            pokes[npoke].v = strtoul(argv[i + 2], 0, 16);
            npoke++; i += 2;
        }
        else if (!strcmp(argv[i], "-K") && i + 2 < argc && nkeep < MAX_KEEP) {
            keep[nkeep].lo = strtoul(argv[i + 1], 0, 16);
            keep[nkeep].hi = keep[nkeep].lo + strtoul(argv[i + 2], 0, 16);
            nkeep++; i += 2;
        }
        else if (!strcmp(argv[i], "-D") && i + 3 < argc && ndumps < 4) {
            dumps[ndumps].a = strtoul(argv[++i], NULL, 16);
            dumps[ndumps].n = strtoul(argv[++i], NULL, 16);
            dumps[ndumps++].path = argv[++i];
        }
        else if (!strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "-c")) cache = 1;
        else if (!strcmp(argv[i], "-b") && i + 1 < argc) bpa = strtoul(argv[++i], NULL, 16);
        else if (!strcmp(argv[i], "-B") && i + 1 < argc) bp_from = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "-H") && i + 1 < argc) bp_hits = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-W") && i + 1 < argc) watch_from = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "-w") && i + 2 < argc) {
            wlo = strtoul(argv[++i], NULL, 16);
            whi = wlo + strtoul(argv[++i], NULL, 16);
        }
        else path = argv[i];
    }
    if (!path && !rec_path) {
        fprintf(stderr, "usage: dsprun [-s SECONDS] [-m CYC:T,C[,HEX]] [-p FILE] [-v] [-t CYC] dsp.elf\n"
                        "       dsprun -r REC [-i AUDIO_IN] [-o AUDIO_OUT] [-S CYC FILE | -L FILE] "
                        "[-T CYC] [-s SECONDS] ...\n");
        return 2;
    }
    if ((save_path || load_path) && !rec_path) {
        fprintf(stderr, "dsprun: -S and -L need -r\n");
        return 2;
    }
    l2 = calloc(1, 0x40000);
    shram = calloc(1, 0x20000);
    ddr = calloc(1, 0x4000000);
    for (int k = 0; k < nov; k++) {
        ov_read(k);
    }
    /* replay: L2 at its local address too, as QEMU maps it */
    static const uint32_t ram[4][2] = { { L2_BASE, 0x40000 }, { SH_BASE, 0x20000 },
                                        { DDR_BASE, 0x4000000 }, { 0x00800000, 0x40000 } };
    uint8_t *host[4] = { l2, shram, ddr, l2 };
    C6xDspHooks h = { .ext_read = ext_read, .ext_write = ext_write, .log = dlog };
    if (rec_path) {
        replay = true;
        rec = fopen(rec_path, "rb");
        if (!rec) {
            perror(rec_path);
            return 1;
        }
        if (ain_path) {
            FILE *f = fopen(ain_path, "rb");
            long len;
            if (!f) {
                perror(ain_path);
                return 1;
            }
            fseek(f, 0, SEEK_END);
            len = ftell(f);
            fseek(f, 0, SEEK_SET);
            ain = malloc(len + 2);
            ain_n = fread(ain, 2, len / 2, f);
            fclose(f);
        }
        if (aout_path && !(aout = fopen(aout_path, "wb"))) {
            perror(aout_path);
            return 1;
        }
        h.audio_in = audio_in;
        h.audio_out = audio_out;
    }
    c6x_dsp_init(&dsp, &h, CPU_HZ, ram, host, replay ? 4 : 3);
    if (replay) {
        rec_peek();
    } else {
        uint32_t entry = load_elf(path);
        ov_apply();
        c6x_dsp_reset(&dsp, entry);
    }
    if (cache) {
        c6x_dsp_cache_sim(&dsp, true);
        last_k = *dsp.cpu.cache;
    }
    if (bpa && dsp.cpu.cycle >= bp_from) {
        dsp.cpu.bp[dsp.cpu.nbp++] = bpa;
        bp_armed = 1;
    }
    if (whi) {
        dsp.cpu.watch_lo = wlo;
        dsp.cpu.watch_hi = whi;
        dsp.cpu.watch = watch;
    }
    if (trace_from != UINT64_MAX) {
        dsp.cpu.trace = tr;
    }

    const uint64_t chunk = 997, sec = (uint64_t)CPU_HZ;
    uint64_t total = (uint64_t)(secs * CPU_HZ);
#define last_idle rep_last[0]
#define last_cyc rep_last[1]
#define last_ints rep_last[2]
#define last_frames rep_last[3]
#define last_xfer rep_last[4]
    if (load_path) {
        load_state(load_path);
        ov_apply();
        if (whi) { /* the saved device state includes the core's watch fields */
            dsp.cpu.watch_lo = wlo;
            dsp.cpu.watch_hi = whi;
            dsp.cpu.watch = watch;
        }
    }
    while (dsp.cpu.cycle < total && !dsp.cpu.halted) {
        uint64_t c0 = dsp.cpu.cycle;
        if (replay) {
            uint64_t stop = total;
            while (rec_have && rec_cyc <= dsp.cpu.cycle) {
                rec_apply();
            }
            if (!rec_running) {
                if (!rec_have) {
                    break;
                }
                dsp.cpu.cycle = rec_cyc;        /* not running: time stands still */
                continue;
            }
            if (time_from != UINT64_MAX && !t_start.tv_sec && dsp.cpu.cycle >= time_from) {
                clock_gettime(CLOCK_MONOTONIC, &t_start);
                t_cyc0 = dsp.cpu.cycle;
            }
            if (save_path && dsp.cpu.cycle >= save_from && quiet()) {
                save_state(save_path);
                printf("[%11llu] state saved to %s\n", (unsigned long long)dsp.cpu.cycle, save_path);
                break;
            }
            if (rec_have && rec_cyc < stop) {
                stop = rec_cyc;
            }
            if (stop > dsp.cpu.cycle + 72000) {
                stop = dsp.cpu.cycle + 72000;   /* QEMU's chunk: 0.25 ms */
            }
            c6x_dsp_run(&dsp, stop > dsp.cpu.cycle ? stop - dsp.cpu.cycle : 1);
        } else {
            arm_post_due();
            c6x_dsp_run(&dsp, chunk);
        }
        if (bpa && dsp.cpu.pc == bpa && dsp.cpu.nbp) {
            printf("[%11llu] at %08x:", (unsigned long long)dsp.cpu.cycle, bpa);
            for (int r = 0; r < 16; r++) printf(" A%d=%08x", r, dsp.cpu.r[r]);
            for (int r = 0; r < 16; r++) printf(" B%d=%08x", r, dsp.cpu.r[32 + r]);
            printf("\n");
            for (int r = 0; r < 2; r++) {       /* words at A4 and B4 when in L2 */
                uint32_t a = dsp.cpu.r[r ? 36 : 4];
                if (a - L2_BASE < 0x40000 - 32) {
                    printf("  *%08x:", a);
                    for (int k = 0; k < 8; k++) printf(" %08x", *(uint32_t *)(l2 + a - L2_BASE + 4 * k));
                    printf("\n");
                }
            }
            if (--bp_hits <= 0) {
                dsp.cpu.nbp = 0;                /* first N hits only */
            } else {
                dsp.cpu.bp_skip = true;         /* step past this hit */
            }
        }
        if (bpa && !bp_armed && dsp.cpu.cycle >= bp_from) {
            dsp.cpu.bp[dsp.cpu.nbp++] = bpa;
            bp_armed = 1;
        }
        if (prof_path && !dsp.prof.step && dsp.cpu.cycle >= prof_from) {
            c6x_dsp_profile(&dsp, 997);
        }
        if (dsp.cpu.cycle / sec != c0 / sec || dsp.cpu.cycle >= total) {
            uint64_t dc = dsp.cpu.cycle - last_cyc, di = dsp.cpu.idle_cycles - last_idle;
            printf("[%11llu] t=%.2f s  load %5.1f %%  idle %llu of %llu cycles  frames %llu  "
                   "edma %llu  ints %llu\n",
                   (unsigned long long)dsp.cpu.cycle, dsp.cpu.cycle / CPU_HZ,
                   100.0 * (1.0 - (double)di / dc), (unsigned long long)di, (unsigned long long)dc,
                   (unsigned long long)(dsp.mcasp.frames - last_frames),
                   (unsigned long long)(dsp.edma.transfers - last_xfer),
                   (unsigned long long)(dsp.cpu.ints_taken - last_ints));
            if (cache) {
                char buf[256];
                uint64_t st = c6x_dsp_stall_estimate(&dsp, &last_k, buf, sizeof(buf));
                printf("              stalls (estimate) %.1f %% of the time: %s\n",
                       100.0 * st / dc, buf);
                last_k = *dsp.cpu.cache;
            }
            fflush(stdout);
            last_cyc = dsp.cpu.cycle;
            last_idle = dsp.cpu.idle_cycles;
            last_ints = dsp.cpu.ints_taken;
            last_frames = dsp.mcasp.frames;
            last_xfer = dsp.edma.transfers;
        }
    }
    if (t_start.tv_sec) {
        struct timespec t1;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double w = (t1.tv_sec - t_start.tv_sec) + (t1.tv_nsec - t_start.tv_nsec) / 1e9;
        double dt = (dsp.cpu.cycle - t_cyc0) / CPU_HZ;
        fprintf(stderr, "dsprun: timed %.3f s of DSP time from cycle %llu in %.3f s wall "
                "(%.3fx real time)\n", dt, (unsigned long long)t_cyc0, w, dt / w);
    }
    if (aout) {
        fclose(aout);
    }
    if (dsp.cpu.halted) {
        printf("dsprun: DSP halted at pc %08x: %s\n", dsp.cpu.pc, dsp.cpu.halt_reason);
    }
    printf("dsprun: %llu cycles, %llu idle (%.1f %% load), %llu instructions, %llu interrupts, "
           "%llu DSP messages, %llu ARM messages taken\n",
           (unsigned long long)dsp.cpu.cycle, (unsigned long long)dsp.cpu.idle_cycles,
           100.0 * (1.0 - (double)dsp.cpu.idle_cycles / dsp.cpu.cycle),
           (unsigned long long)dsp.cpu.insns, (unsigned long long)dsp.cpu.ints_taken,
           (unsigned long long)dsp_msgs, (unsigned long long)took);
    if (verbose) {
        static const int sets[] = { 0, 1, 32, 33, 34, 35 };
        for (int i = 0; i < 6; i++) {
            const uint32_t *p = (const uint32_t *)(dsp.edma.param + 32 * sets[i]);
            printf("PaRAM %3d: OPT %08x SRC %08x A %u B %u DST %08x BIDX %d/%d LINK %04x BRLD %u "
                   "CIDX %d/%d CCNT %u\n", sets[i], p[0], p[1], p[2] & 0xffff, p[2] >> 16, p[3],
                   (int16_t)p[4], (int16_t)(p[4] >> 16), p[5] & 0xffff, p[5] >> 16,
                   (int16_t)p[6], (int16_t)(p[6] >> 16), p[7] & 0xffff);
        }
        printf("cache: L2CFG %08x L1PCFG %08x L1DCFG %08x; cacheable (MAR.PC=1):",
               dsp.cache[0], dsp.cache[0x20 / 4], dsp.cache[0x40 / 4]);
        for (int i = 0; i < 256; i++) {
            if (dsp.mar[i] & 1) {
                printf(" %02x000000", i);
            }
        }
        printf("\n");
    }
    if (prof_path) {
        FILE *f = fopen(prof_path, "w");
        if (f) {
            c6x_dsp_profile_write(&dsp, f);
            fclose(f);
        }
    }
    for (int k = 0; k < ndumps; k++) {
        FILE *f = fopen(dumps[k].path, "wb");
        if (!f || fwrite(host_ptr(dumps[k].a, dumps[k].n), 1, dumps[k].n, f) != dumps[k].n) {
            perror(dumps[k].path);
        }
        if (f) {
            fclose(f);
        }
    }
    if (nov && rec) {
        fprintf(stderr, "dsprun: -X: %llu replayed writes landed on overlays\n", (unsigned long long)ov_hits);
    }
    if (nkeep && rec) {
        fprintf(stderr, "dsprun: -K: %llu replayed bytes not applied\n", (unsigned long long)keep_skipped);
    }
    c6x_dsp_free(&dsp);
    return 0;
}
