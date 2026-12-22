/* SPDX-License-Identifier: MIT */
/* C674x core test: integer, 64-bit, float/double, loops, calls. The same file
 * is built with gcc on the host; the two outputs must match exactly. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

static uint32_t lcg = 12345;
static uint32_t rnd(void) { lcg = lcg * 1103515245u + 12345u; return lcg; }

static uint32_t crc32(const uint8_t *p, int n)
{
    uint32_t c = 0xffffffffu;
    for (int i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
    }
    return ~c;
}

static int fib(int n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }

static int cmp(const void *a, const void *b)
{
    int32_t x = *(const int32_t *)a, y = *(const int32_t *)b;
    return x < y ? -1 : x > y;
}

typedef int (*op_fn)(int, int);
static int op_add(int a, int b) { return a + b; }
static int op_sub(int a, int b) { return a - b; }
static int op_mul(int a, int b) { return a * b; }
static int op_div(int a, int b) { return b ? a / b : 0; }

static const char *sw(int v)
{
    switch (v) {
    case 0: return "zero"; case 1: return "one"; case 2: return "two"; case 3: return "three";
    case 5: return "five"; case 8: return "eight"; case 13: return "thirteen";
    default: return "other";
    }
}

#define N 256
static int16_t xa[N], xb[N];
static int32_t acc32[N];
static float fa[N], fb[N];
static double da[64];

int main(void)
{
    uint32_t h = 0;
    int i;

    printf("hello from the C674x\n");

    /* integer mix */
    for (i = 0; i < 2000; i++) {
        uint32_t a = rnd(), b = rnd() | 1;
        int32_t sa = (int32_t)a, sb = (int32_t)b;
        h = h * 31 + (a / b) + (a % b) + (uint32_t)(sa / sb) + (uint32_t)(sa % sb);
        h ^= (a << (b & 31)) ^ (a >> (b & 31)) ^ (uint32_t)(sa >> (b & 31));
        h += (uint32_t)((uint64_t)a * b >> 32) + (uint32_t)((int64_t)sa * sb >> 17);
        h += (a > b) + (sa < sb) * 2 + (a == b) * 4;
    }
    printf("int hash %08x\n", (unsigned)h);

    /* 64-bit */
    {
        uint64_t u = 0x0123456789abcdefull, v = 0xfedcba9876543210ull, r = 0;
        int64_t s = -1234567890123ll;
        for (i = 0; i < 500; i++) {
            u = u * 6364136223846793005ull + 1442695040888963407ull;
            r ^= u / ((v >> (i & 31)) | 1) + u % 1000003ull;
            s = s * 3 / 2 + (int64_t)(u >> 40) - (s % 7);
        }
        printf("u64 %08x%08x s64 %08x%08x\n", (unsigned)(r >> 32), (unsigned)r,
               (unsigned)((uint64_t)s >> 32), (unsigned)s);
    }

    /* crc, recursion, qsort, function pointers, switch */
    {
        static uint8_t buf[1024];
        int32_t arr[100];
        op_fn ops[4] = { op_add, op_sub, op_mul, op_div };
        int x = 7;
        for (i = 0; i < 1024; i++) buf[i] = (uint8_t)rnd();
        printf("crc %08x fib(20) %d\n", (unsigned)crc32(buf, 1024), fib(20));
        for (i = 0; i < 100; i++) arr[i] = (int32_t)(rnd() >> 8) - (1 << 22);
        qsort(arr, 100, sizeof(arr[0]), cmp);
        printf("sorted %ld %ld %ld\n", (long)arr[0], (long)arr[50], (long)arr[99]);
        for (i = 0; i < 40; i++) x = ops[i & 3](x, (i % 5) + 1);
        printf("ops %d %s %s %s\n", x, sw(3), sw(13), sw(4));
    }

    /* fixed-point loops (software pipelined at -O3) */
    {
        int32_t dot = 0, mx = -100000;
        for (i = 0; i < N; i++) { xa[i] = (int16_t)rnd(); xb[i] = (int16_t)(rnd() >> 3); }
        for (i = 0; i < N; i++) dot += xa[i] * xb[i];
        for (i = 0; i < N; i++) acc32[i] = (xa[i] * xb[i]) >> 15;
        for (i = 0; i < N; i++) if (acc32[i] > mx) mx = acc32[i];
        uint32_t hh = 0;
        for (i = 0; i < N; i++) hh = hh * 33 + (uint32_t)acc32[i];
        printf("dot %ld max %ld acc %08x\n", (long)dot, (long)mx, (unsigned)hh);
    }

    /* floats */
    {
        float s = 0.0f, p = 1.0f;
        double d = 0.0;
        for (i = 0; i < N; i++) {
            fa[i] = (float)(int32_t)(rnd() >> 16) / 1024.0f;
            fb[i] = (float)(int32_t)(rnd() >> 20) / 64.0f + 0.5f;
        }
        for (i = 0; i < N; i++) s += fa[i] * fb[i];
        for (i = 0; i < 32; i++) p *= 1.0f + fa[i] / 4096.0f;
        for (i = 0; i < 64; i++) da[i] = (double)fa[i] / (double)fb[i];
        for (i = 0; i < 64; i++) d += da[i] * da[i];
        printf("float sum %.6g prod %.6g dsum %.10g\n", s, p, d);
        printf("conv %d %d %u %.3f %.3f\n", (int)fa[5], (int)(fa[6] * 100.0f),
               (unsigned)(fb[7] * 1000.0f), (double)(float)(int32_t)h, (double)(1.0f / fb[9]));
        printf("math %.6f %.6f %.6f\n", sqrt(2.0), sqrtf(3.0f), fabs(-2.5));
    }

    /* strings */
    {
        char s1[64], s2[64];
        strcpy(s1, "software pipelined loop");
        memcpy(s2, s1, sizeof(s1));
        strcat(s2, " buffer");
        printf("str %d %d %s %d\n", (int)strlen(s2), strcmp(s1, s2) < 0, strchr(s2, 'p'),
               atoi("-4096"));
    }
    printf("done\n");
    return 0;
}
