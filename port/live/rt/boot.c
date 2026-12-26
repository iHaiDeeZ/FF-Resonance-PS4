// The boot driver. Adapted from TotK Recomp runtime/boot.c (MIT; itself from MacNativeGames games/totk/runtime/
// loader.c @ b75be8c and LAS Recomp runtime/main.c @ da35b83, MIT): the guest main thread runs the game's own
// nn::init::Start with three host callbacks (rtld's part on hardware), the second of which runs DT_INIT of main,
// subsdk0 and sdk; Start then calls nnMain. Two functions are hooked by address through the dispatch table (indirect
// calls only, which is how both are reached: through the PLT):
//   nnMain              logged on entry (milestone L2 of docs/live-runtime-plan.md)
//   nvnBootstrapLoader  the graphics boundary: logs the name asked for; the run stops there with its statistics
//                       (FF_NVN=null: returns NULL and goes on; FF_NVN=park: the caller waits for good while the
//                       other threads go on loading)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"
#include "layout.h"

#define SYM_INIT_START "_ZN2nn4init5StartEmmPFvvES2_S2_"

int rt_main_prio = 44, rt_main_core = 0;
uint64_t rt_main_stack_size = 0x100000;

// ---- the lifted modules linked into this executable (build/lifted/<mod>/<mod>_table.c). A FF_FULL_LIBRARY build (the
// PS4 eboot) loads them as game_full.so instead: port/live/ps4/full_library.c defines rt_linked_modules.
#ifndef FF_FULL_LIBRARY
#define X(lower, upper) extern const uint64_t lower##_fn_addrs[]; extern const GuestFn lower##_fn_ptrs[]; \
    extern const uint64_t lower##_fn_count;
MOD_LIST(X)
#undef X

int rt_linked_modules(RtModule *out, int max) {
    int n = 0;
#define X(lower, upper) \
    if (n < max) out[n++] = (RtModule){#lower, MOD_##upper##_BASE, MOD_##upper##_SIZE, lower##_fn_addrs, \
                                       lower##_fn_ptrs, lower##_fn_count};
    MOD_LIST(X)
#undef X
    return n;
}
#endif

static const RtLoaded *module_named(const char *name) {
    for (int i = 0; i < ldr_count(); i++)
        if (!strcmp(ldr_module(i)->name, name)) return ldr_module(i);
    rt_fatal("boot: module %s is not loaded", name);
}

// main.npdm META: the main thread's priority (+0xE), core (+0xF) and stack size (+0x1C).
static void read_npdm(void) {
    const char *exefs = rt_config()->exefs;
    if (!exefs) return;
    char path[1024];
    snprintf(path, sizeof path, "%s/main.npdm", exefs);
    PlatFile *f = plat_open(path, 0);
    uint8_t h[0x80];
    if (!f || plat_pread(f, h, sizeof h, 0) != (int64_t)sizeof h || memcmp(h, "META", 4))
        rt_fatal("boot: cannot read the META header of %s", path);
    plat_close(f);
    uint32_t stack;
    memcpy(&stack, h + 0x1C, 4);
    rt_main_prio = h[0xE];
    rt_main_core = h[0xF];
    rt_main_stack_size = (stack + 0xFFFull) & ~0xFFFull;
    rt_log("boot: main.npdm: main thread priority %d, core %d, stack %#llx", rt_main_prio, rt_main_core,
           (unsigned long long)rt_main_stack_size);
}

// ---- the three callbacks of nn::init::Start
static void cb_loader_ready(Cpu *c) {
    (void)c;
    rt_log("boot: rtld callback: modules linked");
}

static void cb_module_inits(Cpu *c) {
    static const char *order[] = {"main", "subsdk0", "sdk"};
    for (unsigned k = 0; k < 3; k++) {
        const RtLoaded *m = module_named(order[k]);
        if (!m->init) {
            rt_log("boot: %s has no DT_INIT", m->name);
            continue;
        }
        rt_log("boot: ENTER %s DT_INIT (%llu init_array entries)", m->name,
               (unsigned long long)(m->init_array_size / 8));
        uint64_t t0 = plat_now_ns();
        rt_call(c, m->init, 0);
        rt_log("boot: %s DT_INIT done in %.1f ms (%llu SVCs so far)", m->name, (plat_now_ns() - t0) / 1e6,
               (unsigned long long)rt_svc_count());
    }
}

static void cb_module_finis(Cpu *c) {
    char lr[160];
    rt_log("boot: the game asked for module finalizers (from %s): the guest is exiting",
           ldr_describe(c->x[30], lr, sizeof lr));
}

// ---- hooks
static GuestFn g_nnmain, g_nvn_loader;
static uint64_t g_nnmain_ns;

void rt_stats_line(const char *why);
void services_init(void);

static void hook_nnmain(Cpu *c) {
    g_nnmain_ns = plat_now_ns();
    rt_note_nnmain();
    g_nnmain(c);
    rt_log("boot: nnMain returned (x0 %#llx)", (unsigned long long)c->x[0]);
}

static void hook_nvn_loader(Cpu *c) {
    char name[128] = {0}, at[160];
    const char *s = (const char *)(uintptr_t)c->x[0];
    if (s && mem_guest_readable(c->x[0], 1))
        for (int i = 0; i < 127 && s[i]; i++) name[i] = s[i];
    rt_log("boot: nvnBootstrapLoader(\"%s\") from %s, %.1f s after nnMain", name,
           ldr_describe(c->x[30], at, sizeof at), g_nnmain_ns ? (plat_now_ns() - g_nnmain_ns) / 1e9 : 0.0);
    const char *mode = plat_getenv("FF_NVN");
    if (mode && !strcmp(mode, "null")) {
        c->x[0] = 0;
        return;
    }
    if (mode && !strcmp(mode, "park")) {   // this thread waits here for good; the others (loading) go on
        rt_stats_line("graphics boundary reached; the caller is parked (FF_NVN=park)");
        for (;;) plat_sleep_ns(1000000000ull);
    }
    if (mode && !strcmp(mode, "lifted")) {   // the SDK's own loader (it opens nvdrv and the GPU)
        g_nvn_loader(c);
        return;
    }
#ifdef FF_GFX
    // build_gfx.sh (ffrs_live_gfx): the host NVN front end ported from TotK Recomp (gfx/), on the Vulkan back end
    // (FF_NVN=vulkan) or with no GPU (FF_NVN=nullgpu). Every name gets its host proc, NULL for an unknown one.
    if (mode && (!strcmp(mode, "vulkan") || !strcmp(mode, "nullgpu"))) {
        uint64_t gfx_bootstrap(const char *name, const char *mode);
        c->x[0] = gfx_bootstrap(name, mode);
        return;
    }
#endif
    rt_stats_line("graphics boundary reached (set FF_NVN=null to go on without NVN)");
    plat_exit(0);
}

static GuestFn hook(const char *sym, GuestFn fn) {
    uint64_t a = ldr_symbol(sym);
    if (!a) rt_fatal("boot: %s is not exported", sym);
    GuestFn orig = rt_dispatch_lookup(a);
    if (!orig) rt_fatal("boot: %s at %#llx is not a lifted function", sym, (unsigned long long)a);
    if (!rt_dispatch_reroute(a, fn)) rt_fatal("boot: cannot hook %s", sym);
    char d[160];
    rt_log("boot: hooked %s at %s", sym, ldr_describe(a, d, sizeof d));
    return orig;
}

// ---- start
static uint64_t cb_addr[3];

static void guest_main(Cpu *c) {
    uint32_t handle = kern_main_thread(&c);
    uint64_t start = ldr_symbol(SYM_INIT_START);
    if (!start) rt_fatal("boot: %s is not exported", SYM_INIT_START);
    char d[160];
    rt_log("boot: ENTER nn::init::Start at %s, main thread %#x", ldr_describe(start, d, sizeof d), handle);
    // nn::init::Start(main thread handle, arguments region, loader_ready, module_inits, module_finis)
    rt_call(c, start, 5, (uint64_t)handle, (uint64_t)0, cb_addr[0], cb_addr[1], cb_addr[2]);
    rt_log("boot: nn::init::Start returned");
}

void rt_boot(void) {
    const RtConfig *cfg = rt_config();
    void settings_load(void);
    settings_load();   // settings.c: the player's settings (settings.ini, FF_<KEY> overrides) before anything reads one
    void diag_init(void);
    diag_init();       // diag/diag.c: freeze watchdog, capture shortcut, profiler (reads diag_* settings)
    read_npdm();
    mem_init();
    ldr_load(cfg->images, cfg->exefs);
    services_init();
    cb_addr[0] = hostfn_register("<rtld loader_ready>", cb_loader_ready);
    cb_addr[1] = hostfn_register("<rtld module_inits>", cb_module_inits);
    cb_addr[2] = hostfn_register("<rtld module_finis>", cb_module_finis);
    void movie_register(void);
    movie_register();   // movie.c: its event thread's entry
    hostfn_seal();
    RtDispatchStats s = rt_dispatch_stats();
    rt_log("boot: dispatch table %llu functions over %#llx-%#llx (%llu MiB)", (unsigned long long)s.functions,
           (unsigned long long)s.lo, (unsigned long long)s.hi, (unsigned long long)(s.table_bytes >> 20));
    g_nnmain = hook("nnMain", hook_nnmain);
    g_nvn_loader = hook("nvnBootstrapLoader", hook_nvn_loader);
    void movie_install(void);
    movie_install();   // movie.c: the SDK's movie::Decoder on the host (VP9 with libavcodec)
    void menu_sound_install(void);
    menu_sound_install();   // menu_sound.c: the cursor's click in the Options menu
    void rt_hle_apply(void);
    rt_hle_apply();    // hle_ctl.c: native libc routines and direct PLT calls, after every reroute above
    kern_run_on_guest_main(guest_main);
    rt_stats_line("the guest main thread ended");
}
