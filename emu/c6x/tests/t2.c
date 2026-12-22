/* SPDX-License-Identifier: MIT */
/* float/double bit-level checks: prints raw bits so printf's own float code is not involved */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
static uint32_t fb(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static uint64_t db(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
static void pd(const char *n, double d) { uint64_t u = db(d); printf("%s %08lx%08lx\n", n, (unsigned long)(uint32_t)(u >> 32), (unsigned long)(uint32_t)u); }
static void pf(const char *n, float f) { printf("%s %08lx\n", n, (unsigned long)fb(f)); }
volatile double va = 1.5, vb = -0.375, vc = 1e10, vd = 3.0;
volatile float fa = 1.5f, fb2 = -0.375f, fc = 1e10f, fd = 3.0f;
volatile int32_t vi = -123456789; volatile uint32_t vu = 4000000000u;
int main(void)
{
    pd("add", va + vb); pd("sub", va - vb); pd("subr", vb - va); pd("mul", va * vb);
    pd("mul2", vc * vd); pd("div", va / vd); pd("div2", vc / vb);
    pd("i2d", (double)vi); pd("u2d", (double)vu); pd("f2d", (double)fa);
    printf("d2i %ld %ld\n", (long)(int32_t)(vc / 8.0), (long)(int32_t)(va * -7.0));
    printf("d2u %lu\n", (unsigned long)(uint32_t)(vc / 4.0));
    pf("d2f", (float)vc);
    pf("fadd", fa + fb2); pf("fsub", fa - fb2); pf("fsubr", fb2 - fa); pf("fmul", fa * fb2);
    pf("fdiv", fa / fd); pf("fdiv2", fc / fb2); pf("i2f", (float)vi); pf("u2f", (float)vu);
    printf("f2i %ld %ld\n", (long)(int32_t)(fc / 100.0f), (long)(int32_t)(fa * -7.0f));
    printf("cmp %d %d %d %d %d %d\n", va < vb, va > vb, va == vd, fa < fb2, fa > fb2, fa == fd / 2.0f);
    pd("dsq", va * va + vb * vb);
    { double x = 0.1; int i; for (i = 0; i < 10; i++) x = x * 1.1 + 0.01; pd("loop", x); }
    { double x = 123.456; int i = (int)x; pd("frac", x - i); pd("mul10", (x - i) * 10.0); }
    return 0;
}
