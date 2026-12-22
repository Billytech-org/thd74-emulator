/* SPDX-License-Identifier: GPL-2.0-or-later */
/* c6xdis: disassemble a raw C674x image with the emulator's decoder.
 *   c6xdis FILE BASE        prints "ADDR TEXT" per instruction (fetch packets) */
#include <stdio.h>
#include <stdlib.h>
#include "c674x.h"

int main(int argc, char **argv)
{
    FILE *f = fopen(argv[1], "rb");
    uint32_t base = strtoul(argv[2], NULL, 0);
    static uint8_t buf[64 << 20];
    size_t n = fread(buf, 1, sizeof(buf), f);
    C6xMem mem = { .nram = 1 };
    C674x c;
    C6xInsn in[16];
    char t[160];

    mem.ram[0].base = base;
    mem.ram[0].size = n;
    mem.ram[0].host = buf;
    c674x_init(&c, &mem);
    for (uint32_t fp = base; fp + 32 <= base + n; fp += 32) {
        int k = c674x_decode_fp(&c, fp, in, 16);
        for (int i = 0; i < k; i++) {
            c674x_disasm(&in[i], t, sizeof(t));
            printf("%08x %d %s\n", in[i].addr, in[i].p, in[i].mn ? t : ".word");
        }
    }
    return 0;
}
