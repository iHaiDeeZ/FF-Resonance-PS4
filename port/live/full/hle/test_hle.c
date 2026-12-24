// Differential test and micro-benchmark of the native routines (hle_native.c) against the game's own lifted routines,
// as compiled into the library (tools/hle/check_hle.sh links this with every object of build/full/host/obj).
//
// The module images are mapped at their layout bases (the PLT stubs and thunks among the sites read their GOT words
// from them), every site byte is cleared so FN_ENTER runs the lifts, and for each native site of the library's table
// (ff_hle_sites) the test runs random cases twice on the same starting bytes: the lifted function through a Cpu, then
// ff_hle_<kind>. It compares x0 and every byte of the test area. The area is followed by an inaccessible page and the
// strings end close to it, so a native read past what the guest reads faults. Then it times both on typical sizes.
//
//   test_hle <images dir> [cases per site] [seed]
// It also builds for Windows (clang --target=x86_64-w64-windows-gnu, tools/hle/check_hle_win.sh), where it needs only
// the units that hold the sites.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "cpu.h"
#include "hle_abi.h"
#include "hle_kinds.h"
#include "layout.h"

// ---- what the lifted code imports from the runtime
volatile int g_fnprof;
void fnprof_hit(uint64_t addr, uint64_t lr, uint64_t x0) { (void)addr, (void)lr, (void)x0; }
#ifdef FF_HLE_TEST_TABLE
// only some units are linked (check_hle_win.sh): their functions, sorted, in one table
extern const uint64_t ff_test_fn_addrs[];
extern const GuestFn ff_test_fn_ptrs[];
extern const uint64_t ff_test_fn_count;
static GuestFn lookup(uint64_t pc) {
    uint64_t lo = 0, hi = ff_test_fn_count;
    while (lo < hi) {
        uint64_t mid = (lo + hi) / 2;
        if (ff_test_fn_addrs[mid] < pc) lo = mid + 1; else hi = mid;
    }
    return lo < ff_test_fn_count && ff_test_fn_addrs[lo] == pc ? ff_test_fn_ptrs[lo] : NULL;
}
// a function of a unit not linked: the test must not reach it
void ff_test_missing(uint64_t addr) {
    fprintf(stderr, "reached %#llx, whose unit is not linked\n", (unsigned long long)addr);
    abort();
}
#else
#define X(lower, upper) extern const uint64_t lower##_fn_addrs[]; extern const GuestFn lower##_fn_ptrs[]; \
    extern const uint64_t lower##_fn_count;
MOD_LIST(X)
#undef X

static GuestFn lookup(uint64_t pc) {
#define X(lower, upper)                                                                                  \
    if (pc >= MOD_##upper##_BASE && pc < MOD_##upper##_BASE + MOD_##upper##_SIZE) {                       \
        uint64_t lo = 0, hi = lower##_fn_count;                                                          \
        while (lo < hi) {                                                                                \
            uint64_t mid = (lo + hi) / 2;                                                                \
            if (lower##_fn_addrs[mid] < pc) lo = mid + 1; else hi = mid;                                 \
        }                                                                                                \
        if (lo < lower##_fn_count && lower##_fn_addrs[lo] == pc) return lower##_fn_ptrs[lo];             \
    }
    MOD_LIST(X)
#undef X
    return NULL;
}
#endif
void rt_dispatch(Cpu *c) {
    GuestFn f = lookup(c->pc);
    if (!f) { fprintf(stderr, "rt_dispatch: no function at %#llx\n", (unsigned long long)c->pc); abort(); }
    __attribute__((musttail)) return f(c);
}
void rt_svc(Cpu *c, uint32_t imm, uint64_t pc) { (void)c; fprintf(stderr, "svc %#x at %#llx\n", imm, (unsigned long long)pc); abort(); }
void rt_brk(Cpu *c, uint32_t imm, uint64_t pc) { (void)c; fprintf(stderr, "brk %#x at %#llx\n", imm, (unsigned long long)pc); abort(); }
void rt_udf(Cpu *c, uint64_t pc) { (void)c; fprintf(stderr, "udf at %#llx\n", (unsigned long long)pc); abort(); }
void rt_spin_gate(Cpu *c, uint64_t head) { (void)c, (void)head; }
uint64_t rt_ticks(void) { return 0; }
void rt_fpcr_rmode(uint64_t fpcr, uint64_t lr) { (void)fpcr, (void)lr; }

// ---- the library's sites
extern const FfHleSite ff_hle_sites[];
extern const uint32_t ff_hle_site_count;
extern volatile uint8_t ff_hle_site_on[];
#define DECL(k) void ff_hle_##k(Cpu *c);
FF_HLE_KINDS(DECL)
#undef DECL
enum {
#define K(k) K_##k,
    FF_HLE_KINDS(K)
#undef K
    K_COUNT
};
static const char *kind_name[] = {
#define N(k) #k,
    FF_HLE_KINDS(N)
#undef N
};
static GuestFn native_of[] = {
#define F(k) ff_hle_##k,
    FF_HLE_KINDS(F)
#undef F
};

// ---- host memory: fixed-address images, the test area between two inaccessible pages, a clock
#ifdef _WIN32
static void *map_at(uint64_t addr, size_t size) {
    return VirtualAlloc((void *)(uintptr_t)addr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}
static void no_access(void *p, size_t size) { DWORD old; VirtualProtect(p, size, PAGE_NOACCESS, &old); }
static double now(void) {
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f), QueryPerformanceCounter(&t);
    return (double)t.QuadPart / (double)f.QuadPart;
}
#else
static void *map_at(uint64_t addr, size_t size) {
    void *p = mmap((void *)(uintptr_t)addr, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | (addr ? MAP_FIXED_NOREPLACE : 0), -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void no_access(void *p, size_t size) { mprotect(p, size, PROT_NONE); }
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}
#endif

static void map_image(const char *dir, const char *name, uint64_t base, uint64_t size) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
    void *p = map_at(base, size);
    if (p != (void *)(uintptr_t)base) { fprintf(stderr, "cannot map %s at %#llx\n", name, (unsigned long long)base); exit(2); }
    size_t n = fread(p, 1, size, f);
    if (!n) { perror("read image"); exit(2); }
    fclose(f);
}

// ---- random cases
static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return rng;
}
static size_t rsize(size_t max) {   // mostly small, sometimes large
    switch (rnd() % 8) {
    case 0: return rnd() % 17;
    case 1: case 2: return rnd() % 80;
    case 3: case 4: return rnd() % 300;
    case 5: return rnd() % 2048;
    default: return rnd() % (max + 1);
    }
}

#define AREA (256u << 10)
static uint8_t *area, *ref_area, *nat_area;   // area: in use; the others: copies to compare
static uint8_t *stack_top;

// Fills the area: random bytes over a small alphabet (so strings repeat and compare equal for a while), with zero
// bytes sprinkled at a rate that gives strings of a few to a few hundred bytes.
static void fill(int zero_rate) {
    for (size_t i = 0; i < AREA; i++) {
        uint8_t v = (uint8_t)(rnd() % 4 == 0 ? rnd() : 'a' + rnd() % 3);
        if (zero_rate && rnd() % (unsigned)zero_rate == 0) v = 0;
        area[i] = v;
    }
}

static uint64_t run(GuestFn f, const uint64_t *args, int nargs) {
    Cpu c;
    memset(&c, 0, sizeof c);
    rt_fpcr_threshold(&c);
    for (int i = 0; i < nargs; i++) c.x[i] = args[i];
    c.sp = (uint64_t)(uintptr_t)stack_top;
    c.x[30] = 0xdead0000ull;
    f(&c);
    return c.x[0];
}

// Site bytes for a run: 0 all off (every lift as lifted); 1 as the runtime sets them (port/live/rt/hle_ctl.c): native
// sites on, PLT sites on where the dispatch table sends the target to the lift the site calls.
static int g_mode;
static uint8_t *g_mode_bytes;
static void set_sites(int mode) {
    static int cur = -1;
    if (mode == cur) return;
    cur = mode;
    if (!g_mode_bytes) {
        g_mode_bytes = calloc(ff_hle_site_count ? ff_hle_site_count : 1, 1);
        for (uint32_t i = 0; i < ff_hle_site_count; i++) {
            const FfHleSite *s = &ff_hle_sites[i];
            g_mode_bytes[i] = s->type == FF_HLE_NATIVE || (const void *)lookup(s->target) == s->lifted;
        }
    }
    for (uint32_t i = 0; i < ff_hle_site_count; i++) ff_hle_site_on[i] = mode ? g_mode_bytes[i] : 0;
}

// One case of kind k on the area's current bytes: the lift at site address a vs the native routine.
static int check(int k, uint64_t a, GuestFn lifted) {
    uint64_t args[3] = {0};
    uint64_t base = (uint64_t)(uintptr_t)area;
    int nargs = 3;
    size_t n;
    switch (k) {
    case K_memmove:
        n = rsize(AREA / 2);
        args[0] = base + rnd() % (AREA - n + 1);
        args[1] = rnd() % 3 ? base + rnd() % (AREA - n + 1)                      // anywhere (overlapping or not)
                            : args[0] + (rnd() % 129) - 64;                       // close by: heavy overlap
        if (args[1] < base || args[1] + n > base + AREA) args[1] = base;
        args[2] = n;
        break;
    case K_memset:
        n = rsize(AREA / 2);
        args[0] = base + rnd() % (AREA - n + 1), args[1] = rnd(), args[2] = n;
        break;
    case K_memcmp:
    case K_strncmp:
        n = rsize(4096);
        args[0] = base + AREA - n - rnd() % 64, args[1] = base + rnd() % (AREA - n + 1);
        if (args[0] < base) args[0] = base;
        if (rnd() % 2) {   // equal prefix of random length, then maybe a difference
            size_t same = rnd() % (n + 1);
            memmove((void *)(uintptr_t)args[1], (void *)(uintptr_t)args[0], same);
        }
        args[2] = k == K_strncmp && rnd() % 8 == 0 ? (uint64_t)-1 >> (rnd() % 2) : n;
        // strncmp's arguments are strings: they start inside the area and end at its last byte at the latest
        // (n = 0 above may put one at the end, where a large n would read the guard page)
        if (k == K_strncmp && args[0] > base + AREA - 1) args[0] = base + AREA - 1;
        if (k == K_strncmp && args[1] > base + AREA - 1) args[1] = base + AREA - 1;
        if (k == K_strncmp) area[AREA - 1] = 0;
        break;
    case K_strcmp:
        args[0] = base + AREA - 1 - rnd() % 600, args[1] = base + rnd() % (AREA - 600);
        if (rnd() % 2) memmove((void *)(uintptr_t)args[1], (void *)(uintptr_t)args[0], rnd() % (base + AREA - args[0]));
        area[AREA - 1] = 0;
        nargs = 2;
        break;
    case K_strlen:
    case K_wcslen:
        args[0] = base + AREA - 8 - rnd() % 700;   // wcslen: 4-byte units in any phase meet the 8 zero bytes
        if (k == K_wcslen && rnd() % 4) args[0] &= ~3ull;
        area[AREA - 1] = 0;
        if (k == K_wcslen) memset(area + AREA - 8, 0, 8);
        nargs = 1;
        break;
    case K_memchr:
        n = rsize(2048);
        args[0] = base + AREA - n - rnd() % 32, args[1] = rnd() % 2 ? 'a' + rnd() % 3 : rnd(), args[2] = n;
        if (args[0] < base) args[0] = base;
        break;
    case K_strchr:
    case K_strchrnul:
        args[0] = base + AREA - 1 - rnd() % 700, args[1] = rnd() % 4 ? 'a' + rnd() % 4 : rnd() % 3 ? rnd() : 0;
        area[AREA - 1] = 0;
        nargs = 2;
        break;
    default:
        return 0;
    }
    memcpy(ref_area, area, AREA);
    set_sites(0);   // the reference: every lift runs as lifted
    uint64_t r_lift = run(lifted, args, nargs);
    memcpy(nat_area, area, AREA);
    memcpy(area, ref_area, AREA);
    // the candidate: the native routine itself, or (g_mode 1) the guest function with every site on, so its
    // FN_ENTER, a thunk's PLT stub or the stub's target leaves for the native routine as in the game
    set_sites(g_mode);
    uint64_t r_nat = run(g_mode ? lifted : native_of[k], args, nargs);
    set_sites(0);
    int bad = r_lift != r_nat || memcmp(area, nat_area, AREA);
    if (bad) {
        size_t first = 0;
        while (first < AREA && area[first] == nat_area[first]) first++;
        fprintf(stderr, "MISMATCH %s at %#llx: args %#llx %#llx %#llx: x0 lift %#llx native %#llx; first differing byte "
                "%s %zu\n", kind_name[k], (unsigned long long)a, (unsigned long long)(args[0] - base),
                (unsigned long long)args[1], (unsigned long long)args[2], (unsigned long long)r_lift,
                (unsigned long long)r_nat, first < AREA ? "at" : "none", first);
    }
    memcpy(area, ref_area, AREA);   // the next case starts from these bytes
    return bad;
}

// ns per call of f with fixed arguments
static double bench(GuestFn f, const uint64_t *args, int nargs, int iters) {
    Cpu c;
    memset(&c, 0, sizeof c);
    rt_fpcr_threshold(&c);
    double best = 1e30;
    for (int rep = 0; rep < 5; rep++) {
        double t0 = now();
        for (int i = 0; i < iters; i++) {
            for (int r = 0; r < nargs; r++) c.x[r] = args[r];
            c.sp = (uint64_t)(uintptr_t)stack_top;
            f(&c);
            __asm__ volatile("" ::: "memory");
        }
        double t = (now() - t0) / iters * 1e9;
        if (t < best) best = t;
    }
    return best;
}

// ---- the per-site dispatch of the prelude (hle_abi.h FfDispatchView), over a flat table like the runtime's
uint32_t ff_full_set_dispatch(const FfDispatchView *view);
static FfDispatchView g_view;
static void build_view(void) {
    uint64_t lo = UINT64_MAX, hi = 0;
    uintptr_t fmin = UINTPTR_MAX;
#ifdef FF_HLE_TEST_TABLE
#define EACH(body) for (uint64_t k = 0; k < ff_test_fn_count; k++) { uint64_t a = ff_test_fn_addrs[k]; \
                                                                     uintptr_t f = (uintptr_t)ff_test_fn_ptrs[k]; body }
#else
#define EACH(body)                                                                                        \
    for (int m = 0; m < 3; m++) {                                                                         \
        const uint64_t *as = m == 0 ? main_fn_addrs : m == 1 ? subsdk0_fn_addrs : sdk_fn_addrs;          \
        const GuestFn *fs = m == 0 ? main_fn_ptrs : m == 1 ? subsdk0_fn_ptrs : sdk_fn_ptrs;              \
        uint64_t cnt = m == 0 ? main_fn_count : m == 1 ? subsdk0_fn_count : sdk_fn_count;                \
        for (uint64_t k = 0; k < cnt; k++) { uint64_t a = as[k]; uintptr_t f = (uintptr_t)fs[k]; body }   \
    }
#endif
    EACH(if (a < lo) lo = a; if (a > hi) hi = a; if (f < fmin) fmin = f;)
    uint64_t slots = (hi - lo) / 4 + 1;
    uint32_t *slot = map_at(0, slots * 4);
    uintptr_t anchor = fmin - 16;
    EACH(if (f - anchor > UINT32_MAX) { fprintf(stderr, "code spread over 4 GiB\n"); exit(2); }
         slot[(a - lo) / 4] = (uint32_t)(f - anchor);)
#undef EACH
    g_view = (FfDispatchView){slot, anchor, lo, slots};
}

static int differential(int cases) {
    int fails = 0, tested = 0;
    for (uint32_t i = 0; i < ff_hle_site_count; i++) {
        const FfHleSite *s = &ff_hle_sites[i];
        if (s->type != FF_HLE_NATIVE) continue;
        GuestFn lifted = lookup(s->addr);
        if (!lifted) { fprintf(stderr, "site %#llx: no lifted function\n", (unsigned long long)s->addr); fails++; continue; }
        int k = s->kind, bad = 0;
        for (int t = 0; t < cases; t++) {
            if (t % 64 == 0) fill(k == K_memmove || k == K_memset ? 0 : (int)(16 + rnd() % 400));
            bad += check(k, s->addr, lifted);
            if (bad > 5) break;
        }
        if (bad) printf("%-10s %#llx: %d cases, FAIL\n", kind_name[k], (unsigned long long)s->addr, cases);
        fails += bad != 0;
        tested++;
    }
    printf("%s: %d native sites, %d cases each, %d failing\n", fails ? "FAIL" : "PASS", tested, cases, fails);
    return fails;
}

// ns per call, per kind and size: the guest functions of the kind's sites as lifted (fastest: the routine itself;
// slowest: a thunk or PLT stub on the way to it, with its dispatch), the same with the sites on (what the game runs
// with HLE), and the native routine called directly.
static void timing(const char *mode) {
    static const size_t sizes[] = {8, 24, 64, 200, 1024, 16384};
    enum { NZ = sizeof sizes / sizeof *sizes };
    printf("\n%s\n%-10s %6s %9s %9s %9s %9s %9s %8s\n", mode, "kind", "bytes", "lift", "lift/thk", "hle",
           "hle/thk", "native", "speedup");
    for (int k = 0; k < K_COUNT; k++) {
        double lo[2][NZ], hi[2][NZ], nat[NZ];
        int sites = 0;
        for (int on = 0; on < 2; on++)
            for (unsigned z = 0; z < NZ; z++) lo[on][z] = 1e30, hi[on][z] = 0;
        for (uint32_t i = 0; i < ff_hle_site_count; i++) {
            const FfHleSite *s = &ff_hle_sites[i];
            if (s->type != FF_HLE_NATIVE || s->kind != k) continue;
            GuestFn lifted = lookup(s->addr);
            sites++;
            for (unsigned z = 0; z < NZ; z++) {
                size_t n = sizes[z];
                uint64_t base = (uint64_t)(uintptr_t)area, args[3] = {base + 4096 + 3, base + 65536 + 11, n};
                memset(area, 'a', AREA);
                if (k == K_strlen || k == K_strchr || k == K_strchrnul) area[4096 + 3 + n] = 0, args[1] = 'z';
                if (k == K_strcmp) area[4096 + 3 + n] = area[65536 + 11 + n] = 0;
                if (k == K_wcslen) args[0] = base + 4096, memset(area + 4096 + 4 * n, 0, 4);
                if (k == K_memchr) args[1] = 'z';
                int it = n > 4096 ? 4000 : 40000;
                for (int on = 0; on < 2; on++) {
                    set_sites(on);
                    double t = bench(lifted, args, 3, it);
                    if (t < lo[on][z]) lo[on][z] = t;
                    if (t > hi[on][z]) hi[on][z] = t;
                }
                set_sites(0);
                if (sites == 1) nat[z] = bench(native_of[k], args, 3, it);
            }
        }
        if (!sites) continue;
        for (unsigned z = 0; z < NZ; z++)
            printf("%-10s %6zu %9.1f %9.1f %9.1f %9.1f %9.1f %7.1fx\n", kind_name[k], sizes[z], lo[0][z], hi[0][z],
                   lo[1][z], hi[1][z], nat[z], hi[0][z] / hi[1][z]);
    }
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s <images dir> [cases per site] [seed]\n", argv[0]); return 2; }
    int cases = argc > 2 ? atoi(argv[2]) : 20000;
    if (argc > 3) rng ^= strtoull(argv[3], 0, 0) * 0x2545F4914F6CDD1Dull;
#define X(lower, upper) map_image(argv[1], #lower, MOD_##upper##_BASE, MOD_##upper##_SIZE);
    MOD_LIST(X)
#undef X
    // the area ends at an inaccessible page; the copies live elsewhere
    uint8_t *m = map_at(0, AREA + 2 * 4096);
    no_access(m, 4096);
    no_access(m + 4096 + AREA, 4096);
    area = m + 4096;
    ref_area = malloc(AREA), nat_area = malloc(AREA);
    uint8_t *stk = map_at(0, 1 << 20);
    stack_top = stk + (1 << 20) - 256;
    for (uint32_t i = 0; i < ff_hle_site_count; i++) ff_hle_site_on[i] = 0;   // FN_ENTER runs every lift
    build_view();

    // both ways an indirect branch of the lift can go: rt_dispatch, and the per-site lookup
    // lift vs native routine, with both ways an indirect branch of the lift can go (rt_dispatch, per-site lookup);
    // then lift vs the same guest function with the sites on (the prelude's FN_ENTER paths), per-site lookup on
    ff_full_set_dispatch(NULL);
    printf("native routine,   indirect branches through rt_dispatch: ");
    int fails = differential(cases);
    ff_full_set_dispatch(&g_view);
    printf("native routine,   indirect branches looked up per site:  ");
    fails += differential(cases);
    g_mode = 1;
    printf("sites on (FN_ENTER), per-site lookup:                     ");
    fails += differential(cases / 4 + 1);
    g_mode = 0;
    int quick = getenv("FF_HLE_TEST_QUICK") != NULL;
    set_sites(0);
    if (!quick) {
        ff_full_set_dispatch(NULL);
        timing("lift through rt_dispatch (ns per call)");
        ff_full_set_dispatch(&g_view);
        timing("lift with per-site dispatch (ns per call)");
    }
    return fails != 0;
}
