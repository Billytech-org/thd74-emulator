/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Runs a raw ARM blob at 0x10000 in 64 MiB of RAM at 0 (like QEMU -M versatilepb -m 64M)
 * and prints the CPU state before every instruction, until PC reaches END or N insns. */
#include "../core/arm926.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t bus_read(void *o, uint32_t pa, int size) { (void)o; (void)pa; (void)size; return 0; }
static void bus_write(void *o, uint32_t pa, uint32_t v, int size) { (void)o; (void)pa; (void)v; (void)size; }

int main(int argc, char **argv)
{
    static ArmCpu cpu;
    uint8_t **pr = calloc(ARM_PAGES, sizeof(*pr)), **pw = calloc(ARM_PAGES, sizeof(*pw));
    uint8_t *ram = calloc(64 << 20, 1);
    uint32_t end, i;
    unsigned long n;
    FILE *f;
    ArmBus bus = { NULL, bus_read, bus_write };
    if (argc < 4) { fprintf(stderr, "usage: armtest blob end maxinsns\n"); return 2; }
    for (i = 0; i < (64u << 20) >> 12; i++) pr[i] = pw[i] = ram + (i << 12);
    f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    fread(ram + 0x10000, 1, (64 << 20) - 0x10000, f);
    fclose(f);
    end = strtoul(argv[2], NULL, 0);
    n = strtoul(argv[3], NULL, 0);
    arm_init(&cpu, pr, pw, bus);
    cpu.r[15] = 0x10000;
    cpu.trace = 1;
    cpu.trace_fp = stdout;
    while (n-- && cpu.r[15] != end)
        arm_run(&cpu, 1);
    cpu.trace = 1;
    return 0;
}
