/* SPDX-License-Identifier: MIT */
/* Nested loops: at -O3 cl6x software-pipelines the inner loop once and reruns it from the SPLOOP buffer for each
 * outer iteration (conditional SPLOOPD, SPMASKR or SPKERNELR, RILC). Before the reload was implemented only the
 * first inner invocation ran (regression). */
#include <stdio.h>
#include <stdint.h>
static uint32_t hash8(const uint8_t *p, int n) { uint32_t h = 2166136261u; for (int i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; } return h; }
static inline void cp(uint8_t *d, const uint8_t *s, int n) { for (int i = 0; i < n; i++) d[i] = s[i]; }
static const int16_t pos[6] = { 400, 584, 768, 952, 1136, 1320 };
volatile int seed = 7, rows = 9, cols = 13;
static uint8_t b[240], data[1680];
static int32_t M[16][24], T[24][16];
int main(void)
{
    /* fixed groups: a 40-byte copy per outer iteration (the FrankenVerter P25 link-control case) */
    for (int i = 0; i < 240; i++) b[i] = (uint8_t)((i * seed) >> 3 & 1);
    for (int g = 0; g < 6; g++) cp(data + pos[g], b + 40 * g, 40);
    printf("groups %08lx\n", (unsigned long)hash8(data, 1680));
    /* inner count known only at run time */
    for (int r = 0; r < rows; r++)
        for (int c = 0; c < cols; c++) M[r][c] = r * 1000 + c * seed;
    long s = 0;
    for (int r = 0; r < rows; r++) { int32_t acc = 0; for (int c = 0; c < cols; c++) acc += M[r][c] * (c + 1); s += acc ^ r; }
    printf("rowsum %ld\n", s);
    /* transpose, inner count changes with the outer index */
    for (int r = 0; r < 16; r++)
        for (int c = 0; c < 24; c++) M[r][c] = r * 37 + c * seed;
    for (int r = 0; r < 16; r++)
        for (int c = 0; c < 4 + r; c++) T[c][r] = M[r][c];
    uint32_t h = 0; for (int c = 0; c < 24; c++) for (int r = 0; r < 16; r++) h = h * 31 + (uint32_t)T[c][r];
    printf("transpose %08lx\n", (unsigned long)h);
    /* inner loop that runs zero times for some outer iterations */
    s = 0;
    for (int r = 0; r < 12; r++) { int n = (r * seed) % 5; for (int c = 0; c < n; c++) s += M[r][c] + c; s ^= r; }
    printf("zerotrip %ld\n", s);
    return 0;
}
