/* SPDX-License-Identifier: MIT */
/* C674x intrinsics cross-check: each intrinsic over the same inputs, hashed.
 * TI build uses the real instructions; the host build uses c6x_host.h. */
#include <stdio.h>
#include <stdint.h>
#ifdef __TI_COMPILER_VERSION__
#include <c6x.h>
#define MPYLI(a, b) _dtoll(_mpyli(a, b))
#define MPYHI(a, b) _dtoll(_mpyhi(a, b))
#else
#include "c6x_host.h"
#define MPYLI(a, b) _mpyli(a, b)
#define MPYHI(a, b) _mpyhi(a, b)
#endif

#define N 512
static int32_t A[N], B[N];
static uint32_t R[N];
static long long L[N];
static uint32_t seed = 0x1234567;
static uint32_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }

static uint32_t hash32(const uint32_t *p, int n) { uint32_t h = 2166136261u; for (int i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; } return h; }
static uint32_t hash64(const long long *p, int n) { uint32_t h = 2166136261u; for (int i = 0; i < n; i++) { h ^= (uint32_t)p[i]; h *= 16777619u; h ^= (uint32_t)((uint64_t)p[i] >> 32); h *= 16777619u; } return h; }

#define T32(name, expr) do { for (int i = 0; i < N; i++) { int32_t a = A[i], b = B[i]; (void)a; (void)b; R[i] = (uint32_t)(expr); } \
    printf("%-10s %08lx\n", name, (unsigned long)hash32(R, N)); } while (0)
#define T64(name, expr) do { for (int i = 0; i < N; i++) { int32_t a = A[i], b = B[i]; (void)a; (void)b; L[i] = (long long)(expr); } \
    printf("%-10s %08lx\n", name, (unsigned long)hash64(L, N)); } while (0)

int main(void)
{
    static const int32_t sp[] = { 0, 1, -1, 0x7fffffff, (int32_t)0x80000000, 0x7fff, 0x8000, -0x8000, 0xffff,
                                  0x00010001, 0x7fff7fff, (int32_t)0x80008000, 31, 32, 33, 39, 40, 63, -31, -32 };
    int ns = sizeof(sp) / sizeof(sp[0]);
    for (int i = 0; i < N; i++) {
        A[i] = i < ns * ns ? sp[i % ns] : (int32_t)rnd();
        B[i] = i < ns * ns ? sp[i / ns] : (int32_t)rnd();
        if (i % 7 == 3) B[i] = (int32_t)(rnd() & 63) - 32;     /* small shift counts */
        if (i % 11 == 5) { uint32_t v = rnd(), sh = rnd() & 31; A[i] = (int32_t)(v >> sh); } /* varied magnitudes */
    }
#ifdef DUMP
    for (int i = 0; i < 24; i++) printf("%d %08lx %08lx %08lx\n", i, (unsigned long)A[i], (unsigned long)B[i], (unsigned long)_sadd(A[i], B[i]));
#endif
    T32("sadd", _sadd(a, b));
#ifdef DUMP
    for (int i = 0; i < N; i++) printf("R %d %08lx\n", i, (unsigned long)R[i]);
    printf("H %08lx\n", (unsigned long)hash32(R, N));
#endif
    T32("ssub", _ssub(a, b)); T32("sshl", _sshl(a, (unsigned)b & 31));
    T32("smpy", _smpy(a, b)); T32("smpyh", _smpyh(a, b)); T32("smpyhl", _smpyhl(a, b)); T32("smpylh", _smpylh(a, b));
    T32("norm", _norm(a)); T32("lnorm", _lnorm(((__int40_t)a << 7) + b)); T32("sat", _sat(((__int40_t)a << 6) + b));
    T64("lsadd", _lsadd(a, ((__int40_t)b << 7))); T64("lssub", _lssub(a, ((__int40_t)b << 7)));
    T32("abs", _abs(a));
    T32("mpy", _mpy(a, b)); T32("mpyh", _mpyh(a, b)); T32("mpyhl", _mpyhl(a, b)); T32("mpylh", _mpylh(a, b));
    T32("mpyu", _mpyu(a, b)); T32("mpysu", _mpysu(a, b)); T32("mpyus", _mpyus(a, b));
    T32("mpyhu", _mpyhu(a, b)); T32("mpyhsu", _mpyhsu(a, b)); T32("mpyhus", _mpyhus(a, b));
    T32("ext", _ext(a, 7, 19)); T32("extu", _extu(a, 3, 27)); T32("extr", _extr(a, b & 0x3ff)); T32("extur", _extur(a, b & 0x3ff));
    T32("set", _set(a, 4, 17)); T32("clr", _clr(a, 9, 30)); T32("lmbd0", _lmbd(0, a)); T32("lmbd1", _lmbd(1, a));
    T32("add2", _add2(a, b)); T32("sub2", _sub2(a, b)); T32("sadd2", _sadd2(a, b)); T32("ssub2", _ssub2(a, b));
    T32("max2", _max2(a, b)); T32("min2", _min2(a, b));
    T32("pack2", _pack2(a, b)); T32("packh2", _packh2(a, b)); T32("packhl2", _packhl2(a, b)); T32("packlh2", _packlh2(a, b));
    T32("packh4", _packh4(a, b)); T32("packl4", _packl4(a, b)); T32("spack2", _spack2(a, b)); T32("spacku4", _spacku4(a, b));
    T32("dotp2", _dotp2(a, b)); T32("dotpn2", _dotpn2(a, b)); T32("dotprsu2", _dotprsu2(a, b));
    T32("dotpu4", _dotpu4(a, b)); T32("dotpsu4", _dotpsu4(a, b));
    T64("mpyli", MPYLI(a, b)); T64("mpyhi", MPYHI(a, b)); T32("mpylir", _mpylir(a, b)); T32("mpyhir", _mpyhir(a, b));
    T64("mpy2ll", _mpy2ll(a, b)); T32("mpy32", _mpy32(a, b)); T64("mpy32ll", _mpy32ll(a, b));
    T64("mpy32su", _mpy32su(a, b)); T64("mpy32u", _mpy32u(a, b));
    T32("sshvl", _sshvl(a, b)); T32("sshvr", _sshvr(a, b)); T32("rotl", _rotl(a, b));
    T32("shr2", _shr2(a, b)); T32("shru2", _shru2(a, b));
    T32("cmpgt2", _cmpgt2(a, b)); T32("cmpeq2", _cmpeq2(a, b)); T32("cmpeq4", _cmpeq4(a, b)); T32("cmpgtu4", _cmpgtu4(a, b));
    T32("subc", _subc(a, b)); T32("avg2", _avg2(a, b)); T32("avgu4", _avgu4(a, b));
    T32("bitc4", _bitc4(a)); T32("bitr", _bitr(a)); T32("deal", _deal(a)); T32("shfl", _shfl(a)); T32("swap4", _swap4(a));
    T32("unpkhu4", _unpkhu4(a)); T32("unpklu4", _unpklu4(a)); T32("saddu4", _saddu4(a, b)); T32("abs2", _abs2(a));
    T32("maxu4", _maxu4(a, b)); T32("minu4", _minu4(a, b)); T32("subabs4", _subabs4(a, b));
    T32("xpnd2", _xpnd2(a)); T32("xpnd4", _xpnd4(a)); T32("shlmb", _shlmb(a, b)); T32("shrmb", _shrmb(a, b));
    T64("cmpy", _cmpy(a, b)); T64("addsub", _addsub(a, b)); T64("dpack2", _dpack2(a, b)); T64("dmv", _dmv(a, b));
    T32("smpy32", _smpy32(a, b));
    /* plain C that the compiler turns into the same kinds of instructions */
    T32("c_div", (b | 1) == -1 ? a : a / (b | 1)); T32("c_udiv", (uint32_t)a / ((uint32_t)b | 1u)); T32("c_mod", (b | 1) == -1 ? 0 : a % (b | 1));
    T64("c_mul64", (long long)a * b + ((long long)b << 20)); T32("c_shift", (a << (b & 31)) ^ ((uint32_t)a >> (b & 31)));
    T32("c_cmp", (a < b) | (a == b) << 1 | ((uint32_t)a > (uint32_t)b) << 2);
    printf("done\n");
    return 0;
}
