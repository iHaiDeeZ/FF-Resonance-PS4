// Switches the game library's native and direct-PLT sites (port/live/rt/hle_abi.h, tools/hle/hle_scan.py).
//
// rt_hle_apply runs once in rt_boot, after every hook and reroute (boot.c hook, movie.c) and before any guest code:
//   - native sites (a libc routine run as x86-64 code) follow the setting hle_native (on | off, default on);
//   - a PLT site (a stub that calls its target's lift directly) is turned on, under hle_plt (on | off, default on),
//     only while the dispatch table still sends its target to that lift: a stub of a rerouted function (nnMain,
//     nvnBootstrapLoader, movie::Decoder) keeps going through rt_dispatch and so reaches the hook.
//   - per-site dispatch (hle_abi.h FfDispatchView), under hle_dispatch (on | off, default on): the library looks
//     indirect branches up in the dispatch table at each branch site instead of in rt_dispatch.
// The settings can change while the game runs (settings_set from the quick menu): each site reads its byte on every
// entry, and the dispatch view is one word. The library comes from game_full.so (FF_FULL_LIBRARY: full_library.c's
// ffrl_library_symbol) or is linked into the executable (tools/hle/link_linux.sh); a runtime without sites logs that
// and does nothing.
#include <stdio.h>
#include <string.h>

#include "hle_abi.h"
#include "rt.h"
#include "settings.h"

#ifdef FF_FULL_LIBRARY
void *ffrl_library_symbol(const char *name);   // port/live/ps4/full_library.c
#else
const FfHleSite *ff_full_hle_sites(uint32_t *count, volatile uint8_t **on, uint32_t *abi) __attribute__((weak));
const char *ff_full_hle_kind_name(uint32_t kind) __attribute__((weak));
uint32_t ff_full_set_dispatch(const FfDispatchView *view) __attribute__((weak));
#endif
static FfSetDispatchFn g_set_dispatch;

static const FfHleSite *g_sites;
static uint32_t g_count;
static volatile uint8_t *g_on;
static FfHleKindNameFn g_kind_name;

static int setting_on(const char *key) {
    const char *v = settings_get(key, "on");
    return !(v && (!strcmp(v, "off") || !strcmp(v, "0") || !strcmp(v, "false")));
}

// Sets every byte from the two settings; returns the numbers turned on by type, and the sites left off because the
// function they would replace or call is rerouted.
static void apply(uint32_t *native_on, uint32_t *plt_on, uint32_t *rerouted) {
    int nat = setting_on("hle_native"), plt = setting_on("hle_plt");
    *native_on = *plt_on = *rerouted = 0;
    for (uint32_t i = 0; i < g_count; i++) {
        const FfHleSite *s = &g_sites[i];
        uint8_t v = 0;
        if (s->type == FF_HLE_NATIVE) {
            // a function the runtime reroutes keeps its hook (none of the libc routines is rerouted today)
            int same = (const void *)rt_dispatch_lookup(s->addr) == s->lifted;
            if (!same) ++*rerouted;
            v = (uint8_t)(nat && same);
            *native_on += v;
        } else if (s->type == FF_HLE_PLT) {
            int same = (const void *)rt_dispatch_lookup(s->target) == s->lifted;
            if (!same) ++*rerouted;
            v = (uint8_t)(plt && same);
            *plt_on += v;
        }
        g_on[i] = v;
    }
}

// Hands the library the dispatch table, or takes it back; returns whether the library now looks up per site.
static int apply_dispatch(void) {
    if (!g_set_dispatch) return 0;
    FfDispatchView v = {0};
    if (setting_on("hle_dispatch") && rt_dispatch_view(&v.slot, &v.anchor, &v.lo, &v.slots)) {
        g_set_dispatch(&v);
        return 1;
    }
    g_set_dispatch(NULL);
    return 0;
}

static void on_change(const char *key, const char *value, void *ctx) {
    (void)ctx;
    if (!strcmp(key, "hle_dispatch")) {
        rt_log("hle: hle_dispatch now %s: indirect branches %s", value ? value : "?",
               apply_dispatch() ? "looked up at each site" : "through rt_dispatch");
        return;
    }
    if (strcmp(key, "hle_native") && strcmp(key, "hle_plt")) return;
    uint32_t n, p, r;
    apply(&n, &p, &r);
    rt_log("hle: %s now %s: %u native sites on, %u direct PLT stubs on", key, value ? value : "?", n, p);
}

void rt_hle_apply(void) {
    uint32_t abi = 0;
#ifdef FF_FULL_LIBRARY
    FfHleSitesFn sites = (FfHleSitesFn)ffrl_library_symbol(FF_HLE_SITES_SYMBOL);
    g_kind_name = (FfHleKindNameFn)ffrl_library_symbol(FF_HLE_KIND_NAME_SYMBOL);
    g_set_dispatch = (FfSetDispatchFn)ffrl_library_symbol(FF_SET_DISPATCH_SYMBOL);
#else
    FfHleSitesFn sites = ff_full_hle_sites;
    g_kind_name = ff_full_hle_kind_name;
    g_set_dispatch = ff_full_set_dispatch;
#endif
    if (g_set_dispatch)
        rt_log("hle: indirect branches %s", apply_dispatch() ? "looked up at each branch site (hle_dispatch=on)"
                                                             : "through rt_dispatch (hle_dispatch=off)");
    if (!sites || !(g_sites = sites(&g_count, &g_on, &abi)) || !g_count) {
        rt_log("hle: the game code has no native or direct-PLT sites");
        g_count = 0;
        if (g_set_dispatch) settings_on_change(on_change, NULL);
        return;
    }
    if (abi != FF_HLE_ABI) {
        rt_log("hle: the game library's site table is ABI %u, this runtime knows %u: sites left as they are", abi,
               FF_HLE_ABI);
        g_count = 0;
        return;
    }
    uint32_t n, p, r, total_native = 0, kinds[32] = {0};
    for (uint32_t i = 0; i < g_count; i++)
        if (g_sites[i].type == FF_HLE_NATIVE) {
            total_native++;
            if (g_sites[i].kind < 32) kinds[g_sites[i].kind]++;
        }
    apply(&n, &p, &r);
    char by_kind[512] = "";
    size_t len = 0;
    for (uint32_t k = 0; k < 32 && len + 40 < sizeof by_kind; k++)
        if (kinds[k])
            len += (size_t)snprintf(by_kind + len, sizeof by_kind - len, "%s%s %u", len ? ", " : "",
                                    g_kind_name ? g_kind_name(k) : "?", kinds[k]);
    rt_log("hle: %u native sites (%s): %s; %u direct PLT stubs: %u on; %u sites off (function rerouted)%s",
           total_native, by_kind, n ? "on" : "off (hle_native=off)", g_count - total_native, p, r,
           p || g_count == total_native ? "" : " (hle_plt=off)");
    settings_on_change(on_change, NULL);
}
