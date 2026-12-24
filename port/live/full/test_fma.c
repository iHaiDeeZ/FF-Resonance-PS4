// Correctness and speed of port/live/full/ff_fma.c, on a Linux host with FMA (see check_fma.sh).
//
// Every result of ff_fma, ff_fma2 (both lanes) and ff_fmaf is compared bit for bit with the host's FMA instruction
// (test_fma_ref.c) under each MXCSR rounding mode, with and without DAZ and FTZ. Two NaNs count as equal: the lift
// replaces NaN results itself (simd_fp.h FN(fix)). The inputs are random bit patterns, random operands in and around
// the fast path's range, products that land exactly on a rounding tie with addends that break it or not, near
// cancellations, results near the underflow and overflow thresholds, and every triple of a list of edge values.
// This unit is compiled like the library (-march=btver2, no FMA), so the code under test cannot use the instruction.
//
// Then the speed on fast-path operands, through a function pointer so that every candidate pays the same call:
// ff_fma, ff_fma2, the slow path alone (TotK's runtime/fma.c, musl's integer method, compiled here), libm's fma
// (glibc; GLIBC_TUNABLES=glibc.cpu.hwcaps=-FMA,-AVX2 makes it pick its generic version), OpenOrbis's libc fma (the
// one the eboot links, renamed oo_fma by check_fma.sh; optional) and the FMA instruction.
//
// usage: test_fma [millions per generator per mode, default 1]   (exit status 1 on any mismatch)
#define FF_FMA_NO_LIBM_NAMES
#include "ff_fma.c"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

double hw_fma(double x, double y, double z);
float hw_fmaf(float x, float y, float z);
__attribute__((weak)) double oo_fma(double x, double y, double z);

static uint64_t rng[4] = {0x9e3779b97f4a7c15ull, 0xbf58476d1ce4e5b9ull, 0x94d049bb133111ebull, 0x2545f4914f6cdd1dull};
static uint64_t rnd(void) {   // xoshiro256**
    uint64_t r = ((rng[1] * 5) << 7 | (rng[1] * 5) >> 57) * 9, t = rng[1] << 17;
    rng[2] ^= rng[0], rng[3] ^= rng[1], rng[1] ^= rng[2], rng[0] ^= rng[3], rng[2] ^= t;
    rng[3] = rng[3] << 45 | rng[3] >> 19;
    return r;
}
static int64_t rrange(int64_t lo, int64_t hi) { return lo + (int64_t)(rnd() % (uint64_t)(hi - lo + 1)); }

// ---- double inputs
static double mkd(int sign, int64_t exp, uint64_t mant) {   // exp is biased; clamped to [0, 2047]
    if (exp < 0) exp = 0;
    if (exp > 2047) exp = 2047;
    return ff_double((uint64_t)sign << 63 | (uint64_t)exp << 52 | (mant & 0xfffffffffffffull));
}
static int expd(double x) { return ff_bits(x) >> 52 & 0x7ff; }
static double rd_exp(int64_t exp) { return mkd(rnd() & 1, exp, rnd()); }
static double ulpd(double x) { int e = expd(x); return e > 52 ? ff_double((uint64_t)(e - 52) << 52) : ff_double(1); }

typedef struct { double x, y, z; } T3;
typedef void (*GenD)(T3 *);

static void g_bits(T3 *t) { t->x = ff_double(rnd()), t->y = ff_double(rnd()), t->z = ff_double(rnd()); }
static void g_moderate(T3 *t) {
    int64_t ex = rrange(1023 - 60, 1023 + 60), ey = rrange(1023 - 60, 1023 + 60);
    t->x = rd_exp(ex), t->y = rd_exp(ey), t->z = rd_exp(ex + ey - 1023 + rrange(-110, 110));
}
static void g_wide(T3 *t) {
    int64_t ex = rrange(0, 2047), ey = rrange(0, 2047);
    t->x = rd_exp(ex), t->y = rd_exp(ey), t->z = rd_exp(rnd() & 7 ? ex + ey - 1023 + rrange(-120, 120) : rrange(0, 2047));
}
// Factors of at most 27 significant bits: the product has 53 or 54, so it is often exactly halfway between doubles.
static void g_ties(T3 *t) {
    int64_t ex = rrange(1023 - 400, 1023 + 400), ey = rrange(1023 - 400, 1023 + 400);
    uint64_t m1 = rnd() | 1, m2 = rnd() | 1;
    t->x = mkd(rnd() & 1, ex, m1 << 25), t->y = mkd(rnd() & 1, ey, m2 << 25);
    double p = t->x * t->y, u = ulpd(p);
    switch (rnd() % 8) {
    case 0: t->z = 0.0; break;
    case 1: t->z = mkd(rnd() & 1, expd(p) - rrange(54, 1100), rnd() & 1 ? 0 : rnd()); break;   // tiny tie-breaker
    case 2: t->z = u * (double)rrange(-8, 8) / 2; break;                                        // ulp steps
    case 3: t->z = -p + u * (double)rrange(-8, 8); break;
    case 4: t->z = mkd(rnd() & 1, expd(p) + rrange(-60, 60), rnd() & 1 ? 0 : rnd()); break;
    case 5: t->z = mkd(rnd() & 1, expd(p) + rrange(1, 60), 0); break;                           // power of two above
    case 6: t->z = mkd(rnd() & 1, expd(p) - rrange(1, 3), rnd() >> rrange(0, 63)); break;
    default: t->z = -mkd((ff_bits(p) >> 63) ^ 0, expd(p), ff_bits(p) ^ (rnd() >> rrange(10, 63))); break;
    }
}
static void g_cancel(T3 *t) {
    g_moderate(t);
    double p = t->x * t->y;
    switch (rnd() % 4) {
    case 0: t->z = -p; break;
    case 1: t->z = ff_double(ff_bits(-p) ^ (rnd() >> rrange(10, 63))); break;
    case 2: t->z = -p * (1 + (double)rrange(-16, 16) * 0x1p-52); break;
    default: t->z = -hw_fma(t->x, t->y, 0x1p-30 * p * (double)rrange(-4, 4)); break;
    }
}
// Results near the smallest normal and in the subnormal range.
static void g_tiny(T3 *t) {
    int64_t e = rrange(-1074 - 60, -1022 + 60), ex = rrange(-1000, 0);   // unbiased product and x exponents
    t->x = rd_exp(ex + 1023), t->y = rd_exp(e - ex + 1023);
    double p = t->x * t->y;
    switch (rnd() % 4) {
    case 0: t->z = rd_exp(rrange(0, 60)); break;
    case 1: t->z = -p + ulpd(p) * (double)rrange(-4, 4); break;
    case 2: t->z = mkd(rnd() & 1, 1, 0); break;   // +-DBL_MIN
    default: t->z = rd_exp(expd(p) + rrange(-3, 3)); break;
    }
}
// Results near the overflow threshold.
static void g_huge(T3 *t) {
    int64_t e = rrange(1000, 1030), ex = rrange(0, 1023);
    t->x = rd_exp(ex + 1023), t->y = rd_exp(e - ex + 1023);
    t->z = rnd() & 1 ? rd_exp(rrange(2040, 2046)) : -t->x * t->y;
}

static const double EDGES_D[] = {
    0.0, -0.0, 0x1p-1074, -0x1p-1074, 0x0.fffffffffffffp-1022, -0x0.fffffffffffffp-1022, 0x1p-1022, -0x1p-1022,
    0x1.0000000000001p-1022, 0x1p-970, 0x1.fffffffffffffp-971, -0x1p-918, 0x1p-460, 1.0, -1.0, 0x1.0000000000001p0,
    -0x1.fffffffffffffp0, 1.5, 3.0, 0x1p-53, 0x1p-54, 0x1.8p-53, 0x1p27, 0x1.0000002p0, 0x1p500, -0x1p510, 0x1p995,
    0x1.fffffffffffffp995, 0x1p996, 0x1p1020, 0x1p1021, 0x1p1022, 0x1.fffffffffffffp1023, -0x1.fffffffffffffp1023,
    INFINITY, -INFINITY, NAN, -NAN, 0.1, -0.3, 1e300, 1e-300, 0x1p-537, 0x1.fffffffffffffp-1,
};
#define NEDGE_D (sizeof EDGES_D / sizeof *EDGES_D)
static size_t edge_d_i;
static void g_edges(T3 *t) {
    size_t i = edge_d_i++ % (NEDGE_D * NEDGE_D * NEDGE_D);
    t->x = EDGES_D[i % NEDGE_D], t->y = EDGES_D[i / NEDGE_D % NEDGE_D], t->z = EDGES_D[i / NEDGE_D / NEDGE_D];
    if (i == 0) t->x = ff_double(0x7ff4000000000000ull);   // one signalling NaN
}

// ---- float inputs
typedef struct { float x, y, z; } F3;
static uint32_t fbits(float x) { uint32_t u; memcpy(&u, &x, 4); return u; }
static float mkf(int sign, int64_t exp, uint32_t mant) {
    if (exp < 0) exp = 0;
    if (exp > 255) exp = 255;
    uint32_t u = (uint32_t)sign << 31 | (uint32_t)exp << 23 | (mant & 0x7fffff);
    float f;
    memcpy(&f, &u, 4);
    return f;
}
static float rf_exp(int64_t e) { return mkf(rnd() & 1, e, (uint32_t)rnd()); }
static void f_bits(F3 *t) {
    uint64_t r = rnd();
    float v[3];
    uint32_t u[3] = {(uint32_t)r, (uint32_t)(r >> 32), (uint32_t)rnd()};
    memcpy(v, u, sizeof v);
    t->x = v[0], t->y = v[1], t->z = v[2];
}
static void f_moderate(F3 *t) {
    int64_t ex = rrange(127 - 60, 127 + 60), ey = rrange(127 - 60, 127 + 60);
    t->x = rf_exp(ex), t->y = rf_exp(ey), t->z = rf_exp(ex + ey - 127 + rrange(-50, 50));
}
static void f_ties(F3 *t) {   // 12- and 13-bit factors: 24- or 25-bit products
    int64_t ex = rrange(127 - 60, 127 + 60), ey = rrange(127 - 60, 127 + 60);
    t->x = mkf(rnd() & 1, ex, (uint32_t)(rnd() | 1) << 11), t->y = mkf(rnd() & 1, ey, (uint32_t)(rnd() | 1) << 12);
    double p = (double)t->x * t->y;
    int pe = (int)(ff_bits(p) >> 52 & 0x7ff) - 1023 + 127;
    switch (rnd() % 5) {
    case 0: t->z = 0; break;
    case 1: t->z = mkf(rnd() & 1, pe - rrange(25, 200), rnd() & 1 ? 0 : (uint32_t)rnd()); break;
    case 2: t->z = mkf(rnd() & 1, pe + rrange(-30, 30), (uint32_t)rnd()); break;
    case 3: t->z = -(float)p; break;
    default: t->z = mkf(rnd() & 1, pe - rrange(0, 2), (uint32_t)rnd() >> rrange(0, 31)); break;
    }
}
static void f_tiny(F3 *t) {
    int64_t e = rrange(-149 - 30, -126 + 30), ex = rrange(-120, 0);
    t->x = rf_exp(ex + 127), t->y = rf_exp(e - ex + 127);
    t->z = rnd() & 1 ? -(t->x * t->y) * (1 + (float)rrange(-3, 3) * 0x1p-23f) : rf_exp(rrange(0, 30));
}
static const float EDGES_F[] = {0.0f, -0.0f, 0x1p-149f, -0x1p-149f, 0x0.fffffep-126f, 0x1p-126f, -0x1p-126f,
                                0x1.000002p-126f, 1.0f, -1.0f, 0x1.000002p0f, 1.5f, 0x1p-24f, 0x1p-25f, 0x1.8p-24f,
                                0x1p64f, 0x1p127f, 0x1.fffffep127f, -0x1.fffffep127f, INFINITY, -INFINITY, NAN,
                                0.1f, 1e-30f, 1e30f, 0x1.fffffep-1f};
#define NEDGE_F (sizeof EDGES_F / sizeof *EDGES_F)
static size_t edge_f_i;
static void f_edges(F3 *t) {
    size_t i = edge_f_i++ % (NEDGE_F * NEDGE_F * NEDGE_F);
    t->x = EDGES_F[i % NEDGE_F], t->y = EDGES_F[i / NEDGE_F % NEDGE_F], t->z = EDGES_F[i / NEDGE_F / NEDGE_F];
}
typedef void (*GenF)(F3 *);

// ---- comparison
static const struct { const char *name; GenD gen; int scale; } GENS_D[] = {
    {"bits", g_bits, 2}, {"moderate", g_moderate, 4}, {"wide", g_wide, 2}, {"ties", g_ties, 4},
    {"cancel", g_cancel, 2}, {"tiny", g_tiny, 1}, {"huge", g_huge, 1}, {"edges", g_edges, 0},
};
static const struct { const char *name; GenF gen; int scale; } GENS_F[] = {
    {"bits", f_bits, 2}, {"moderate", f_moderate, 2}, {"ties", f_ties, 4}, {"tiny", f_tiny, 1}, {"edges", f_edges, 0},
};
static const char *const RC_NAME[] = {"nearest", "down", "up", "zero"};

static int same_d(double a, double b) { return a != a ? b != b : ff_bits(a) == ff_bits(b); }
static int same_f(float a, float b) { return a != a ? b != b : fbits(a) == fbits(b); }

int main(int argc, char **argv) {
    long per = (long)((argc > 1 ? atof(argv[1]) : 1.0) * 1000000);
    const size_t CH = 1 << 16;
    T3 *in = malloc(CH * sizeof *in);
    F3 *fin = malloc(CH * sizeof *fin);
    double *got = malloc(CH * sizeof *got), *got2 = malloc(CH * sizeof *got2), *want = malloc(CH * sizeof *want);
    float *fgot = malloc(CH * sizeof *fgot), *fwant = malloc(CH * sizeof *fwant);
    unsigned csr0 = _mm_getcsr();
    long total = 0, bad = 0, fast = 0, ftotal = 0, fbad = 0, shown = 0;
    long bad_by_gen[8] = {0}, n_by_gen[8] = {0}, fbad_by_gen[8] = {0};

    for (int env = 0; env < 16 && per > 0; ++env) {
        unsigned rc = env & 3, daz = env >> 2 & 1, ftz = env >> 3 & 1;
        unsigned csr = (csr0 & ~0xe040u) | rc << 13 | daz << 6 | ftz << 15;
        long env_bad = 0;
        for (size_t g = 0; g < sizeof GENS_D / sizeof *GENS_D; ++g) {
            long n = GENS_D[g].scale ? per * GENS_D[g].scale : (long)(NEDGE_D * NEDGE_D * NEDGE_D);
            for (long done = 0; done < n; done += CH) {
                size_t m = (size_t)(n - done < (long)CH ? n - done : (long)CH) & ~(size_t)1;
                for (size_t i = 0; i < m; ++i) GENS_D[g].gen(&in[i]);
                _mm_setcsr(csr);
                for (size_t i = 0; i < m; ++i) {
                    got[i] = ff_fma(in[i].x, in[i].y, in[i].z);
                    want[i] = hw_fma(in[i].x, in[i].y, in[i].z);
                    fast += ff_fast_ok(in[i].x, in[i].y, in[i].z, in[i].x * in[i].y);
                }
                for (size_t i = 0; i < m; i += 2) {
                    ff_v2d r = ff_fma2((ff_v2d){in[i].x, in[i + 1].x}, (ff_v2d){in[i].y, in[i + 1].y},
                                       (ff_v2d){in[i].z, in[i + 1].z});
                    got2[i] = r[0], got2[i + 1] = r[1];
                }
                _mm_setcsr(csr0);
                for (size_t i = 0; i < m; ++i) {
                    int ok = same_d(got[i], want[i]) && same_d(got2[i], want[i]);
                    if (!ok) {
                        ++bad_by_gen[g], ++env_bad;
                        if (shown++ < 25)
                            printf("MISMATCH fma %s rc=%s daz=%u ftz=%u: %a * %a + %a = %a (ff_fma %a, ff_fma2 %a)\n",
                                   GENS_D[g].name, RC_NAME[rc], daz, ftz, in[i].x, in[i].y, in[i].z, want[i],
                                   got[i], got2[i]);
                    }
                }
                total += m, n_by_gen[g] += m;
            }
        }
        long fenv_bad = 0;
        for (size_t g = 0; g < sizeof GENS_F / sizeof *GENS_F; ++g) {
            long n = GENS_F[g].scale ? per * GENS_F[g].scale : (long)(NEDGE_F * NEDGE_F * NEDGE_F);
            for (long done = 0; done < n; done += CH) {
                size_t m = (size_t)(n - done < (long)CH ? n - done : (long)CH);
                for (size_t i = 0; i < m; ++i) GENS_F[g].gen(&fin[i]);
                _mm_setcsr(csr);
                for (size_t i = 0; i < m; ++i) {
                    fgot[i] = ff_fmaf(fin[i].x, fin[i].y, fin[i].z);
                    fwant[i] = hw_fmaf(fin[i].x, fin[i].y, fin[i].z);
                }
                _mm_setcsr(csr0);
                for (size_t i = 0; i < m; ++i)
                    if (!same_f(fgot[i], fwant[i])) {
                        ++fbad_by_gen[g], ++fenv_bad;
                        if (shown++ < 25)
                            printf("MISMATCH fmaf %s rc=%s daz=%u ftz=%u: %a * %a + %a = %a (ff_fmaf %a)\n",
                                   GENS_F[g].name, RC_NAME[rc], daz, ftz, fin[i].x, fin[i].y, fin[i].z, fwant[i],
                                   fgot[i]);
                    }
                ftotal += m;
            }
        }
        printf("mode %-7s daz=%u ftz=%u: fma mismatches %ld, fmaf mismatches %ld\n", RC_NAME[rc], daz, ftz, env_bad,
               fenv_bad);
        bad += env_bad, fbad += fenv_bad;
    }
    if (per > 0) {
        printf("fma: %ld inputs x 2 (ff_fma, ff_fma2 lanes), %ld mismatches; fast path taken %.1f%%; by generator:",
               total, bad, 100.0 * fast / total);
        for (size_t g = 0; g < sizeof GENS_D / sizeof *GENS_D; ++g)
            printf(" %s %ld/%ld", GENS_D[g].name, bad_by_gen[g], n_by_gen[g]);
        printf("\nfmaf: %ld inputs, %ld mismatches; by generator:", ftotal, fbad);
        for (size_t g = 0; g < sizeof GENS_F / sizeof *GENS_F; ++g) printf(" %s %ld", GENS_F[g].name, fbad_by_gen[g]);
        printf("\n");
    }

    // ---- speed, fast-path operands (moderate), all in L1
    enum { NB = 1024, REPS = 40000 };
    static T3 b[NB];
    static double out[NB];
    for (int i = 0; i < NB; ++i) g_moderate(&b[i]);
    struct { const char *name; double (*fn)(double, double, double); } cand[] = {
        {"ff_fma (this file)", ff_fma},
        {"slow path alone (TotK fma.c = musl integer)", ff_fma_slow_impl},
        {"libm fma (glibc, as resolved)", fma},
        {"OpenOrbis libc fma (musl, eboot)", oo_fma},
        {"FMA instruction (vfmadd, reference)", hw_fma},
    };
    printf("speed (ns per fma, %d x %d calls; throughput = independent calls, latency = z chained):\n", NB, REPS);
    for (size_t k = 0; k < sizeof cand / sizeof *cand; ++k) {
        if (!cand[k].fn) continue;
        double (*volatile vf)(double, double, double) = cand[k].fn;
        double (*f)(double, double, double) = vf;
        struct timespec t0, t1, t2;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (int r = 0; r < REPS; ++r)
            for (int i = 0; i < NB; ++i) out[i] = f(b[i].x, b[i].y, b[i].z);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double acc = 0;
        for (int r = 0; r < REPS / 4; ++r)
            for (int i = 0; i < NB; ++i) acc = f(b[i].x, b[i].y, acc * 0x1p-20 + b[i].z);
        clock_gettime(CLOCK_MONOTONIC, &t2);
        double tp = ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / ((double)NB * REPS);
        double lat = ((t2.tv_sec - t1.tv_sec) * 1e9 + (t2.tv_nsec - t1.tv_nsec)) / ((double)NB * (REPS / 4));
        printf("  %-46s throughput %6.2f ns  latency %6.2f ns  (%g)\n", cand[k].name, tp, lat, acc + out[NB - 1]);
    }
    {
        ff_v2d (*volatile vf)(ff_v2d, ff_v2d, ff_v2d) = ff_fma2;
        ff_v2d (*f)(ff_v2d, ff_v2d, ff_v2d) = vf;
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (int r = 0; r < REPS; ++r)
            for (int i = 0; i < NB; i += 2) {
                ff_v2d v = f((ff_v2d){b[i].x, b[i + 1].x}, (ff_v2d){b[i].y, b[i + 1].y}, (ff_v2d){b[i].z, b[i + 1].z});
                out[i] = v[0], out[i + 1] = v[1];
            }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double tp = ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / ((double)NB * REPS);
        printf("  %-46s throughput %6.2f ns per lane (%g)\n", "ff_fma2 (two lanes per call)", tp, out[NB - 1]);
    }
    return bad || fbad;
}
