// The lifted game as a library, for runtimes built with FF_FULL_LIBRARY (the PS4 eboot, port/live/ps4/build.sh, and
// its Linux check, port/live/ps4/check_full_linux.sh). The Linux live runtime links the lifted objects instead, and
// boot.c's rt_linked_modules hands their tables to rt_dispatch_init; here rt_linked_modules loads game_full.so
// (tools/full_build.sh, port/live/full/README.md) with port/live/elf_loader.c into direct memory at a fixed address
// within 4 GiB of the runtime's code (the dispatch table holds 32-bit offsets from one anchor, dispatch.c), binds its
// six imports to the runtime and checks its module layout against the one this runtime was built for (layout.h).
//
// The library is looked for at $FF_GAME_LIB, then /app0/game_full.so, /data/FFRL/game_full.so.ffz and
// /data/FFRL/game_full.so (PS4), or build/full/host/game_full.so (Linux). An FFZ1 file (port/live/rt/ffz.h,
// tools/ffz_pack.py) is the library compressed: about a third of the bytes to read, decoded on several threads.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "elf_loader.h"
#include "ffz.h"
#include "layout.h"
#include "rt.h"

#define LIB_WINDOW (512ull << 20)   // reserved for the library (game_full.so release: 406 MiB)

extern volatile int g_fnprof;                                 // svc.c (only a "profile" library imports these)
void fnprof_hit(uint64_t addr, uint64_t lr, uint64_t x0);

static struct FfModule g_lib;
static RtModule g_mods[16];
static int g_nmods = -1;
static uint64_t g_functions;

// Where the library goes: the first 1 GiB boundary above the runtime's code (0x40000000 for an eboot at 0x400000,
// just above the low stacks the probe reserved at 0x20000000 + 288 MiB). Both ends of the dispatch anchor's range
// then lie within 1.5 GiB of each other.
uint64_t ffrl_library_base(void) { return (((uint64_t)(uintptr_t)rt_boot >> 30) + 1) << 30; }
uint64_t ffrl_library_window(void) { return LIB_WINDOW; }

static void *resolve(const char *name, void *ctx) {
    (void)ctx;
    static const struct { const char *name; void *addr; } imports[] = {
        {"rt_dispatch", (void *)rt_dispatch}, {"rt_svc", (void *)rt_svc},         {"rt_udf", (void *)rt_udf},
        {"rt_brk", (void *)rt_brk},           {"rt_ticks", (void *)rt_ticks},     {"rt_fpcr_rmode", (void *)rt_fpcr_rmode},
        {"g_fnprof", (void *)&g_fnprof},      {"fnprof_hit", (void *)fnprof_hit},
    };
    for (unsigned i = 0; i < sizeof imports / sizeof *imports; i++)
        if (!strcmp(imports[i].name, name)) return imports[i].addr;
    rt_log("full: game_full.so imports %s, which this runtime does not provide", name);
    return NULL;
}

static const char *find_library(void) {
    const char *env = plat_getenv("FF_GAME_LIB");
    if (env && *env) return env;
#ifdef FF_PS4
    static const char *paths[] = {"/app0/game_full.so", "/data/FFRL/game_full.so.ffz", "/data/FFRL/game_full.so"};
#else
    static const char *paths[] = {"build/full/host/game_full.so"};
#endif
    for (unsigned i = 0; i < sizeof paths / sizeof *paths; i++)
        if (plat_exists(paths[i]) == 1) return paths[i];
    rt_fatal("full: no game_full.so (set FF_GAME_LIB, or upload it: build/live-ps4/upload/manifest.txt)");
}

// The library's bytes, from the file as is or from its FFZ1 copy; counts what the disk delivered.
typedef struct { PlatFile *f; FfzFile *z; FfzStats st; uint64_t done_ns; } Source;

static int read_source(void *ctx, void *dst, size_t n, uint64_t off) {
    Source *s = ctx;
    uint64_t t0 = plat_now_ns();
    int ok;
    if (s->z) ok = ffz_read(s->z, dst, n, off, 0, &s->st);
    else {
        ok = plat_pread(s->f, dst, n, off) == (int64_t)n;
        s->st.read_ns += plat_now_ns() - t0, s->st.file_bytes += n, s->st.raw_bytes += n;
    }
    s->done_ns = plat_now_ns();
    return ok;
}

static void load(void) {
    const char *path = find_library();
    uint64_t at = ffrl_library_base(), t0 = plat_now_ns();
    char err[256] = "";
    Source src = {0};
    const char *why = "";
    src.z = ffz_open(path, &why);
    if (!src.z && !(src.f = plat_open(path, 0))) rt_fatal("full: cannot open %s", path);
    if (src.z) {
        const uint8_t *h = ffz_sha256(src.z);
        rt_log("full: loading %s at %#llx (FFZ1: %.1f MiB raw, sha256 %02x%02x%02x%02x%02x%02x%02x%02x...)", path,
               (unsigned long long)at, ffz_size(src.z) / 1048576.0, h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7]);
    } else {
        rt_log("full: loading %s at %#llx", path, (unsigned long long)at);
    }
    int rc = ff_load_module_from(read_source, &src, (uintptr_t)at, resolve, NULL, &g_lib, err, sizeof err);
    ffz_close(src.z);
    plat_close(src.f);
    if (rc) rt_fatal("full: loading %s failed: step %d (%s)", path, rc, err);
    uint64_t t1 = plat_now_ns();
    double rd = src.st.read_ns / 1e9;
    rt_log("full: read %.1f MiB from the disk in %.2f s (%.0f MiB/s) for %.1f MiB of image%s; decoding %.2f s of "
           "thread time on %u threads, %.2f s waited for it; %zu relocations and mprotect %.2f s",
           src.st.file_bytes / 1048576.0, rd, rd > 0 ? src.st.file_bytes / 1048576.0 / rd : 0.0,
           src.st.raw_bytes / 1048576.0, src.z ? "" : " (not compressed)", src.st.decode_ns / 1e9,
           src.st.threads ? src.st.threads : 1, src.st.wait_ns / 1e9, g_lib.relocations,
           (t1 - src.done_ns) / 1e9);
    if (g_lib.span > LIB_WINDOW) rt_fatal("full: %s spans %#zx bytes, more than the %#llx reserved", path, g_lib.span,
                                          (unsigned long long)LIB_WINDOW);
    const uint32_t *abi = ff_module_symbol(&g_lib, "ff_full_abi");
    int (*modules)(RtModule *, int) = (int (*)(RtModule *, int))ff_module_symbol(&g_lib, "ff_full_modules");
    if (!abi || *abi != 1 || !modules) rt_fatal("full: %s is not an ABI 1 game library", path);
    int n = modules(g_mods, 16);
    // The library must be the lift of the layout this runtime was built for: same modules, bases and sizes.
    static const struct { const char *name; uint64_t base, size; } want[] = {
#define X(lower, upper) {#lower, MOD_##upper##_BASE, MOD_##upper##_SIZE},
        MOD_LIST(X)
#undef X
    };
    if (n != (int)(sizeof want / sizeof *want)) rt_fatal("full: %s has %d modules, this runtime's layout %d", path, n,
                                                       (int)(sizeof want / sizeof *want));
    for (int i = 0; i < n; i++) {
        if (strcmp(g_mods[i].name, want[i].name) || g_mods[i].base != want[i].base || g_mods[i].size != want[i].size)
            rt_fatal("full: module %d of %s is %s at %#llx+%#llx; this runtime's layout.h has %s at %#llx+%#llx", i, path,
                     g_mods[i].name, (unsigned long long)g_mods[i].base, (unsigned long long)g_mods[i].size,
                     want[i].name, (unsigned long long)want[i].base, (unsigned long long)want[i].size);
        g_functions += g_mods[i].count;
    }
    g_nmods = n;
    rt_log("full: %s loaded at %p in %.1f s: span %.1f MiB, %.1f MiB code, %zu relocations (%zu imports), "
           "%d modules, %llu functions", path, (void *)g_lib.base, (plat_now_ns() - t0) / 1e9, g_lib.span / 1048576.0,
           g_lib.exec_bytes / 1048576.0, g_lib.relocations, g_lib.imports, n, (unsigned long long)g_functions);
}

// boot.c's definition is compiled out under FF_FULL_LIBRARY; hostfn_seal calls this once, before any guest code runs.
int rt_linked_modules(RtModule *out, int max) {
    if (g_nmods < 0) load();
    int n = g_nmods < max ? g_nmods : max;
    memcpy(out, g_mods, (size_t)n * sizeof *out);
    return n;
}

// An exported symbol of the loaded library, or NULL (port/live/rt/hle_ctl.c reads the HLE site table this way).
void *ffrl_library_symbol(const char *name) {
    if (g_nmods < 0) return NULL;
    return (void *)ff_module_symbol(&g_lib, name);
}

// For the crash report: a host pc inside the library, as an offset (symbolize with
// `llvm-symbolizer --obj=build/full/ps4/game_full.so <offset>`) and the guest function whose lift holds it.
int ffrl_describe_host_pc(uint64_t pc, char *buf, int n) {
    uint64_t base = (uint64_t)(uintptr_t)g_lib.base;
    if (!base || pc - base >= g_lib.span) return 0;
    uint64_t best = 0, guest = 0;
    for (int i = 0; i < (g_nmods > 0 ? g_nmods : 0); i++)
        for (uint64_t k = 0; k < g_mods[i].count; k++) {
            uint64_t f = (uint64_t)(uintptr_t)g_mods[i].fns[k];
            if (f <= pc && f > best) best = f, guest = g_mods[i].addrs[k];
        }
    char d[160] = "";
    if (guest) ldr_describe(guest, d, sizeof d);
    snprintf(buf, n, "game_full.so+%#llx, in the lift of guest %s", (unsigned long long)(pc - base), guest ? d : "?");
    return 1;
}
