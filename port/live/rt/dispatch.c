// Adapted from TotK Recomp runtime/dispatch.c (MIT): the flat guest-address -> lifted-function table, without the
// preemption checkpoint, the TOTK_KWORK host window and the loading window.
//
// Layout of the table: one bit per 4-byte guest instruction over [lo, hi), set where a function starts; for each word
// of 64 bits the number of functions before it; and one uint32_t per function in guest order, the host function's
// address minus `anchor`. 9 MiB of direct memory, where one uint32_t per instruction took 170. The game library's own
// lookup at each branch site needs that flat form, so it gets no view (rt_dispatch_view) and calls rt_dispatch.
// The host functions of the window at RT_HOSTFN_BASE (the NVN procs) have a small table of their own; the others
// (RT_RET_HOST) live in a hash table, looked up last.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"

#define TABLE_SPAN_LIMIT (1ull << 30)
#define HOST_CAP 8192
#define MAX_MODULES 16

#define WINDOW_MAX 1024      // hostfn.c MAX_HOSTFN

static struct __attribute__((aligned(64))) {
    uint64_t lo;
    uint64_t slots;          // guest instructions covered
    const uint64_t *starts;  // bit i: a function starts at lo + 4 * i
    const uint32_t *before;  // functions in the words before this one
    const uint32_t *off;     // host address - anchor of each function
    uintptr_t anchor;
} D;
static uint32_t g_window[WINDOW_MAX];   // host functions at RT_HOSTFN_BASE + 16 * i: host address - anchor

static const RtModule *g_mods[MAX_MODULES];
static int g_nmods;
static bool g_ready;
static uint64_t g_table_bytes, g_functions;
static struct { uint64_t addr; GuestFn fn; } g_host[HOST_CAP];
static uint64_t g_nhost;

static const RtModule *module_at(uint64_t pc) {
    for (int i = 0; i < g_nmods; i++)
        if (pc - g_mods[i]->base < g_mods[i]->size) return g_mods[i];
    return NULL;
}

const char *rt_guest_name(uint64_t pc, char *buf, int size) {
    const RtModule *m = module_at(pc);
    if (m) snprintf(buf, size, "%#llx (%s+%#llx)", (unsigned long long)pc, m->name, (unsigned long long)(pc - m->base));
    else snprintf(buf, size, "%#llx", (unsigned long long)pc);
    return buf;
}

// The table entry of the function that starts at pc, NULL when none does.
static inline __attribute__((always_inline)) const uint32_t *entry_of(uint64_t pc) {
    uint64_t i = __builtin_rotateright64(pc - D.lo, 2);   // (misaligned: out of range)
    if (__builtin_expect(i < D.slots, 1)) {
        uint64_t w = D.starts[i >> 6], bit = 1ull << (i & 63);
        return w & bit ? &D.off[D.before[i >> 6] + (uint32_t)__builtin_popcountll(w & (bit - 1))] : NULL;
    }
    i = __builtin_rotateright64(pc - RT_HOSTFN_BASE, 4);
    return i < WINDOW_MAX && g_window[i] ? &g_window[i] : NULL;
}

static uint64_t host_hash(uint64_t addr) { return (addr >> 2) * 0x9E3779B97F4A7C15ull >> 51; }

static GuestFn host_lookup(uint64_t addr) {
    for (uint64_t h = host_hash(addr), n = 0; n < HOST_CAP; h = (h + 1) & (HOST_CAP - 1), n++) {
        if (g_host[h].addr == addr) return g_host[h].fn;
        if (!g_host[h].addr) return NULL;
    }
    return NULL;
}

void rt_register_host(uint64_t addr, GuestFn fn) {
    if (g_ready) rt_fatal("rt_register_host(%#llx) after rt_dispatch_init", (unsigned long long)addr);
    if (!addr || (addr & 3) || !fn) rt_fatal("rt_register_host: bad entry %#llx", (unsigned long long)addr);
    if (g_nhost >= HOST_CAP / 2) rt_fatal("rt_register_host: more than %d host functions", HOST_CAP / 2);
    uint64_t h = host_hash(addr);
    while (g_host[h].addr && g_host[h].addr != addr) h = (h + 1) & (HOST_CAP - 1);
    if (g_host[h].addr) rt_fatal("rt_register_host: %#llx registered twice", (unsigned long long)addr);
    g_host[h].addr = addr;
    g_host[h].fn = fn;
    g_nhost++;
}

void rt_dispatch_init(const RtModule *mods, int count) {
    if (g_ready) rt_fatal("rt_dispatch_init called twice");
    if (count <= 0 || count > MAX_MODULES) rt_fatal("rt_dispatch_init: %d modules", count);
    for (int i = 0; i < count; i++) {
        int j = g_nmods++;
        while (j > 0 && g_mods[j - 1]->base > mods[i].base) { g_mods[j] = g_mods[j - 1]; j--; }
        g_mods[j] = &mods[i];
    }
    for (int i = 1; i < g_nmods; i++)
        if (g_mods[i - 1]->base + g_mods[i - 1]->size > g_mods[i]->base)
            rt_fatal("dispatch: modules %s and %s overlap", g_mods[i - 1]->name, g_mods[i]->name);
    uint64_t lo = UINT64_MAX, hi = 0;
    uintptr_t host_lo = UINTPTR_MAX, host_hi = 0;
    for (int i = 0; i < g_nmods; i++) {
        const RtModule *m = g_mods[i];
        for (uint64_t k = 0; k < m->count; k++) {
            uint64_t a = m->addrs[k];
            uintptr_t f = (uintptr_t)m->fns[k];
            if ((a & 3) || a - m->base >= m->size)
                rt_fatal("dispatch: %s_fn_addrs[%llu] = %#llx is misaligned or outside the module", m->name,
                         (unsigned long long)k, (unsigned long long)a);
            if (k && a <= m->addrs[k - 1])
                rt_fatal("dispatch: %s_fn_addrs is not strictly ascending at [%llu]", m->name, (unsigned long long)k);
            if (f < host_lo) host_lo = f;
            if (f > host_hi) host_hi = f;
        }
        if (m->count) {
            if (m->addrs[0] < lo) lo = m->addrs[0];
            if (m->addrs[m->count - 1] + 4 > hi) hi = m->addrs[m->count - 1] + 4;
        }
    }
    if (hi <= lo) rt_fatal("dispatch: no functions in any module");
    if (hi - lo > TABLE_SPAN_LIMIT) rt_fatal("dispatch: modules span %#llx guest bytes", (unsigned long long)(hi - lo));
    for (int h = 0; h < HOST_CAP; h++) {   // the window's host functions lie within the anchor's reach too
        uintptr_t f = (uintptr_t)g_host[h].fn;
        if (g_host[h].addr - RT_HOSTFN_BASE >= WINDOW_MAX * 16ull || (g_host[h].addr & 15)) continue;
        if (f < host_lo) host_lo = f;
        if (f > host_hi) host_hi = f;
    }
    // Hooks (boot.c, rt_dispatch_reroute) put runtime functions in slots: the anchor also covers the runtime's code.
    // The margins only move the anchor; nothing there is read.
    uintptr_t rt_lo = (uintptr_t)rt_boot - (1u << 20), rt_hi = (uintptr_t)rt_boot + (64u << 20);
    if (rt_lo < host_lo) host_lo = rt_lo;
    if (rt_hi > host_hi) host_hi = rt_hi;
    uintptr_t anchor = (host_lo & ~(uintptr_t)15) - 16;
    if (host_hi - anchor > UINT32_MAX)
        rt_fatal("dispatch: lifted code spans %#llx host bytes; slots hold 32-bit offsets",
                 (unsigned long long)(host_hi - anchor));
    uint64_t slots = (hi - lo) >> 2, words = (slots + 63) >> 6;
    for (int i = 0; i < g_nmods; i++) g_functions += g_mods[i]->count;
    uint64_t bytes = (words * 12 + g_functions * 4 + 0xFFFF) & ~0xFFFFull;
    uint64_t *starts = plat_alloc_pages(bytes);
    if (!starts) rt_fatal("dispatch: cannot allocate a %llu-byte table", (unsigned long long)bytes);
    uint32_t *before = (uint32_t *)(starts + words), *off = before + words, n = 0;
    for (int i = 0; i < g_nmods; i++) {   // modules and their functions ascend: off is in guest order
        const RtModule *m = g_mods[i];
        for (uint64_t k = 0; k < m->count; k++) {
            uint64_t at = (m->addrs[k] - lo) >> 2;
            starts[at >> 6] |= 1ull << (at & 63);
            off[n++] = (uint32_t)((uintptr_t)m->fns[k] - anchor);
        }
    }
    n = 0;
    for (uint64_t w = 0; w < words; w++) before[w] = n, n += (uint32_t)__builtin_popcountll(starts[w]);
    for (int h = 0; h < HOST_CAP; h++)
        if (g_host[h].addr - RT_HOSTFN_BASE < WINDOW_MAX * 16ull && !(g_host[h].addr & 15))
            g_window[(g_host[h].addr - RT_HOSTFN_BASE) >> 4] = (uint32_t)((uintptr_t)g_host[h].fn - anchor);
    plat_protect((uint64_t)(uintptr_t)starts, bytes, PLAT_PROT_READ);
    g_table_bytes = bytes;
    D.starts = starts;
    D.before = before;
    D.off = off;
    D.anchor = anchor;
    D.lo = lo;
    D.slots = slots;
#ifdef FF_DISPATCH_CHECK
    for (int i = 0; i < g_nmods; i++)
        for (uint64_t k = 0; k < g_mods[i]->count; k++) {
            uint64_t a = g_mods[i]->addrs[k];
            const uint32_t *e = entry_of(a);
            if (!e || D.anchor + *e != (uintptr_t)g_mods[i]->fns[k]) rt_fatal("dispatch check: %#llx", (unsigned long long)a);
            for (int d = 1; d < 4; d++) if (entry_of(a + d)) rt_fatal("dispatch check: %#llx + %d", (unsigned long long)a, d);
            if ((k + 1 == g_mods[i]->count || g_mods[i]->addrs[k + 1] != a + 4) && entry_of(a + 4))
                rt_fatal("dispatch check: %#llx + 4", (unsigned long long)a);
        }
    rt_log("dispatch check: passed");
#endif
    __atomic_store_n(&g_ready, true, __ATOMIC_RELEASE);
    rt_log("dispatch: %llu functions in %d modules, table %llu MiB over %#llx-%#llx", (unsigned long long)g_functions,
           g_nmods, (unsigned long long)(bytes >> 20), (unsigned long long)lo, (unsigned long long)hi);
}

GuestFn rt_dispatch_lookup(uint64_t pc) {
    const uint32_t *e = entry_of(pc);
    if (e) return (GuestFn)(D.anchor + *e);
    return g_ready ? host_lookup(pc) : NULL;
}

__attribute__((noinline, noreturn, cold)) static void dispatch_fail(Cpu *c) {
    char at[64], lr[160];
    uint64_t pc = c->pc;
    if (!g_ready) rt_fatal("rt_dispatch to %#llx before rt_dispatch_init", (unsigned long long)pc);
    const char *why = (pc & 3) ? "misaligned address"
                    : module_at(pc) ? "not a function start"
                    : "outside every module, no host function registered";
    rt_logf("FATAL: rt_dispatch: no function at guest pc %s: %s (lr %s)\n", rt_guest_name(pc, at, sizeof at), why,
            ldr_describe(c->x[30], lr, sizeof lr));
    kern_backtrace(c);
    rt_fatal("rt_dispatch: no function at %#llx", (unsigned long long)pc);
}

__attribute__((noinline)) static void dispatch_slow(Cpu *c) {
    GuestFn f = g_ready ? host_lookup(c->pc) : NULL;
    if (!f) dispatch_fail(c);
    __attribute__((musttail)) return f(c);
}

// Jump to the guest address in c->pc. Always a tail call, so chains of indirect jumps keep the host stack flat.
void rt_dispatch(Cpu *c) {
    const uint32_t *e = entry_of(c->pc);
    if (__builtin_expect(!e, 0)) __attribute__((musttail)) return dispatch_slow(c);
    GuestFn f = (GuestFn)(D.anchor + *e);
    __attribute__((musttail)) return f(c);
}

// Replace the function at guest address a (a lifted function start) by fn, for indirect calls; direct BL calls
// inside the lift still reach the lifted body. 0 when a is no function start or fn is out of the slot's reach.
int rt_dispatch_reroute(uint64_t a, GuestFn fn) {
    const uint32_t *e = g_ready && a - D.lo < D.slots * 4 ? entry_of(a) : NULL;
    if (!e) return 0;
    uintptr_t f = (uintptr_t)fn;
    if (f <= D.anchor || f - D.anchor > UINT32_MAX) return 0;
    uint64_t page = (uint64_t)(uintptr_t)e & ~0xFFFull;
    if (!plat_protect(page, 0x1000, PLAT_PROT_RW)) return 0;
    *(uint32_t *)e = (uint32_t)(f - D.anchor);
    plat_protect(page, 0x1000, PLAT_PROT_READ);
    return 1;
}

int rt_dispatch_view(const uint32_t **slot, uintptr_t *anchor, uint64_t *lo, uint64_t *slots) {
    (void)slot, (void)anchor, (void)lo, (void)slots;
    return 0;   // no flat table (top of this file)
}

RtDispatchStats rt_dispatch_stats(void) {
    return (RtDispatchStats){D.lo, D.lo + D.slots * 4, D.slots, g_table_bytes, g_functions, g_nhost};
}
