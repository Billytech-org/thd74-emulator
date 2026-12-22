/*
 * c6xrun: run a TI C6000 ELF program (built with cl6x for C674x) on the
 * emulator's C674x core, with TI CIO (printf) and exit handled by the host.
 *
 *   c6xrun [-t] [-n MAXCYCLES] [-p FILE] prog.out
 *
 * -p FILE samples the PC (and B3, the return address of a leaf function) every 997 cycles and
 * writes "pc b3 count" lines (busiest first), for symbolizing with the program's symbol table (nm6x).
 *
 * Memory: 256 KiB at 0x11800000 (L2), 128 KiB at 0x80000000 (shared RAM),
 * 64 MiB at 0xC0000000 (DDR). Prints cycle and packet counts on exit.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "c674x.h"

static uint8_t *l2, *shram, *ddr;
static C674x cpu;
static int trace;

static uint32_t mmio_rd(void *o, uint32_t a, int s)
{
    fprintf(stderr, "c6xrun: read  %08x (%d) at pc %08x\n", a, s, cpu.pc);
    return 0;
}

static void mmio_wr(void *o, uint32_t a, uint32_t v, int s)
{
    fprintf(stderr, "c6xrun: write %08x = %08x (%d) at pc %08x\n", a, v, s, cpu.pc);
}

static void tr(C674x *c, const C6xInsn *const *ep, int n)
{
    char buf[128];
    for (int i = 0; i < n; i++) {
        c674x_disasm(ep[i], buf, sizeof(buf));
        fprintf(stderr, "%10llu %08x %s %s\n", (unsigned long long)c->cycle, ep[i]->addr,
                i ? "||" : "  ", buf);
    }
}

typedef struct { uint32_t cio, exit, ciobuf; } Syms;

static void load_elf(const char *path, Syms *sy, uint32_t *entry)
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
#define U32(o) (*(uint32_t *)(b + (o)))
#define U16(o) (*(uint16_t *)(b + (o)))
    *entry = U32(24);
    uint32_t phoff = U32(28), shoff = U32(32);
    int phnum = U16(44), shnum = U16(48), shentsize = U16(46);
    for (int i = 0; i < phnum; i++) {
        uint32_t p = phoff + 32 * i;
        if (U32(p) == 1 && U32(p + 16)) {
            uint32_t off = U32(p + 4), va = U32(p + 8), fs = U32(p + 16);
            for (uint32_t k = 0; k < fs; k++) {
                c674x_wr(&cpu, va + k, b[off + k], 1);
            }
        }
    }
    memset(sy, 0, sizeof(*sy));
    for (int i = 0; i < shnum; i++) {
        uint32_t sh = shoff + shentsize * i;
        if (U32(sh + 4) == 2) {                     /* SHT_SYMTAB */
            uint32_t off = U32(sh + 16), size = U32(sh + 20), link = U32(sh + 24);
            uint32_t stroff = U32(shoff + shentsize * link + 16);
            for (uint32_t s = off; s < off + size; s += 16) {
                const char *nm = (const char *)b + stroff + U32(s);
                uint32_t v = U32(s + 4);
                if (!strcmp(nm, "C$$IO$$")) sy->cio = v;
                else if (!strcmp(nm, "C$$EXIT")) sy->exit = v;
                else if (!strcmp(nm, "__CIOBUF_") || !strcmp(nm, "_CIOBUF_")) sy->ciobuf = v;
            }
        }
    }
    free(b);
}

/* TI CIO: message in _CIOBUF_: u32 length, u8 command, 8 parameter bytes, data */
static void cio(Syms *sy)
{
    uint32_t a = sy->ciobuf, len = c674x_rd(&cpu, a, 4);
    int cmd = c674x_rd(&cpu, a + 4, 1);
    uint8_t parm[8], *data = malloc(len + 1);
    for (int i = 0; i < 8; i++) parm[i] = c674x_rd(&cpu, a + 5 + i, 1);
    for (uint32_t i = 0; i < len; i++) data[i] = c674x_rd(&cpu, a + 13 + i, 1);
    data[len] = 0;
    int16_t res = 0;
    uint32_t rlen = 0;
    switch (cmd) {
    case 0xf0:                                  /* open */
        res = (int16_t)(parm[0] | parm[1] << 8);  /* reuse the descriptor asked for */
        if (strstr((char *)data, "stdout")) res = 1;
        else if (strstr((char *)data, "stderr")) res = 2;
        else if (strstr((char *)data, "stdin")) res = 0;
        else res = -1;
        break;
    case 0xf1: res = 0; break;                  /* close */
    case 0xf3: {                                /* write fd, count */
        int fd = parm[0] | parm[1] << 8;
        fwrite(data, 1, len, fd == 2 ? stderr : stdout);
        fflush(stdout);
        res = (int16_t)len;
        break;
    }
    case 0xf2: res = 0; break;                  /* read: EOF */
    case 0xf4: res = 0; break;                  /* lseek */
    case 0xf8: case 0xf9: res = 0; break;       /* time / clock */
    default:
        fprintf(stderr, "c6xrun: CIO command %02x ignored\n", cmd);
        res = -1;
        break;
    }
    c674x_wr(&cpu, a, rlen, 4);
    c674x_wr(&cpu, a + 4, (uint16_t)res, 1);
    c674x_wr(&cpu, a + 5, (uint16_t)res >> 8, 1);
    for (int i = 2; i < 8; i++) c674x_wr(&cpu, a + 4 + i, 0, 1);
    free(data);
}

int main(int argc, char **argv)
{
    uint64_t maxc = 2000000000ull;
    const char *path = NULL, *prof = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-t")) trace = 1;
        else if (!strcmp(argv[i], "-n") && i + 1 < argc) maxc = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "-p") && i + 1 < argc) prof = argv[++i];
        else path = argv[i];
    }
    if (!path) {
        fprintf(stderr, "usage: c6xrun [-t] [-n MAXCYCLES] [-p FILE] prog.out\n");
        return 2;
    }
    l2 = calloc(1, 0x40000);
    shram = calloc(1, 0x20000);
    ddr = calloc(1, 0x4000000);
    C6xMem m = { .read = mmio_rd, .write = mmio_wr, .nram = 3,
                 .ram = { { 0x11800000, 0x40000, l2 }, { 0x80000000, 0x20000, shram },
                          { 0xc0000000, 0x4000000, ddr } } };
    c674x_init(&cpu, &m);
    Syms sy;
    uint32_t entry;
    load_elf(path, &sy, &entry);
    c674x_reset(&cpu, entry);
    if (trace) cpu.trace = tr;
    int rc = 0;
    cpu.bp[cpu.nbp++] = sy.exit;
    if (sy.cio) {
        cpu.bp[cpu.nbp++] = sy.cio;
    }
    uint32_t *pa = NULL, *pb = NULL, *pn = NULL; size_t np = 0, pcap = 0;
    while (cpu.cycle < maxc && !cpu.halted) {
        c674x_run(&cpu, prof ? (maxc - cpu.cycle < 997 ? maxc - cpu.cycle : 997) : maxc - cpu.cycle);
        if (prof && !cpu.bp_hit) {          /* one PC sample per 997 cycles; open hash on the address */
            if (np * 2 >= pcap) {
                size_t nc = pcap ? pcap * 2 : 1 << 16;
                uint32_t *na = calloc(nc, 4), *nb = calloc(nc, 4), *nn = calloc(nc, 4);
                for (size_t k = 0; k < pcap; k++) if (pn[k]) {
                    size_t h = ((pa[k] ^ pb[k] * 40503u) * 2654435761u) & (nc - 1);
                    while (nn[h]) h = (h + 1) & (nc - 1);
                    na[h] = pa[k]; nb[h] = pb[k]; nn[h] = pn[k];
                }
                free(pa); free(pb); free(pn); pa = na; pb = nb; pn = nn; pcap = nc;
            }
            uint32_t b3 = cpu.r[32 + 3];
            size_t h = ((cpu.pc ^ b3 * 40503u) * 2654435761u) & (pcap - 1);
            while (pn[h] && (pa[h] != cpu.pc || pb[h] != b3)) h = (h + 1) & (pcap - 1);
            if (!pn[h]) { pa[h] = cpu.pc; pb[h] = b3; np++; }
            pn[h]++;
        }
        if (!cpu.bp_hit) {
            continue;
        }
        if (cpu.pc == sy.exit) {
            rc = cpu.r[4];
            break;
        }
        cio(&sy);
        cpu.bp_skip = true;
    }
    if (cpu.halted) {
        fprintf(stderr, "c6xrun: halted: %s\n", cpu.halt_reason);
        rc = 99;
    } else if (cpu.cycle >= maxc) {
        fprintf(stderr, "c6xrun: cycle limit at pc %08x\n", cpu.pc);
        rc = 98;
    }
    if (prof) {
        FILE *f = fopen(prof, "w");
        for (;;) {                          /* busiest first (selection; the table is small) */
            size_t b = 0; uint32_t bn = 0;
            for (size_t k = 0; k < pcap; k++) if (pn[k] > bn) { bn = pn[k]; b = k; }
            if (!bn || !f) break;
            fprintf(f, "%08x %08x %u\n", pa[b], pb[b], bn); pn[b] = 0;
        }
        if (f) fclose(f);
    }
    fprintf(stderr, "c6xrun: %llu cycles, %llu packets, %llu instructions, %llu nop cycles\n",
            (unsigned long long)cpu.cycle, (unsigned long long)cpu.packets,
            (unsigned long long)cpu.insns, (unsigned long long)cpu.nop_cycles);
    return rc;
}
