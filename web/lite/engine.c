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
int X(e_load)(uint8_t *image, uint32_t size, int machine, int dsp)
{
    if (cpu) return -1;
    if (machine < 0)
        machine = size >= 0x200090 && !memcmp(image + 0x200080, "EX-5210", 7) ? 1 : 0;                                  /* one machine per instance */
    if (dsp) {                                           /* the DSP simulator: sound, slower */
        shim_global_set("thd74-dsp.sim=on");
        shim_global_set("thd74-dsp.audio-out-gate=on");
        shim_set_poll(thd74_dsp_lite_poll);
        thd74_dsp_lite_audio = lite_audio;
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
