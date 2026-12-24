// Fast, correctly rounded fused multiply-add for game_full.so on x86-64 without FMA3: the PS4's Jaguar (btver2).
//
// The lift's FP lowering (references/totk/runtime/simd_fp.h) needs ARM's single rounding. Float lanes already do it
// inline (fma_rn_s / fma_rn_v: the product of two floats is exact in a double). Double lanes call fma: 126k call
// sites in the library, 115k of them the two lanes of a vector FMLA .2d. Without this file each of those goes through
// the PLT to the eboot's libc fma, musl's integer emulation. full_prelude.h sends the double calls here instead,
// directly: ff_fma for a scalar, ff_fma2 for both lanes of a vector at once.
//
// Fast path (round-to-nearest, operands in a range that keeps every intermediate normal):
//   ph + pl = x*y exactly                 Dekker's product with Veltkamp's split (2^27 + 1)
//   th + tl = z + ph exactly              Knuth's TwoSum
//   v = tl + pl rounded to odd            TwoSum, then the last bit set toward the exact sum when it is inexact
//   r = th + v, rounded to nearest        Boldo and Melquiond, "Emulation of FMA and correctly rounded sums: proved
//                                         algorithms using rounding to odd", IEEE TC 57(4), 2008.
// The odd rounding keeps v two or more bits finer than the result's ulp (|tl + pl| <= 1.5 ulp(th) unless z + ph
// cancelled exactly, when tl = 0 and v = pl exactly), so it cannot move th + v across a rounding boundary or onto one.
//
// The range (exponents Ex = floor(log2 |x|)): Ex and Ey in [-970, 995], Ex + Ey in [-918, 1020], z zero or Ez in
// [-970, 1021]. Then every exact intermediate is a multiple of 2^-1022, so none is subnormal (MXCSR FTZ and DAZ cannot
// change them), and none overflows (the split of x is below 2^1023, z + ph below 2^1023). The result is normal or an
// exact zero, which takes the sign IEEE gives an exact cancellation in round-to-nearest (+0), as th + v does.
//
// Everything else takes the slow path: zero, subnormal, infinite and NaN operands, results that can overflow or
// underflow, and any rounding mode but nearest (simd_fp.h's slow paths set MXCSR.RC to FPCR.RMode before they call
// fma). The slow path is TotK's runtime/fma.c, musl's integer method: correctly rounded in the MXCSR rounding mode,
// with MXCSR DAZ and FTZ honoured (plus two FTZ corrections, at ff_fma_slow). The test for the fast path is a handful
// of packed compares and one branch; the rounding mode is part of it, read from the rounding of two additions on
// opaque constants rather than with STMXCSR, which goes through memory.
//
// Also here: fma and fmaf under their libm names, for any call the prelude does not catch. They are hidden like the
// rest of the library, so a call from lifted code binds to them directly and the library imports no libm fma.
// port/live/full/test_fma.c checks all of it against the host's FMA instruction; see check_fma.sh.
#include <float.h>
#include <immintrin.h>
#include <stdint.h>
#include <string.h>

#if defined(__x86_64__) && !defined(__FMA__)

#pragma STDC FP_CONTRACT OFF

// The slow path, under other names: ff_fma_slow_impl and ff_fmaf_slow_impl.
#define fma ff_fma_slow_impl
#define fmaf ff_fmaf_slow_impl
#include "../../../references/totk/runtime/fma.c"
#undef fma
#undef fmaf

#define FF_FMA_IMPL
#include "full_prelude.h"

#define FF_INLINE static inline __attribute__((always_inline))

typedef ff_fma_v2d ff_v2d;
typedef uint64_t ff_v2u __attribute__((vector_size(16)));

FF_INLINE uint64_t ff_bits(double x) { uint64_t u; memcpy(&u, &x, sizeof u); return u; }
FF_INLINE double ff_double(uint64_t u) { double x; memcpy(&x, &u, sizeof x); return x; }

// The fast path's entry test, as packed compares that end in one MOVMSKPD and one branch. Each yields a mask of two
// lanes (all ones where the condition holds); a NaN fails every compare.
//
// Round-to-nearest: 1 + 0.75 ulp rounds up only in nearest and upward, -1 - 0.75 ulp rounds away from zero only in
// nearest and downward. The asm hides the operands, so the addition runs in the caller's MXCSR mode. Cheaper than
// STMXCSR, which goes through memory.
FF_INLINE ff_v2u ff_nearest_mask(void) {
    ff_v2d one = {1.0, -1.0};
    __asm__("" : "+x"(one));
    return (ff_v2u)(one + (ff_v2d){0x1.8p-53, -0x1.8p-53} == (ff_v2d){0x1.0000000000001p0, -0x1.0000000000001p0});
}

#define FF_ABS(v) ((ff_v2d)((ff_v2u)(v) & 0x7fffffffffffffffull))
#define FF_V2(a, b) ((ff_v2d){a, b})

// The range of the top of the file, on the values: x and y in [2^-970, 2^996), z zero or in [2^-970, 2^1022), and the
// product x*y in [2^-917, 2^1020) (its exponent is Ex+Ey or one more, so this is inside Ex+Ey in [-918, 1020]).
FF_INLINE int ff_fast_ok(double x, double y, double z, double p) {
    ff_v2d a = FF_ABS(FF_V2(x, y)), b = FF_ABS(FF_V2(p, z));
    ff_v2u ok = (ff_v2u)(a >= 0x1p-970) & (ff_v2u)(a < 0x1p996) & (ff_v2u)(b < FF_V2(0x1p1020, 0x1p1022)) &
                ((ff_v2u)(b >= FF_V2(0x1p-917, 0x1p-970)) | ((ff_v2u)(b == 0) & (ff_v2u){0, ~0ull})) &
                ff_nearest_mask();
    return _mm_movemask_pd((__m128d)ok) == 3;
}

FF_INLINE int ff_fast_ok2(ff_v2d x, ff_v2d y, ff_v2d z, ff_v2d p) {
    ff_v2d ax = FF_ABS(x), ay = FF_ABS(y), az = FF_ABS(z), ap = FF_ABS(p);
    ff_v2u ok = (ff_v2u)(ax >= 0x1p-970) & (ff_v2u)(ax < 0x1p996) & (ff_v2u)(ay >= 0x1p-970) &
                (ff_v2u)(ay < 0x1p996) & (ff_v2u)(ap >= 0x1p-917) & (ff_v2u)(ap < 0x1p1020) &
                ((ff_v2u)(az >= 0x1p-970) | (ff_v2u)(az == 0)) & (ff_v2u)(az < 0x1p1022) & ff_nearest_mask();
    return _mm_movemask_pd((__m128d)ok) == 3;
}

#define FF_SPLIT 134217729.0   // 2^27 + 1

// The fast path for a scalar (T double) or for both lanes of a vector (T ff_v2d). FF_ODD(s, e) rounds s to odd: when
// e (the error of s) is not zero, step s one ulp toward the exact sum if their signs differ, then set its last bit.
#define FF_CORE(T, x, y, z, out)                                                                                 \
    do {                                                                                                         \
        T ph = x * y;                                                                                            \
        T tx = FF_SPLIT * x, xh = tx - (tx - x), xl = x - xh;                                                    \
        T ty = FF_SPLIT * y, yh = ty - (ty - y), yl = y - yh;                                                    \
        T pl = ((xh * yh - ph) + xh * yl + xl * yh) + xl * yl;                                                   \
        T th = z + ph, tb = th - z, tl = (z - (th - tb)) + (ph - tb);                                            \
        T s = tl + pl, sb = s - tl, e = (tl - (s - sb)) + (pl - sb);                                             \
        FF_ODD(s, e);                                                                                            \
        out = th + s;                                                                                            \
    } while (0)

// The scalar's odd step stays in an XMM register (SSE2 integer ops on lane 0): moving s and e to general registers and
// back costs more than the arithmetic, the more so on Jaguar.
FF_INLINE double ff_fma_fast(double x, double y, double z) {
    double r;
#define FF_ODD(s, e)                                                                                             \
    do {                                                                                                         \
        __m128d vsd = _mm_set_sd(s), ved = _mm_set_sd(e);                                                        \
        __m128i vs = _mm_castpd_si128(vsd), ve = _mm_castpd_si128(ved);                                          \
        __m128i inexact = _mm_castpd_si128(_mm_cmpneq_sd(ved, _mm_setzero_pd()));                                \
        __m128i odd = _mm_or_si128(_mm_sub_epi64(vs, _mm_srli_epi64(_mm_xor_si128(vs, ve), 63)),                \
                                   _mm_cvtsi32_si128(1));                                                        \
        s = _mm_cvtsd_f64(_mm_castsi128_pd(_mm_or_si128(_mm_and_si128(inexact, odd),                             \
                                                        _mm_andnot_si128(inexact, vs))));                        \
    } while (0)
    FF_CORE(double, x, y, z, r);
#undef FF_ODD
    return r;
}

FF_INLINE ff_v2d ff_fma2_fast(ff_v2d x, ff_v2d y, ff_v2d z) {
    ff_v2d r;
#define FF_ODD(s, e)                                                                                             \
    do {                                                                                                         \
        ff_v2u us = (ff_v2u)s, ue = (ff_v2u)e, inexact = (ff_v2u)(e != 0);                                       \
        s = (ff_v2d)((us & ~inexact) | (((us - ((us ^ ue) >> 63)) | 1) & inexact));                              \
    } while (0)
    FF_CORE(ff_v2d, x, y, z, r);
#undef FF_ODD
    return r;
}

// Two cases where runtime/fma.c and the FMA instruction differ, both under MXCSR.FTZ:
// - a result that rounds to +-DBL_MIN from below. x86 detects tininess after rounding to 53 bits with an unbounded
//   exponent and flushes when that is below DBL_MIN; fma.c keeps DBL_MIN.
// - an exact zero from subnormal operands (1 * 2^-1074 - 2^-1074): fma.c computes x*y + z there, the product is
//   flushed, and the sum is flushed to -0 where the instruction gives the +0 of an exact cancellation.
// Both are decided 2^128 higher, where no subnormal gets in the way: the smaller factor and z are scaled, which is
// exact, and the result is flushed (to the sign of the scaled one) when it is below the scaled DBL_MIN. Either case
// needs |z| below about 2^-968 (the sum is a multiple of its smallest operand's ulp), so nothing overflows; the test
// on z keeps large operands away. simd_fp.h re-examines +-DBL_MIN results anyway (FREDO); this is for equality.
static __attribute__((noinline, cold)) double ff_fma_slow(double x, double y, double z) {
    double r = ff_fma_slow_impl(x, y, z);
    uint64_t a = ff_bits(r) & ~(1ull << 63);
    if ((a == 0 || a == 0x0010000000000000ull) && (_mm_getcsr() & MXCSR_FTZ) && __builtin_fabs(z) < 0x1p-800) {
        int small_x = (ff_bits(x) & ~(1ull << 63)) < (ff_bits(y) & ~(1ull << 63));
        double xs = small_x ? x * 0x1p128 : x, ys = small_x ? y : y * 0x1p128;
        double rs = ff_fma_slow_impl(xs, ys, z * 0x1p128);
        if (__builtin_fabs(rs) < 0x1p-894) r = ff_double(ff_bits(rs) & 1ull << 63);
    }
    return r;
}

FF_FMA_ABI double ff_fma(double x, double y, double z) {
    if (__builtin_expect(ff_fast_ok(x, y, z, x * y), 1)) return ff_fma_fast(x, y, z);
    return ff_fma_slow(x, y, z);
}

static __attribute__((noinline, cold)) ff_v2d ff_fma2_slow(ff_v2d x, ff_v2d y, ff_v2d z) {
    return (ff_v2d){ff_fma(x[0], y[0], z[0]), ff_fma(x[1], y[1], z[1])};
}

FF_FMA_ABI ff_v2d ff_fma2(ff_v2d x, ff_v2d y, ff_v2d z) {
    if (__builtin_expect(ff_fast_ok2(x, y, z, x * y), 1)) return ff_fma2_fast(x, y, z);
    return ff_fma2_slow(x, y, z);
}

// fmaf: the product of two floats is exact in a double. In round-to-nearest the double sum is rounded to odd
// (TwoSum, then the last bit), which leaves 29 spare bits for the one rounding to float. In a directed mode the plain
// double sum is already right: two roundings in the same direction make one. DAZ and FTZ act on the float operands
// (CVTSS2SD) and on the float result (CVTSD2SS) as they would on the FMA instruction. NaN and infinity make e NaN,
// which the ordered compares leave alone.
FF_FMA_ABI float ff_fmaf(float x, float y, float z) {
    double p = (double)x * (double)y, zd = z, s = p + zd;
    if (__builtin_expect(_mm_movemask_pd((__m128d)ff_nearest_mask()) == 3, 1)) {
        double b = s - p, e = (p - (s - b)) + (zd - b);
        uint64_t u = ff_bits(s);
        if ((e < 0) | (e > 0)) u = (u - ((u ^ ff_bits(e)) >> 63)) | 1;
        s = ff_double(u);
    }
    return (float)s;
}

#ifndef FF_FMA_NO_LIBM_NAMES
double fma(double x, double y, double z) { return ff_fma(x, y, z); }
float fmaf(float x, float y, float z) { return ff_fmaf(x, y, z); }
#endif

#endif
