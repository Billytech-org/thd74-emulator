/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * thd7x-lite: the TH-D74 machine (qemu-machine/src, unchanged) on web/core + web/shim, native.
 *   thd7x-lite FLASH [-t SECONDS] [-M thd74] [-o lcd.ppm] [-w flash-out] [-n NS_PER_INSN] [-k KEYS]
 * Runs SECONDS of virtual time, then writes the LCD as a PPM. The flash file is only read; -w saves
 * the flash after the run (settings written by the firmware).
 */
#include "../shim/qemu-shim-hw.h"
#include "../core/arm926.h"

void shim_memory_dump(FILE *fp);
void shim_input_key(int qcode, bool down);
void thd74_dsp_lite_poll(void);

static void serial_out(void *opaque, const uint8_t *buf, int len)
{
    fprintf(stderr, "[uart%d] ", (int)(intptr_t)opaque);
    fwrite(buf, 1, len, stderr);
    fputc('\n', stderr);
}

static double wall(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void dump_lcd(const char *path)
{
    QemuConsole *c = shim_console;
    FILE *f;
    if (!c) { fprintf(stderr, "no console\n"); return; }
    if (c->ops && c->ops->gfx_update) c->ops->gfx_update(c->opaque);
    f = fopen(path, "wb");
    if (!f) { perror(path); return; }
    fprintf(f, "P6\n%d %d\n255\n", c->surface.width, c->surface.height);
    for (int y = 0; y < c->surface.height; y++)
        for (int x = 0; x < c->surface.width; x++) {
            uint32_t p = ((uint32_t *)(c->surface.data + y * c->surface.stride))[x];
            fputc((p >> 16) & 0xff, f); fputc((p >> 8) & 0xff, f); fputc(p & 0xff, f);
        }
    fclose(f);
}

/* timed qom-set events: "SECONDS:PATH:PROP:VALUE" */
typedef struct { double t; char *path, *prop, *val; } Ev;
static Ev evs[256];
static int n_ev;
static void add_ev(const char *spec)
{
    char **f = g_strsplit(spec, ":", 4);
    if (g_strv_length(f) == 4 && n_ev < 256)
        evs[n_ev++] = (Ev){ atof(f[0]), g_strdup(f[1]), g_strdup(f[2]), g_strdup(f[3]) };
    else fprintf(stderr, "bad event %s\n", spec);
    g_strfreev(f);
}

#include "idle_hints.h"
static void arm_idle_hint(ArmCpu *cpu)
{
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
            fprintf(stderr, "idle hint: %s\n", idle_hints[i].what);
            return;
        }
    }
}

/* THD7X_PROF: where a busy firmware spends its time (pc, lr of the slice ends) */
static struct { uint32_t pc, lr; unsigned n; } prof_tab[4096];
static int prof_n;
static void prof_add(uint32_t pc, uint32_t lr)
{
    pc &= ~0x3Fu;                                        /* 64-byte buckets */
    for (int i = 0; i < prof_n; i++)
        if (prof_tab[i].pc == pc) { prof_tab[i].n++; prof_tab[i].lr = lr; return; }
    if (prof_n < 4096) prof_tab[prof_n++] = (typeof(prof_tab[0])){ pc, lr, 1 };
}
static int prof_cmp(const void *a, const void *b)
{
    return (int)((const typeof(prof_tab[0]) *)b)->n - (int)((const typeof(prof_tab[0]) *)a)->n;
}
static void prof_dump(void)
{
    unsigned tot = 0;
    if (!prof_n) return;
    for (int i = 0; i < prof_n; i++) tot += prof_tab[i].n;
    qsort(prof_tab, prof_n, sizeof(prof_tab[0]), prof_cmp);
    for (int i = 0; i < prof_n && i < 20; i++)
        fprintf(stderr, "prof %08x %5.1f%% (lr %08x)\n", prof_tab[i].pc, 100.0 * prof_tab[i].n / tot, prof_tab[i].lr);
}

extern int thd74_dsp_lite_share;
extern int (*thd74_dsp_lite_audio_in)(int16_t *x);
extern void (*thd74_dsp_lite_audio)(const int32_t *frame);

/* -A FILE[@SECONDS]: s16le 48 kHz played into the DSP's audio-in from SECONDS on; -S FILE: speaker out (s16le) */
static int16_t *ain_data;
static size_t ain_n, ain_pos;
static int64_t ain_from_ns;
extern int64_t shim_virtual_ns;
static int main_audio_in(int16_t *x)
{
    if (shim_virtual_ns < ain_from_ns || ain_pos >= ain_n) return 0;
    *x = ain_data[ain_pos++];
    return 1;
}
static FILE *spk_out;
static void main_audio_out(const int32_t *frame)
{
    int16_t v = frame[0] >> 16;
    fwrite(&v, 2, 1, spk_out);
}

int main(int argc, char **argv)
{
    if (getenv("THD7X_DSP_SHARE")) thd74_dsp_lite_share = atoi(getenv("THD7X_DSP_SHARE"));   /* per mille, as e_set_dsp_share */
    int power = 1, idle = 1;
    const char *card = NULL, *card_out = NULL;
    BlockBackend *cb = NULL;
    const char *flash = NULL, *out = "lcd.ppm", *mach = "thd74", *wout = NULL;
    double secs = 10;
    int64_t ns_per_insn = 4;
    int dump = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-t") && i + 1 < argc) secs = atof(argv[++i]);
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "-M") && i + 1 < argc) mach = argv[++i];
        else if (!strcmp(argv[i], "-w") && i + 1 < argc) wout = argv[++i];
        else if (!strcmp(argv[i], "-n") && i + 1 < argc) ns_per_insn = atoll(argv[++i]);
        else if (!strcmp(argv[i], "-d")) dump = 1;
        else if (!strcmp(argv[i], "-e") && i + 1 < argc) add_ev(argv[++i]);
        else if (!strcmp(argv[i], "-P")) power = 0;
        else if (!strcmp(argv[i], "-I")) idle = 0;
        else if (!strcmp(argv[i], "-c") && i + 1 < argc) card = argv[++i];
        else if (!strcmp(argv[i], "-C") && i + 1 < argc) card_out = argv[++i];     /* the card at exit (sparse file) */
        else if (!strcmp(argv[i], "-A") && i + 1 < argc) {
            char *at = strchr(argv[++i], '@');
            gchar *data = NULL; gsize len = 0;
            if (at) { *at = 0; ain_from_ns = (int64_t)(atof(at + 1) * 1e9); }
            if (!g_file_get_contents(argv[i], &data, &len, NULL)) { fprintf(stderr, "cannot read %s\n", argv[i]); return 1; }
            ain_data = (int16_t *)data; ain_n = len / 2;
            thd74_dsp_lite_audio_in = main_audio_in;
        }
        else if (!strcmp(argv[i], "-S") && i + 1 < argc) {
            if (!(spk_out = fopen(argv[++i], "wb"))) { perror(argv[i]); return 1; }
            thd74_dsp_lite_audio = main_audio_out;
        }
        else if (!strcmp(argv[i], "-g") && i + 1 < argc) { if (!shim_global_set(argv[++i])) fprintf(stderr, "bad -g %s\n", argv[i]); }
        else if (!strcmp(argv[i], "-v")) qemu_loglevel = LOG_UNIMP | LOG_GUEST_ERROR;
        else flash = argv[i];
    }
    if (!flash) { fprintf(stderr, "usage: thd7x-lite FLASH [-t s] [-o lcd.ppm] [-w flash-out]\n"); return 2; }
    FILE *f = fopen(flash, "rb");
    if (!f) { perror(flash); return 1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *img = g_malloc(sz);
    if (fread(img, 1, sz, f) != (size_t)sz) { perror("read"); return 1; }
    fclose(f);
    shim_drive_attach(IF_PFLASH, 0, img, sz, "flash");
    if (card) {                     /* microSD card image, sparse in memory: changes stay there (not written back) */
        FILE *cf = fopen(card, "rb");
        if (!cf) { perror(card); return 1; }
        fseek(cf, 0, SEEK_END);
        long cs = ftell(cf);
        fseek(cf, 0, SEEK_SET);
        cb = shim_drive_attach_sparse(IF_SD, 0, cs, "card");
        static uint8_t ch[SHIM_CHUNK], zero[SHIM_CHUNK];
        for (uint32_t i = 0; i < cb->nchunk; i++) {
            size_t n = fread(ch, 1, SHIM_CHUNK, cf);
            if (n && memcmp(ch, zero, n)) memcpy(shim_blk_chunk(cb, i, true), ch, n);   /* all-zero chunks stay unmade */
        }
        fclose(cf);
    }
    for (int i = 0; i < 3; i++) shim_serial[i] = shim_chardev_host("serial", serial_out, (void *)(intptr_t)i);
    shim_rtc_base = time(NULL);

    shim_set_poll(thd74_dsp_lite_poll);
    MachineState *ms = shim_machine_create(mach);
    if (!ms) { fprintf(stderr, "unknown machine %s\n", mach); return 1; }
    if (dump) shim_memory_dump(stderr);
    ArmCpu *cpu = shim_cpu->core;
    shim_ns_per_insn = ns_per_insn;
    if (idle) arm_idle_hint(cpu);
    if (getenv("THD7X_PCTRACE")) { cpu->trace = 2; cpu->trace_fp = stdout; }
    if (power) {          /* as the panel: hold the power key 0.5 s .. 2.5 s */
        add_ev("0.5:/machine/gpio:in0:0x0800a080");
        add_ev("2.5:/machine/gpio:in0:0x8800a080");
    }

    int64_t end = (int64_t)(secs * 1e9);
    int64_t idle_ns = 0;
    double t0 = wall();
    while (shim_virtual_ns < end) {
        int64_t dl = shim_next_deadline();
        for (int i = 0; i < n_ev; i++) {
            int64_t et = (int64_t)(evs[i].t * 1e9);
            if (evs[i].path && et <= shim_virtual_ns) {
                char *err = NULL;
                if (!shim_qom_set(evs[i].path, evs[i].prop, evs[i].val, &err)) fprintf(stderr, "qom-set: %s\n", err);
                g_free(evs[i].path); evs[i].path = NULL;
            } else if (evs[i].path && et < dl) {
                dl = et;
            }
        }
        int64_t lim = MIN(dl, end);
        int64_t budget = (lim - shim_virtual_ns) / ns_per_insn;
        if (budget < 1) budget = 1;
        if (budget > 200000) budget = 200000;
        static long long trace_at = -2;
        if (trace_at == -2) { const char *e = getenv("THD7X_TRACE_AT"); trace_at = e ? atoll(e) : -1; }
        if (trace_at >= 0 && (long long)cpu->insns + budget > trace_at && !cpu->trace) {
            if ((long long)cpu->insns < trace_at) budget = trace_at - cpu->insns;
            else { cpu->trace = 1; cpu->trace_fp = stdout; budget = 300; trace_at = -1; }
        } else if (cpu->trace == 1) { cpu->trace = 0; }
        static int prof = -1;
        if (prof < 0) prof = getenv("THD7X_PROF") != NULL;
        if (prof && budget > 997) budget = 997;               /* PC sampling: THD7X_PROF=1 */
        shim_insn_base = cpu->insns;
        uint64_t n = arm_run(cpu, budget);
        if (prof && !cpu->halted) prof_add(cpu->r[15], cpu->r[14]);
        shim_virtual_ns += n * ns_per_insn;
        shim_insn_base = cpu->insns;
        if (cpu->halted && (int64_t)n < budget) {          /* WFI: jump to the next timer */
            int64_t to = MIN(dl, end);
            if (to > shim_virtual_ns) { idle_ns += to - shim_virtual_ns; shim_virtual_ns = to; }
        }
        shim_poll();
        shim_run_timers();
        if (shim_reset_requested == 1) { fprintf(stderr, "system reset at %.3f s\n", shim_virtual_ns * 1e-9); shim_system_reset(); }
        else if (shim_reset_requested == 2) break;
    }
    double w = wall() - t0;
    fprintf(stderr, "virtual %.3f s (idle %.3f s) in %.3f s wall = %.2fx real time; %llu insns, %.1f MIPS; pc %08x\n",
            shim_virtual_ns * 1e-9, idle_ns * 1e-9, w, shim_virtual_ns * 1e-9 / w,
            (unsigned long long)cpu->insns, cpu->insns / w / 1e6, cpu->r[15]);
    fprintf(stderr, "idle hint taken %llu times\n", (unsigned long long)cpu->idle_hits);
    prof_dump();
    dump_lcd(out);
    if (wout) {
        FILE *o = fopen(wout, "wb");
        if (o) { fwrite(img, 1, sz, o); fclose(o); }
    }
    if (cb && card_out) {
        FILE *o = fopen(card_out, "wb");
        if (!o) { perror(card_out); return 1; }
        for (uint32_t i = 0; i < cb->nchunk; i++) {
            if (cb->chunk[i]) { fseek(o, (long)i << SHIM_CHUNK_SHIFT, SEEK_SET); fwrite(cb->chunk[i], 1, SHIM_CHUNK, o); }
        }
        if (ftruncate(fileno(o), (off_t)cb->size)) perror("card size");
        fclose(o);
    }
    return 0;
}
