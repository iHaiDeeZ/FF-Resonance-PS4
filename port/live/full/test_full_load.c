// Linux check that game_full.so (tools/full_build.sh) loads through port/live/elf_loader.c, with the PS4 direct-memory
// calls backed by port/live/host_direct_shim.c (W^X and 16 KiB mprotect alignment enforced as on the console).
// Imports resolve to trap stubs: no guest code runs. The check counts relocations and imports, times the load, looks
// up each module's dispatch table by name and checks it against ff_full_modules and the expected function counts.
//
// usage: test_full_load game_full.so [main_count subsdk0_count sdk_count]
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "elf_loader.h"
#include "host_direct_shim.c"

typedef struct Cpu Cpu;
typedef void (*GuestFn)(Cpu *);
typedef struct RtModule {   // references/totk/runtime/dispatch.h
    const char *name;
    uint64_t base, size;
    const uint64_t *addrs;
    const GuestFn *fns;
    uint64_t count;
} RtModule;

#define MAX_IMPORTS 256
static const char *import_names[MAX_IMPORTS];
static int import_count;
static volatile int data_import;   // what data imports (g_fnprof) point at: zero, so the profiling hook stays off

static void trap(void) {
    fprintf(stderr, "FAIL: game_full.so called an import; this check runs no guest code\n");
    abort();
}

static void *resolve(const char *name, void *context) {
    (void)context;
    int known = 0;
    for (int i = 0; i < import_count; ++i) known |= !strcmp(import_names[i], name);
    if (!known && import_count < MAX_IMPORTS) import_names[import_count++] = strdup(name);
    if (!strcmp(name, "g_fnprof")) return (void *)&data_import;
    return (void *)trap;
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

int main(int argc, char **argv) {
    if (argc != 2 && argc != 5) { fprintf(stderr, "usage: %s game_full.so [main subsdk0 sdk]\n", argv[0]); return 2; }
    // Read the file once first: the time it takes separates file I/O from the loader's own work below.
    double r0 = now();
    FILE *file = fopen(argv[1], "rb");
    static char buffer[1 << 20];
    size_t bytes = 0, got;
    while (file && (got = fread(buffer, 1, sizeof(buffer), file)) > 0) bytes += got;
    if (file) fclose(file);
    printf("plain read of %.1f MiB: %.3f s\n", bytes / 1048576.0, now() - r0);

    struct FfModule m;
    char error[256];
    double t0 = now();
    int rc = ff_load_module(argv[1], resolve, NULL, &m, error, sizeof(error));
    double t1 = now();
    if (rc) { printf("FAIL: load %d (%s)\n", rc, error); return 1; }
    printf("loaded %s in %.3f s at %p: span %.1f MiB, %zu relocations, %zu import relocations, %.1f MiB RX\n", argv[1],
           t1 - t0, (void *)m.base, m.span / 1048576.0, m.relocations, m.imports, m.exec_bytes / 1048576.0);
    printf("imports resolved (%d):", import_count);
    for (int i = 0; i < import_count; ++i) printf(" %s", import_names[i]);
    printf("\n");

    int failures = 0;
    const uint32_t *abi = ff_module_symbol(&m, "ff_full_abi");
    int (*modules)(RtModule *, int) = (int (*)(RtModule *, int))ff_module_symbol(&m, "ff_full_modules");
    if (!abi || *abi != 1 || !modules) { printf("FAIL: ff_full_abi / ff_full_modules\n"); return 1; }
    RtModule mods[8];
    double t2 = now();
    int n = modules(mods, 8);   // library code, not guest code: it only copies table addresses
    if (n != 3) { printf("FAIL: ff_full_modules returned %d\n", n); return 1; }
    for (int i = 0; i < n; ++i) {
        char name[64];
        snprintf(name, sizeof(name), "%s_fn_addrs", mods[i].name);
        const uint64_t *addrs = ff_module_symbol(&m, name);
        snprintf(name, sizeof(name), "%s_fn_ptrs", mods[i].name);
        const GuestFn *fns = ff_module_symbol(&m, name);
        snprintf(name, sizeof(name), "%s_fn_count", mods[i].name);
        const uint64_t *count = ff_module_symbol(&m, name);
        int ok = addrs && fns && count && addrs == mods[i].addrs && fns == mods[i].fns && *count == mods[i].count;
        if (argc == 5) ok &= *count == strtoull(argv[2 + i], NULL, 10);
        // Every table entry: guest starts ascending, 4-aligned, inside the module; host functions inside the image.
        uint64_t bad = 0;
        for (uint64_t k = 0; ok && k < *count; ++k) {
            uint64_t a = addrs[k];
            unsigned char *f = (unsigned char *)fns[k];
            if ((a & 3) || a < mods[i].base || a >= mods[i].base + mods[i].size || (k && a <= addrs[k - 1]) ||
                f < m.base || f >= m.base + m.span)
                ++bad;
        }
        ok &= !bad;
        failures += !ok;
        printf("%-8s guest %#llx+%#llx  %llu functions  table %p  first %#llx -> +%#llx  %s\n", mods[i].name,
               (unsigned long long)mods[i].base, (unsigned long long)mods[i].size,
               (unsigned long long)(count ? *count : 0), (void *)fns,
               (unsigned long long)(addrs ? addrs[0] : 0),
               (unsigned long long)(fns ? (unsigned char *)fns[0] - m.base : 0), ok ? "ok" : "FAIL");
    }
    printf("table checks %.3f s\n", now() - t2);
    puts(failures ? "FAIL: full library tables" : "PASS: game_full.so loaded");
    return failures != 0;
}
