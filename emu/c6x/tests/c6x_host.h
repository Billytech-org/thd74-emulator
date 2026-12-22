/* SPDX-License-Identifier: MIT */
/* Host (gcc) versions of the TI C6000 intrinsics used by t3.c, written from
 * the instruction descriptions in SPRUFE8B. Only for the cross-check. */
#include <stdint.h>
#include <string.h>
typedef int64_t __int40_t;
static int32_t h_sat32(int64_t v) { return v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : (int32_t)v; }
static int64_t h_sat40(int64_t v) { int64_t m = ((int64_t)1 << 39); return v >= m ? m - 1 : v < -m ? -m : v; }
static int16_t h_sat16(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v; }
#define H16(x) ((int32_t)(int16_t)((uint32_t)(x) >> 16))
#define L16(x) ((int32_t)(int16_t)(x))
#define UH16(x) ((uint32_t)(x) >> 16)
#define UL16(x) ((uint32_t)(x) & 0xffff)
#define BY(x, i) (((uint32_t)(x) >> (8 * (i))) & 0xff)
#define SBY(x, i) ((int32_t)(int8_t)((uint32_t)(x) >> (8 * (i))))
#define P16(h, l) (((uint32_t)(h) << 16) | ((uint32_t)(l) & 0xffff))
static int _sadd(int a, int b) { return h_sat32((int64_t)a + b); }
static int _ssub(int a, int b) { return h_sat32((int64_t)a - b); }
static int _sshl(int a, unsigned n) { n &= 63; if (!a) return 0; if (n > 31) return a > 0 ? INT32_MAX : INT32_MIN; return h_sat32((int64_t)a << n); }
static int _smpy(int a, int b) { int p = L16(a) * L16(b); return p == 0x40000000 ? INT32_MAX : (int)((uint32_t)p << 1); }
static int _smpyh(int a, int b) { int p = H16(a) * H16(b); return p == 0x40000000 ? INT32_MAX : (int)((uint32_t)p << 1); }
static int _smpyhl(int a, int b) { int p = H16(a) * L16(b); return p == 0x40000000 ? INT32_MAX : (int)((uint32_t)p << 1); }
static int _smpylh(int a, int b) { int p = L16(a) * H16(b); return p == 0x40000000 ? INT32_MAX : (int)((uint32_t)p << 1); }
static unsigned _norm(int a) { uint32_t u = a < 0 ? ~(uint32_t)a : (uint32_t)a; int n = 0; if (!u) return 31; while (!(u & 0x40000000u)) { u <<= 1; n++; } return n; }
static unsigned _lnorm(__int40_t a) { uint64_t u = (a < 0 ? ~(uint64_t)a : (uint64_t)a) & 0x7fffffffffull; int n = 0; if (!u) return 39; while (!(u & ((uint64_t)1 << 38))) { u <<= 1; n++; } return n; }
static int _sat(__int40_t a) { return h_sat32(a); }
static __int40_t _lsadd(int a, __int40_t b) { return h_sat40((int64_t)a + b); }
static __int40_t _lssub(int a, __int40_t b) { return h_sat40((int64_t)a - b); }
static int _abs(int a) { return a == INT32_MIN ? INT32_MAX : a < 0 ? -a : a; }
static int _mpy(int a, int b) { return L16(a) * L16(b); }
static int _mpyh(int a, int b) { return H16(a) * H16(b); }
static int _mpyhl(int a, int b) { return H16(a) * L16(b); }
static int _mpylh(int a, int b) { return L16(a) * H16(b); }
static unsigned _mpyu(unsigned a, unsigned b) { return UL16(a) * UL16(b); }
static int _mpysu(int a, unsigned b) { return L16(a) * (int32_t)UL16(b); }
static int _mpyus(unsigned a, int b) { return (int32_t)UL16(a) * L16(b); }
static unsigned _mpyhu(unsigned a, unsigned b) { return UH16(a) * UH16(b); }
static int _mpyhsu(int a, unsigned b) { return H16(a) * (int32_t)UH16(b); }
static int _mpyhus(unsigned a, int b) { return (int32_t)UH16(a) * H16(b); }
static int _ext(int a, unsigned s, unsigned t) { return (int)((int32_t)((uint32_t)a << s) >> t); }
static unsigned _extu(unsigned a, unsigned s, unsigned t) { return (a << s) >> t; }
static int _extr(int a, int b) { return _ext(a, (b >> 5) & 31, b & 31); }
static unsigned _extur(unsigned a, int b) { return _extu(a, (b >> 5) & 31, b & 31); }
static unsigned _set(unsigned a, unsigned lo, unsigned hi) { for (unsigned i = lo; i <= hi; i++) a |= 1u << i; return a; }
static unsigned _clr(unsigned a, unsigned lo, unsigned hi) { for (unsigned i = lo; i <= hi; i++) a &= ~(1u << i); return a; }
static unsigned _lmbd(unsigned b, unsigned v) { unsigned n = 0; b &= 1; while (n < 32 && ((v >> (31 - n)) & 1) != b) n++; return n; }
static int _add2(int a, int b) { return (int)P16(H16(a) + H16(b), L16(a) + L16(b)); }
static int _sub2(int a, int b) { return (int)P16(H16(a) - H16(b), L16(a) - L16(b)); }
static int _sadd2(int a, int b) { return (int)P16(h_sat16(H16(a) + H16(b)), h_sat16(L16(a) + L16(b))); }
static int _ssub2(int a, int b) { return (int)P16(h_sat16(H16(a) - H16(b)), h_sat16(L16(a) - L16(b))); }
static int _max2(int a, int b) { return (int)P16(H16(a) > H16(b) ? H16(a) : H16(b), L16(a) > L16(b) ? L16(a) : L16(b)); }
static int _min2(int a, int b) { return (int)P16(H16(a) < H16(b) ? H16(a) : H16(b), L16(a) < L16(b) ? L16(a) : L16(b)); }
static unsigned _pack2(unsigned a, unsigned b) { return P16(a, b); }
static unsigned _packh2(unsigned a, unsigned b) { return P16(a >> 16, b >> 16); }
static unsigned _packhl2(unsigned a, unsigned b) { return P16(a >> 16, b); }
static unsigned _packlh2(unsigned a, unsigned b) { return P16(a, b >> 16); }
static unsigned _packh4(unsigned a, unsigned b) { return BY(a,3) << 24 | BY(a,1) << 16 | BY(b,3) << 8 | BY(b,1); }
static unsigned _packl4(unsigned a, unsigned b) { return BY(a,2) << 24 | BY(a,0) << 16 | BY(b,2) << 8 | BY(b,0); }
static int _spack2(int a, int b) { return (int)P16(h_sat16(a), h_sat16(b)); }
static unsigned _spacku4(int a, int b) { int v[4] = { H16(a), L16(a), H16(b), L16(b) }; unsigned r = 0; for (int i = 0; i < 4; i++) r |= (unsigned)(v[i] < 0 ? 0 : v[i] > 255 ? 255 : v[i]) << (24 - 8 * i); return r; }
static int _dotp2(int a, int b) { return H16(a) * H16(b) + L16(a) * L16(b); }
static int _dotpn2(int a, int b) { return H16(a) * H16(b) - L16(a) * L16(b); }
static int _dotprsu2(int a, unsigned b) { return (int)(((int64_t)H16(a) * UH16(b) + (int64_t)L16(a) * UL16(b) + 0x8000) >> 16); }
static unsigned _dotpu4(unsigned a, unsigned b) { unsigned r = 0; for (int i = 0; i < 4; i++) r += BY(a, i) * BY(b, i); return r; }
static int _dotpsu4(int a, unsigned b) { int r = 0; for (int i = 0; i < 4; i++) r += SBY(a, i) * (int)BY(b, i); return r; }
static long long _mpyli(int a, int b) { return (long long)L16(a) * b; }
static long long _mpyhi(int a, int b) { return (long long)H16(a) * b; }
static int _mpylir(int a, int b) { return (int)(((long long)L16(a) * b + 0x4000) >> 15); }
static int _mpyhir(int a, int b) { return (int)(((long long)H16(a) * b + 0x4000) >> 15); }
static long long _mpy2ll(int a, int b) { return (long long)((uint64_t)(uint32_t)(H16(a) * H16(b)) << 32 | (uint32_t)(L16(a) * L16(b))); }
static int _mpy32(int a, int b) { return (int)((uint32_t)a * (uint32_t)b); }
static long long _mpy32ll(int a, int b) { return (long long)a * b; }
static long long _mpy32su(int a, unsigned b) { return (long long)a * (long long)b; }
static unsigned long long _mpy32u(unsigned a, unsigned b) { return (unsigned long long)a * b; }
static int _sshvl(int a, int n) { if (n >= 0) return h_sat32((int64_t)a << (n > 31 ? 31 : n)); n = -n; return a >> (n > 31 ? 31 : n); }
static int _sshvr(int a, int n) { if (n >= 0) return a >> (n > 31 ? 31 : n); n = -n; return h_sat32((int64_t)a << (n > 31 ? 31 : n)); }
static unsigned _rotl(unsigned a, unsigned n) { n &= 31; return n ? (a << n) | (a >> (32 - n)) : a; }
static int _shr2(int a, unsigned n) { n &= 31; if (n > 15) n = 15; return (int)P16(H16(a) >> n, L16(a) >> n); }
static unsigned _shru2(unsigned a, unsigned n) { n &= 31; if (n > 15) return 0; return P16(UH16(a) >> n, UL16(a) >> n); }
static int _cmpgt2(int a, int b) { return (H16(a) > H16(b)) << 1 | (L16(a) > L16(b)); }
static int _cmpeq2(int a, int b) { return (H16(a) == H16(b)) << 1 | (L16(a) == L16(b)); }
static int _cmpeq4(int a, int b) { int r = 0; for (int i = 0; i < 4; i++) r |= (BY(a, i) == BY(b, i)) << i; return r; }
static int _cmpgtu4(unsigned a, unsigned b) { int r = 0; for (int i = 0; i < 4; i++) r |= (BY(a, i) > BY(b, i)) << i; return r; }
static unsigned _subc(unsigned a, unsigned b) { return a >= b ? ((a - b) << 1) + 1 : a << 1; }
static int _avg2(int a, int b) { return (int)P16((H16(a) + H16(b) + 1) >> 1, (L16(a) + L16(b) + 1) >> 1); }
static unsigned _avgu4(unsigned a, unsigned b) { unsigned r = 0; for (int i = 0; i < 4; i++) r |= ((BY(a, i) + BY(b, i) + 1) >> 1) << (8 * i); return r; }
static unsigned _bitc4(unsigned a) { unsigned r = 0; for (int i = 0; i < 4; i++) r |= (unsigned)__builtin_popcount(BY(a, i)) << (8 * i); return r; }
static unsigned _bitr(unsigned a) { unsigned r = 0; for (int i = 0; i < 32; i++) r |= ((a >> i) & 1) << (31 - i); return r; }
static unsigned _deal(unsigned a) { unsigned r = 0; for (int i = 0; i < 16; i++) { r |= ((a >> (2*i+1)) & 1) << (16 + i); r |= ((a >> (2*i)) & 1) << i; } return r; }
static unsigned _shfl(unsigned a) { unsigned r = 0; for (int i = 0; i < 16; i++) { r |= ((a >> (16 + i)) & 1) << (2*i+1); r |= ((a >> i) & 1) << (2*i); } return r; }
static unsigned _swap4(unsigned a) { return ((a & 0x00ff00ffu) << 8) | ((a >> 8) & 0x00ff00ffu); }
static unsigned _unpkhu4(unsigned a) { return BY(a, 3) << 16 | BY(a, 2); }
static unsigned _unpklu4(unsigned a) { return BY(a, 1) << 16 | BY(a, 0); }
static unsigned _saddu4(unsigned a, unsigned b) { unsigned r = 0; for (int i = 0; i < 4; i++) { unsigned s = BY(a, i) + BY(b, i); r |= (s > 255 ? 255 : s) << (8 * i); } return r; }
static int _abs2(int a) { int h = H16(a), l = L16(a); h = h == -32768 ? 32767 : h < 0 ? -h : h; l = l == -32768 ? 32767 : l < 0 ? -l : l; return (int)P16(h, l); }
static unsigned _maxu4(unsigned a, unsigned b) { unsigned r = 0; for (int i = 0; i < 4; i++) r |= (BY(a, i) > BY(b, i) ? BY(a, i) : BY(b, i)) << (8 * i); return r; }
static unsigned _minu4(unsigned a, unsigned b) { unsigned r = 0; for (int i = 0; i < 4; i++) r |= (BY(a, i) < BY(b, i) ? BY(a, i) : BY(b, i)) << (8 * i); return r; }
static unsigned _subabs4(unsigned a, unsigned b) { unsigned r = 0; for (int i = 0; i < 4; i++) { int d = (int)BY(a, i) - (int)BY(b, i); r |= (unsigned)(d < 0 ? -d : d) << (8 * i); } return r; }
static unsigned _xpnd2(unsigned a) { return ((a & 2) ? 0xffff0000u : 0) | ((a & 1) ? 0xffffu : 0); }
static unsigned _xpnd4(unsigned a) { unsigned r = 0; for (int i = 0; i < 4; i++) if (a & (1u << i)) r |= 0xffu << (8 * i); return r; }
static unsigned _shlmb(unsigned a, unsigned b) { return (b << 8) | (a >> 24); }
static unsigned _shrmb(unsigned a, unsigned b) { return (b >> 8) | (a << 24); }
static long long _cmpy(unsigned a, unsigned b) { int64_t e = (int64_t)L16(a) * H16(b) + (int64_t)H16(a) * L16(b); int32_t o = H16(a) * H16(b) - L16(a) * L16(b); return (long long)(((uint64_t)(uint32_t)o << 32) | (uint32_t)h_sat32(e)); }
static long long _addsub(int a, int b) { return (long long)(((uint64_t)(uint32_t)(a + b) << 32) | (uint32_t)(a - b)); }
static long long _dpack2(unsigned a, unsigned b) { return (long long)(((uint64_t)P16(a >> 16, b >> 16) << 32) | P16(a, b)); }
static long long _dmv(unsigned a, unsigned b) { return (long long)(((uint64_t)a << 32) | b); }
static int _smpy32(int a, int b) { if (a == INT32_MIN && b == INT32_MIN) return INT32_MAX; return (int)(((int64_t)a * b) >> 31); }
static long long _itoll(unsigned h, unsigned l) { return (long long)(((uint64_t)h << 32) | l); }
static unsigned _hill(long long v) { return (unsigned)((uint64_t)v >> 32); }
static unsigned _loll(long long v) { return (unsigned)v; }
static unsigned _ftoi(float f) { unsigned u; memcpy(&u, &f, 4); return u; }
static int _spint(float f) { return (int)__builtin_nearbyintf(f); }
