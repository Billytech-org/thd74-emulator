/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * WebAssembly front end of the lite machine (wasm32-wasi reactor). The worker (web/engine/worker.js)
 * copies the flash image in, runs slices of virtual time and reads back the LCD and the flash.
 * No files, no sockets: everything goes through these exports.
 */
#include "../shim/qemu-shim-hw.h"
#include "../core/arm926.h"

#define X(name) __attribute__((export_name(#name))) name

void shim_input_key(int qcode, bool down);
void thd74_dsp_lite_poll(void);
extern int thd74_dsp_lite_share;
extern int thd74_dsp_lite_remote;
extern void (*thd74_dsp_lite_audio)(const int32_t *frame);

/* speaker channel (frame[0]) as s16 at 48 kHz, for the worker */
#define AUD_N 48000
static int16_t aud[AUD_N];
static uint32_t aud_w, aud_r;
static void lite_audio(const int32_t *frame)
{
    aud[aud_w % AUD_N] = frame[0] >> 16;
    aud_w++;
    if (aud_w - aud_r > AUD_N) aud_r = aud_w - AUD_N;      /* reader too slow: drop the oldest */
}
static int16_t aud_out[AUD_N];
int16_t *X(e_audio)(void) { return aud_out; }
/* move what is ready (at most AUD_N samples) to e_audio(); returns the count */
int X(e_audio_take)(void)
{
    int n = 0;
    while (aud_r != aud_w && n < AUD_N) aud_out[n++] = aud[aud_r++ % AUD_N];
    return n;
}
/* audio in (the worker's rx / mic PCM, s16 48 kHz) into the DSP's McASP0 AXR0 slot 0, as panel.py's mic */
extern int (*thd74_dsp_lite_audio_in)(int16_t *x);
#define AIN_N (48000 * 2)
static int16_t ain[AIN_N], ain_stage[8192];
static uint32_t ain_w, ain_r;
static int lite_audio_in(int16_t *x)
{
    if (ain_r == ain_w) return 0;
    *x = ain[ain_r++ % AIN_N];
    return 1;
}
int16_t *X(e_ain_buf)(void) { return ain_stage; }
uint32_t X(e_ain_max)(void) { return sizeof(ain_stage) / sizeof(ain_stage[0]); }
/* queue n samples from e_ain_buf(); at most 2 s are kept (the oldest go). Returns the samples queued in all */
uint32_t X(e_ain_push)(uint32_t n)
{
    if (n > sizeof(ain_stage) / sizeof(ain_stage[0])) n = sizeof(ain_stage) / sizeof(ain_stage[0]);
    for (uint32_t i = 0; i < n; i++) ain[ain_w++ % AIN_N] = ain_stage[i];
    if (ain_w - ain_r > AIN_N) ain_r = ain_w - AIN_N;
    thd74_dsp_lite_audio_in = lite_audio_in;
    return ain_w - ain_r;
}

static ArmCpu *cpu;
static uint8_t *flash;
static uint32_t flash_size;
static BlockBackend *flash_blk;
static int64_t idle_ns;
static char strbuf[4096];
static char outbuf[4096];
static int outlen;

#include "idle_hints.h"

static void serial_out(void *opaque, const uint8_t *buf, int len)
{
    (void)opaque; (void)buf; (void)len;                  /* debug UARTs: dropped in the web build */
}

void *X(e_alloc)(uint32_t n) { return g_malloc0(n); }
char *X(e_str)(void) { return strbuf; }
uint32_t X(e_strmax)(void) { return sizeof(strbuf); }

/*
 * flash image already copied to the buffer from e_alloc. machine: 0 = thd74, 1 = thd75, -1 = from the
 * firmware header at flash 0x200080 (EX-4409 TH-D74, EX-5210 TH-D75). returns 0 ok
 */
/* microSD card: sparse (64 KB chunks, made on first write), attached before e_load. The worker fills the chunks
 * the page kept (e_card_chunk(i, 1)) and takes back the ones the radio wrote (e_card_take_dirty) */
static BlockBackend *card_blk;
int X(e_card_new)(uint32_t size_mb)
{
    if (cpu || card_blk || !size_mb) return -1;
    card_blk = shim_drive_attach_sparse(IF_SD, 0, (uint64_t)size_mb << 20, "card");
    return 0;
}
uint32_t X(e_card_nchunk)(void) { return card_blk ? card_blk->nchunk : 0; }
uint8_t *X(e_card_chunk)(uint32_t i, int create) { return shim_blk_chunk(card_blk, i, create); }
int X(e_card_dirty)(void) { int d = card_blk && card_blk->dirty; if (card_blk) card_blk->dirty = false; return d; }
void X(e_card_mark)(uint32_t i) { if (card_blk && i < card_blk->nchunk && card_blk->chunk[i]) card_blk->chunk_dirty[i] = 1; }
int X(e_card_take_dirty)(uint32_t i)
{
    if (!card_blk || i >= card_blk->nchunk || !card_blk->chunk_dirty[i]) return 0;
    card_blk->chunk_dirty[i] = 0;
    return 1;
}

int X(e_load)(uint8_t *image, uint32_t size, int machine, int dsp)
{
    if (cpu) return -1;
    if (machine < 0)
        machine = size >= 0x200090 && !memcmp(image + 0x200080, "EX-5210", 7) ? 1 : 0;                                  /* one machine per instance */
    if (dsp) {                                           /* the DSP simulator: sound, slower */
        shim_global_set("thd74-dsp.sim=on");
        shim_global_set("thd74-dsp.audio-out-gate=on");
        shim_set_poll(thd74_dsp_lite_poll);
        if (dsp == 2) thd74_dsp_lite_remote = 1;        /* the DSP in a second worker */
        else thd74_dsp_lite_audio = lite_audio;
    }
    ain_r = ain_w;
    flash = image;
    flash_size = size;
    flash_blk = shim_drive_attach(IF_PFLASH, 0, flash, size, "flash");
    for (int i = 0; i < 3; i++) shim_serial[i] = shim_chardev_host("serial", serial_out, NULL);
    if (!shim_machine_create(machine == 1 ? "thd75" : "thd74")) return -2;
    cpu = shim_cpu->core;
    for (size_t i = 0; i < ARRAY_SIZE(idle_hints); i++) {
        uint16_t b = 0, t = 0;
        address_space_read(&address_space_memory, idle_hints[i].branch, MEMTXATTRS_UNSPECIFIED, &b, 2);
        address_space_read(&address_space_memory, idle_hints[i].target, MEMTXATTRS_UNSPECIFIED, &t, 2);
        uint16_t b2 = 0, b3 = 0;
        if (idle_hints[i].branch2)
            address_space_read(&address_space_memory, idle_hints[i].branch2, MEMTXATTRS_UNSPECIFIED, &b2, 2);
        if (idle_hints[i].branch3)
            address_space_read(&address_space_memory, idle_hints[i].branch3, MEMTXATTRS_UNSPECIFIED, &b3, 2);
        if (b == idle_hints[i].branch_insn && t == idle_hints[i].target_insn &&
            (!idle_hints[i].branch2 || b2 == idle_hints[i].branch2_insn) &&
            (!idle_hints[i].branch3 || b3 == idle_hints[i].branch3_insn)) {
            cpu->idle_branch2 = idle_hints[i].branch2;
            cpu->idle_branch3 = idle_hints[i].branch3;
            cpu->idle_branch = idle_hints[i].branch;
            cpu->idle_target = idle_hints[i].target;
        }
    }
    return 0;
}

void X(e_set_rtc)(double unix_seconds) { shim_rtc_base = (time_t)unix_seconds - shim_virtual_ns / 1000000000LL; }
/* per mille of guest time the DSP simulator runs (1000 = all; less = UI at real time, sound with gaps) */
void X(e_set_dsp_share)(int permille) { thd74_dsp_lite_share = permille < 50 ? 50 : permille > 1000 ? 1000 : permille; }
void X(e_set_ns_per_insn)(int ns) { if (ns > 0) shim_ns_per_insn = ns; }

/* run `us` microseconds of virtual time; returns the number of instructions executed */
double X(e_run)(double us)
{
    int64_t end = shim_virtual_ns + (int64_t)(us * 1000);
    uint64_t i0;
    if (!cpu) return 0;
    i0 = cpu->insns;
    while (shim_virtual_ns < end) {
        int64_t dl = MIN(shim_next_deadline(), end);
        int64_t budget = (dl - shim_virtual_ns) / shim_ns_per_insn;
        if (budget < 1) budget = 1;
        if (budget > 200000) budget = 200000;
        shim_insn_base = cpu->insns;
        uint64_t n = arm_run(cpu, budget);
        shim_virtual_ns += n * shim_ns_per_insn;
        shim_insn_base = cpu->insns;
        if (cpu->halted && (int64_t)n < budget && dl > shim_virtual_ns) {
            idle_ns += dl - shim_virtual_ns;
            shim_virtual_ns = dl;
        }
        shim_poll();
        shim_run_timers();
        if (shim_reset_requested == 1) shim_system_reset();
        else if (shim_reset_requested == 2) break;
    }
    return (double)(cpu->insns - i0);
}

/* a reset as the firmware's own (devices, CPU); the flash keeps what was written */
void X(e_reset)(void) { if (cpu) shim_system_reset(); }

double X(e_virtual_us)(void) { return shim_virtual_ns / 1000.0; }
double X(e_idle_us)(void) { return idle_ns / 1000.0; }
double X(e_insns)(void) { return cpu ? (double)cpu->insns : 0; }

/* qom-set: strbuf holds "PATH\0PROP\0VALUE\0"; returns 0 ok, else the error text is in strbuf */
int X(e_qom_set)(void)
{
    const char *path = strbuf, *prop = path + strlen(path) + 1, *val = prop + strlen(prop) + 1;
    char *err = NULL;
    if (shim_qom_set(path, prop, val, &err)) return 0;
    snprintf(strbuf, sizeof(strbuf), "%s", err ? err : "failed");
    g_free(err);
    return -1;
}

/* LCD: refresh the surface, return its pixels (0x00RRGGBB words) */
uint32_t *X(e_lcd)(void)
{
    QemuConsole *c = shim_console;
    if (!c) return NULL;
    if (c->ops && c->ops->gfx_update) c->ops->gfx_update(c->opaque);
    return (uint32_t *)c->surface.data;
}
int X(e_lcd_w)(void) { return shim_console ? shim_console->surface.width : 0; }
int X(e_lcd_h)(void) { return shim_console ? shim_console->surface.height : 0; }

uint8_t *X(e_flash)(void) { return flash; }
uint32_t X(e_flash_size)(void) { return flash_size; }
int X(e_flash_dirty)(void) { int d = flash_blk && flash_blk->dirty; if (flash_blk) flash_blk->dirty = false; return d; }

char *X(e_out)(void) { outbuf[outlen] = 0; outlen = 0; return outbuf; }

/*
 * ---- the ARM side of the remote DSP (thd74_dsp.c, thd74_dsp_lite_remote): the worker moves the messages ----
 * e_load(..., dsp = 2) makes the machine with a remote DSP: no DSP here, its windows travel as messages.
 */
extern int thd74_dsp_lite_remote;
uint8_t *thd74_dsp_remote_out(size_t *len);
void thd74_dsp_remote_sent(void);
void thd74_dsp_remote_in(const uint8_t *p, size_t n);
uint64_t thd74_dsp_remote_given(void);
static size_t rm_len;
void X(e_set_dsp_remote)(int on) { thd74_dsp_lite_remote = on; }
/* the next message for the DSP worker (pointer; e_dsp_out_len bytes), 0 = none due */
uint8_t *X(e_dsp_out)(void) { uint8_t *p = thd74_dsp_remote_out(&rm_len); return rm_len ? p : NULL; }
uint32_t X(e_dsp_out_len)(void) { return rm_len; }
void X(e_dsp_sent)(void) { thd74_dsp_remote_sent(); rm_len = 0; }
void X(e_dsp_in)(uint8_t *p, uint32_t n) { thd74_dsp_remote_in(p, n); }
double X(e_dsp_given_ms)(void) { return thd74_dsp_remote_given() / 288000.0; }

/*
 * ---- the DSP side (a second worker): the C674x and its megamodule devices alone, as emu/c6x/dsprun, fed by
 * the ARM side's messages. Its RAM: L2 (also at its local address) and its own copies of the windows. ----
 */
#include "c6x_dsp.h"
#undef X
#define X(name) __attribute__((export_name(#name))) name
#define DW_HZ      288000000ull
#define DW_CHIPSIG 0x01C14174u
#define DW_NWIN    4
static const struct { uint32_t base, size; } dw_win[DW_NWIN] = {      /* as rm_win in thd74_dsp.c */
    { 0x80000000u, 0x20000 }, { 0xC2000000u, 0xA0000 }, { 0xC2A00000u, 0x10000 }, { 0xC3B20000u, 0x10000 },
};
static C6xDsp *dw;
static uint8_t *dw_l2, *dw_mem[DW_NWIN], *dw_sh[DW_NWIN];
static bool dw_run, dw_spk = true;
static uint32_t dw_chipsig, dw_inbox;
static uint32_t dw_dev[8][2];
static int dw_ndev;
static uint64_t dw_ops_in, dw_ops_out;
static uint64_t dw_target, dw_given, dw_base, dw_ext_reads, dw_muted;
static int32_t dw_frame[4];
static uint8_t *dw_out;
static size_t dw_on, dw_cap;

static void dw_put(const void *p, size_t n)
{
    if (dw_on + n > dw_cap) {
        dw_cap = MAX(dw_cap * 2, dw_on + n + 65536);
        dw_out = g_realloc(dw_out, dw_cap);
    }
    memcpy(dw_out + dw_on, p, n);
    dw_on += n;
}
static void dw_u32(char t, uint32_t v) { dw_put(&t, 1); dw_put(&v, 4); }

/* as sim_chipsig: every 1 written to bit 2, 3 or 4 is a DSP event, whoever writes it */
static void dw_set(uint32_t v)
{
    dw_chipsig |= v & 0x1F;
    if (v & 4) dw_inbox |= 1;
    if (v & 8) dw_inbox |= 2;
    if (v & 16) dw_inbox |= 4;
}
static uint32_t dw_ext_read(void *o, uint32_t a, int size)
{
    (void)o; (void)size;
    if (a == DW_CHIPSIG || a == DW_CHIPSIG + 4) return dw_chipsig;
    for (int i = 0; i < dw_ndev; i++)
        if (dw_dev[i][0] == a) return dw_dev[i][1];
    if (dw_ext_reads++ < 16) fprintf(stderr, "dspw: ext read %08x size %d: no value\n", a, size);
    return 0;
}
static void dw_ext_write(void *o, uint32_t a, uint32_t v, int size)
{
    (void)o;
    if (a == DW_CHIPSIG) {
        dw_set(v);
        dw_ops_out++;
        dw_u32('S', v & 0x1F);
        return;
    }
    if (a == DW_CHIPSIG + 4) {
        dw_chipsig &= ~(v & 0x1F);
        dw_u32('C', v & 0x1F);
        return;
    }
    uint32_t sz = size;
    dw_u32('W', a);                         /* to the ARM side's memory or device */
    dw_put(&sz, 4);
    dw_put(&v, 4);
}
static uint32_t dw_audio_in(void *o, int slot, int ser)
{
    int16_t x;
    (void)o;
    return ser == 0 && slot == 0 && lite_audio_in(&x) ? (uint32_t)(int32_t)x << 16 : 0;
}
static void dw_audio_out(void *o, int slot, int ser, uint32_t v)
{
    (void)o;
    if (slot > 1 || !dw->mcasp.ntx) return;
    int i = ser == dw->mcasp.tx_ser[0] ? 0 : 1;
    dw_frame[i * 2 + slot] = (int32_t)v;
    if (ser == dw->mcasp.tx_ser[dw->mcasp.ntx - 1] && slot == dw->mcasp.nslots - 1) {
        if (!dw_spk) { dw_frame[0] = 0; dw_muted++; }   /* the AF amplifier is off or muted */
        lite_audio(dw_frame);
        memset(dw_frame, 0, sizeof(dw_frame));
    }
}
static void dw_log(void *o, const char *m) { (void)o; (void)m; }

/* a message from the ARM side (p, n: copied to e_alloc memory by the worker); returns 0 ok */
int X(e_dspw_in)(const uint8_t *p, uint32_t n)
{
    const uint8_t *e = p + n;
    uint32_t a, v, len;
    while (p < e) {
        char t = *p++;
        switch (t) {
        case 'R':
            memcpy(&a, p, 4);
            memcpy(&dw_chipsig, p + 4, 4);
            p += 8;
            if (!dw) {
                uint32_t ram[2 + DW_NWIN][2] = { { 0x11800000u, 0x40000 }, { 0x00800000u, 0x40000 } };
                uint8_t *host[2 + DW_NWIN];
                C6xDspHooks h = { .ext_read = dw_ext_read, .ext_write = dw_ext_write, .audio_in = dw_audio_in,
                                  .audio_out = dw_audio_out, .log = dw_log };
                dw_l2 = g_malloc0(0x40000);
                host[0] = host[1] = dw_l2;
                for (int w = 0; w < DW_NWIN; w++) {
                    dw_mem[w] = g_malloc0(dw_win[w].size);
                    dw_sh[w] = g_malloc0(dw_win[w].size);
                    ram[2 + w][0] = dw_win[w].base;
                    ram[2 + w][1] = dw_win[w].size;
                    host[2 + w] = dw_mem[w];
                }
                dw = g_new0(C6xDsp, 1);
                c6x_dsp_init(dw, &h, DW_HZ, (const uint32_t (*)[2])ram, host, 2 + DW_NWIN);
            }
            memcpy(dw_l2, p, 0x40000);
            p += 0x40000;
            for (int w = 0; w < DW_NWIN; w++) {
                memcpy(dw_mem[w], p, dw_win[w].size);
                memcpy(dw_sh[w], p, dw_win[w].size);
                p += dw_win[w].size;
            }
            c6x_dsp_reset(dw, a);
            dw_inbox = 0;
            dw_base = dw->cpu.cycle;        /* the ARM's DSP time starts at 0 here: the cycle count runs on */
            dw_given = 0;
            dw_target = dw->cpu.cycle;
            dw_run = true;
            break;
        case 'H':
            dw_run = false;
            break;
        case 'M':
            memcpy(&a, p, 4);
            memcpy(&len, p + 4, 4);
            p += 8;
            for (int w = 0; w < DW_NWIN; w++) {
                if (a - dw_win[w].base < dw_win[w].size) {
                    memcpy(dw_mem[w] + (a - dw_win[w].base), p, len);
                    memcpy(dw_sh[w] + (a - dw_win[w].base), p, len);
                }
            }
            p += len;
            break;
        case 'S':
            memcpy(&v, p, 4);
            p += 4;
            dw_set(v);
            dw_ops_in++;
            break;
        case 'C':
            memcpy(&v, p, 4);
            p += 4;
            dw_chipsig &= ~(v & 0x1F);
            dw_ops_in++;
            break;
        case 'X': {
            int i;
            memcpy(&a, p, 4);
            memcpy(&v, p + 4, 4);
            p += 8;
            for (i = 0; i < dw_ndev && dw_dev[i][0] != a; i++) {}
            if (i < 8) { dw_dev[i][0] = a; dw_dev[i][1] = v; if (i == dw_ndev) dw_ndev++; }
            break;
        }
        case 'T': {
            uint64_t tg;
            memcpy(&tg, p, 8);
            dw_spk = p[8];
            p += 9;
            dw_target = dw_base + tg - MIN(dw_given, dw_base + tg);   /* behind by what was given up */
            break;
        }
        default:
            return -1;
        }
    }
    return 0;
}

static void dw_events(void)
{
    uint32_t in = dw_inbox;
    dw_inbox = 0;
    if (in & 1) c6x_dsp_event(dw, C6X_DSP_EVT_CHIPINT2);
    if (in & 2) c6x_dsp_event(dw, C6X_DSP_EVT_CHIPINT3);
    if (in & 4) c674x_set_irq(&dw->cpu, 1, 1);
}

/*
 * run to the ARM's time, at most `max_ms` of DSP time in this call (the rest of a lag over 100 ms is given up,
 * as the threaded build does). Returns the DSP ms still to run (0 = caught up).
 */
double X(e_dspw_run)(double max_ms)
{
    if (!dw || !dw_run) return 0;
    uint64_t lim = DW_HZ / 10;
    if (dw_target > dw->cpu.cycle + lim) {
        uint64_t give = dw_target - dw->cpu.cycle - lim / 2;
        dw_given += give;
        dw_target -= give;
    }
    uint64_t end = dw->cpu.cycle + (uint64_t)(max_ms * (DW_HZ / 1000));
    if (end > dw_target) end = dw_target;
    while (dw->cpu.cycle < end && !dw->cpu.halted) {
        dw_events();
        c6x_dsp_run(dw, MIN(end - dw->cpu.cycle, DW_HZ / 4000));
    }
    dw_events();
    return dw_target > dw->cpu.cycle ? (dw_target - dw->cpu.cycle) / (DW_HZ / 1000.0) : 0;
}

/* the reply: the DSP's memory changes, then its CHIPSIG and device writes in order, then 'Q' */
uint8_t *X(e_dspw_out)(void)
{
    static uint8_t *msg;
    static size_t cap;
    size_t ops = dw_on, need;
    uint8_t *saved = NULL;
    if (ops) { saved = g_malloc(ops); memcpy(saved, dw_out, ops); }
    dw_on = 0;
    for (int w = 0; dw && w < DW_NWIN; w++) {
        uint8_t *live = dw_mem[w], *sh = dw_sh[w];
        uint32_t n = dw_win[w].size, i = 0, j, a, len;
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
            if (!(i & 7) && x == y) { i += 8; continue; }
            if (live[i] == sh[i]) { i++; continue; }
            for (j = i + 1; j < n && (live[j] != sh[j] || (j + 1 < n && live[j + 1] != sh[j + 1])); j++) {}
            len = j - i;
            a = dw_win[w].base + i;
            dw_u32('M', a);
            dw_put(&len, 4);
            memcpy(sh + i, live + i, len);
            dw_put(sh + i, len);
            i = j;
        }
    }
    if (ops) { dw_put(saved, ops); g_free(saved); }
    char q = 'Q';
    uint64_t cyc = dw ? dw->cpu.cycle : 0, gv = dw_given;
    dw_put(&q, 1);
    dw_put(&cyc, 8);
    dw_put(&gv, 8);
    need = dw_on;
    if (need > cap) { cap = need + 65536; msg = g_realloc(msg, cap); }
    memcpy(msg, dw_out, need);
    rm_len = need;
    dw_on = 0;
    return msg;
}
uint32_t X(e_dspw_out_len)(void) { return rm_len; }
double X(e_dspw_cycle)(void) { return dw ? (double)dw->cpu.cycle : 0; }
double X(e_dspw_ext_reads)(void) { return (double)dw_ext_reads; }
double X(e_dspw_ops)(void) { return dw_ops_in * 1e6 + dw_ops_out; }
double X(e_dspw_muted)(void) { return (double)dw_muted; }
