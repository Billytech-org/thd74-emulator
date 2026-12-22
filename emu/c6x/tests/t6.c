/* SPDX-License-Identifier: MIT */
/* FNV hash in a software-pipelined loop, several trip counts */
#include <stdio.h>
#include <stdint.h>
#define N 512
static uint32_t R[N];
__attribute__((noinline)) static uint32_t hash32(const uint32_t *p, int n) { uint32_t h = 2166136261u; for (int i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; } return h; }
int main(void)
{
    for (int i = 0; i < N; i++) R[i] = i * 2654435761u;
    printf("%08lx %08lx %08lx %08lx\n", (unsigned long)hash32(R, N), (unsigned long)hash32(R, 7), (unsigned long)hash32(R, 1), (unsigned long)hash32(R + 3, 100));
    return 0;
}
