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

int main(int argc, char **argv)
{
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
    for (int i = 0; i < 3; i++) shim_serial[i] = shim_chardev_host("serial", serial_out, (void *)(intptr_t)i);
    shim_rtc_base = time(NULL);

    MachineState *ms = shim_machine_create(mach);
    if (!ms) { fprintf(stderr, "unknown machine %s\n", mach); return 1; }
    if (dump) shim_memory_dump(stderr);
    ArmCpu *cpu = shim_cpu->core;

    int64_t end = (int64_t)(secs * 1e9);
    int64_t idle_ns = 0;
    double t0 = wall();
    while (shim_virtual_ns < end) {
        int64_t dl = shim_next_deadline();
        int64_t lim = MIN(dl, end);
        int64_t budget = (lim - shim_virtual_ns) / ns_per_insn;
        if (budget < 1) budget = 1;
        if (budget > 200000) budget = 200000;
        uint64_t n = arm_run(cpu, budget);
        shim_virtual_ns += n * ns_per_insn;
        if (cpu->halted && (int64_t)n < budget) {          /* WFI: jump to the next timer */
            int64_t to = MIN(dl, end);
            if (to > shim_virtual_ns) { idle_ns += to - shim_virtual_ns; shim_virtual_ns = to; }
        }
        shim_run_timers();
        if (shim_reset_requested == 1) { fprintf(stderr, "system reset at %.3f s\n", shim_virtual_ns * 1e-9); shim_system_reset(); }
        else if (shim_reset_requested == 2) break;
    }
    double w = wall() - t0;
    fprintf(stderr, "virtual %.3f s (idle %.3f s) in %.3f s wall = %.2fx real time; %llu insns, %.1f MIPS; pc %08x\n",
            shim_virtual_ns * 1e-9, idle_ns * 1e-9, w, shim_virtual_ns * 1e-9 / w,
            (unsigned long long)cpu->insns, cpu->insns / w / 1e6, cpu->r[15]);
    dump_lcd(out);
    if (wout) {
        FILE *o = fopen(wout, "wb");
        if (o) { fwrite(img, 1, sz, o); fclose(o); }
    }
    return 0;
}
