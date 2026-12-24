// Included ahead of every lifted unit of game_full.so (tools/full_build.sh passes -include). The lifted sources stay as
// generated; this header only changes what two runtime macros expand to.
//
// fma: references/totk/runtime/simd_fp.h lowers double FMADD/FMLA/FRECPS/FRSQRTS to __builtin_elementwise_fma. Without
// an FMA instruction clang turns that into a call to libm's fma for every lane: two calls, with shuffles and spills,
// for each vector FMLA .2d. Here the builtin is a macro that picks port/live/full/ff_fma.c by type instead: ff_fma for
// a double, ff_fma2 for both lanes of a vf64 in one call. Both are hidden in the library, so the call is direct (no
// PLT, no import). float never gets here: simd_fp.h computes it inline (fma_rn_s, fma_rn_v). A build with FMA
// (__FMA__) keeps the instruction.
//
// FN_ENTER: with FF_FULL_NO_FNPROF (the release build) the function-entry profiling hook of cpu.h compiles to nothing,
// which removes a load of g_fnprof and a call to fnprof_hit from every lifted function. cpu.h is included first so
// that its definition is the one replaced; the chunks define RT_VLOCALS 1 before they include it, so it is defined
// the same way here.
#pragma once

#if defined(__x86_64__) && !defined(__FMA__)
#include <stdint.h>
#ifndef FF_FMA_ABI
#define FF_FMA_ABI __attribute__((visibility("hidden")))
#endif
typedef double ff_fma_v2d __attribute__((vector_size(16)));
FF_FMA_ABI double ff_fma(double x, double y, double z);
FF_FMA_ABI ff_fma_v2d ff_fma2(ff_fma_v2d x, ff_fma_v2d y, ff_fma_v2d z);
FF_FMA_ABI float ff_fmaf(float x, float y, float z);
#ifndef FF_FMA_IMPL
// vf64 is runtime/simd.h's type; the macro is only expanded inside simd_fp.h, where it exists. Any other operand type
// fails to compile rather than reaching libm.
#define __builtin_elementwise_fma(a, b, c) _Generic((a), double: ff_fma, float: ff_fmaf, vf64: ff_fma2)((a), (b), (c))
#endif
#endif

#if defined(FF_FULL_NO_FNPROF) && !defined(FF_FMA_IMPL)
#define RT_VLOCALS 1
#include "cpu.h"
#undef FN_ENTER
#ifdef FF_HLE_UNIT_H
// Native and direct-PLT sites (tools/hle/hle_scan.py, port/live/rt/hle_abi.h). FF_HLE_UNIT_H names the unit's own
// header, <out>/<unit>.h, which defines FF_HLE_AT_<address> for every function of the unit, spelled as the lifter
// spells FN_ENTER's argument (0x...ull): empty, or one of
//   FF_HLE_N(site, kind)                    the function runs ff_hle_<kind> (port/live/full/hle/hle_native.c)
//   FF_HLE_P(site, got, target, f_target)   the PLT stub calls f_target directly while the GOT word holds target
// FN_ENTER(a) is the first statement of every lifted function, before any register is loaded into a local, so the
// Cpu holds the guest's whole state there. A site tests its byte of ff_hle_site_on (the runtime's switch,
// port/live/rt/hle_ctl.c); when it is 0 the lift runs as before. Otherwise the function tail-calls the native routine
// or the PLT target, which leave through the Cpu what the lift would (x0 and memory; AAPCS64 lets a caller assume
// nothing of the other scratch registers; the PLT path sets x16/x17 as the stub does).
#include "hle_kinds.h"
#define FF_HLE_DECL(k) __attribute__((visibility("hidden"))) void ff_hle_##k(Cpu *c);
FF_HLE_KINDS(FF_HLE_DECL)
#undef FF_HLE_DECL
extern __attribute__((visibility("hidden"))) volatile uint8_t ff_hle_site_on[];
#include FF_HLE_UNIT_H
#define FF_HLE_N(i, kind)                                                                                        \
    do {                                                                                                         \
        if (ff_hle_site_on[i]) { __attribute__((musttail)) return ff_hle_##kind(c); }                             \
    } while (0)
#define FF_HLE_P(i, got, tgt, fn)                                                                                \
    do {                                                                                                         \
        if (ff_hle_site_on[i] && LD64(got) == (tgt)) {                                                           \
            c->x[16] = (got), c->x[17] = (tgt);                                                                  \
            __attribute__((musttail)) return fn(c);                                                              \
        }                                                                                                        \
    } while (0)
#define FF_HLE_AT(a) FF_HLE_AT_##a
#define FN_ENTER(a) FF_HLE_AT(a)

// Per-site dispatch (port/live/rt/hle_abi.h FfDispatchView): rt_dispatch(c), at every indirect branch of the lift,
// looks c->pc up in the runtime's table here and calls the function directly, so each branch site has its own host
// indirect call. An address outside the table, a hole, or a view not set yet (slots 0) calls rt_dispatch itself,
// which handles host functions and failures. The expression is a call, so the lift's
// `__attribute__((musttail)) return rt_dispatch(c);` stays a tail call.
#include "../../rt/hle_abi.h"
extern __attribute__((visibility("hidden"))) FfDispatchView ff_disp;
static inline __attribute__((always_inline)) GuestFn ff_dispatch_fn(uint64_t pc) {
    uint64_t n = __atomic_load_n(&ff_disp.slots, __ATOMIC_ACQUIRE);
    uint64_t i = __builtin_rotateright64(pc - ff_disp.lo, 2);
    uint32_t off = i < n ? ff_disp.slot[i] : 0;
    return __builtin_expect(off != 0, 1) ? (GuestFn)(ff_disp.anchor + off) : rt_dispatch;
}
#define rt_dispatch(c) (ff_dispatch_fn((c)->pc)(c))
#else
#define FN_ENTER(a) ((void)(a))
#endif
#endif
