/* SPDX-License-Identifier: MIT */
/* SPLOOPD epilog followed by RETNOP B3,4: the NOP count must survive the end of the epilog (regression) */
#include <stdio.h>
#include <stdint.h>
#define N 512
static uint32_t R[N];
static uint32_t hash32(const uint32_t *p, int n) { uint32_t h = 2166136261u; for (int i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; } return h; }
int main(void)
{
    for (int i = 0; i < N; i++) R[i] = i * 2654435761u;
    printf("%08lx\n", (unsigned long)hash32(R, N));
    R[0] = 0; printf("%08lx\n", (unsigned long)hash32(R, 2));
    return 0;
}
