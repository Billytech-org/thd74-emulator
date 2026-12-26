/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Boot an EX-4409 (TH-D74) flash image on the bare core: RAMs, NOR read-only, the app copied to DDR
 * as the thd74 machine does, every device reads 0. Prints the state per insn for comparison with
 * qemu -M thd74 -d cpu (one insn per TB). Usage: boottrace FLASH N */
#include "../core/arm926.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint32_t bus_read(void *o, uint32_t pa, int size) { (void)o; (void)pa; (void)size; return 0; }
static void bus_write(void *o, uint32_t pa, uint32_t v, int size) { (void)o; (void)pa; (void)v; (void)size; }

static uint8_t **pr, **pw;
static void map(uint32_t base, uint32_t size, uint8_t *p, int writable)
{
    for (uint32_t i = 0; i < size; i += 4096) {
        pr[(base + i) >> 12] = p + i;
        if (writable) pw[(base + i) >> 12] = p + i;
    }
}

int main(int argc, char **argv)
{
    static ArmCpu cpu;
    uint8_t *ddr = calloc(64 << 20, 1), *nor = calloc(32 << 20, 1);
    uint8_t *sh = calloc(128 << 10, 1), *loc = calloc(8 << 10, 1), *l2 = calloc(256 << 10, 1);
    uint8_t *l1p = calloc(32 << 10, 1), *l1d = calloc(32 << 10, 1);
    unsigned long n;
    FILE *f;
    ArmBus bus = { NULL, bus_read, bus_write };
    if (argc < 3) return 2;
    pr = calloc(ARM_PAGES, sizeof(*pr)); pw = calloc(ARM_PAGES, sizeof(*pw));
    f = fopen(argv[1], "rb"); if (!f) { perror(argv[1]); return 1; }
    fread(nor, 1, 32 << 20, f); fclose(f);
    memcpy(ddr, nor + 0x200000, 0x500000);
    loc[0x1ffe] = 0x0a;
    map(0xC0000000u, 64 << 20, ddr, 1);
    map(0x60000000u, 32 << 20, nor, 0);
    map(0x80000000u, 128 << 10, sh, 1);
    map(0xFFFF0000u, 8 << 10, loc, 1);
    map(0x11800000u, 256 << 10, l2, 1);
    map(0x11E00000u, 32 << 10, l1p, 1);
    map(0x11F00000u, 32 << 10, l1d, 1);
    n = strtoul(argv[2], NULL, 0);
    arm_init(&cpu, pr, pw, bus);
    cpu.r[15] = 0xC0000000u;
    cpu.trace = argc < 4;
    cpu.trace_fp = stdout;
    if (argc >= 4) {               /* speed: boottrace FLASH N speed */
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        arm_run(&cpu, n);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double s = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;
        fprintf(stderr, "%llu insns in %.3f s = %.1f MIPS; pc %08x sctlr %08x halted %d\n",
                (unsigned long long)cpu.insns, s, cpu.insns / s / 1e6, cpu.r[15], cpu.sctlr, cpu.halted);
        return 0;
    }
    arm_run(&cpu, n);
    fprintf(stderr, "pc %08x sctlr %08x ttbr %08x\n", cpu.r[15], cpu.sctlr, cpu.ttbr);
    return 0;
}
