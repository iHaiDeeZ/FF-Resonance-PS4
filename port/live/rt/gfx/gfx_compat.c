// The FF Resonance side of the ported TotK Recomp NVN front end: the TotK runtime services the front end calls, with
// the answers that switch TotK-only behaviour off (no frame-ahead wait, no A/B switches, no patch sets, no Reflex or
// Anti-Lag, no movie player, no resolution patches), TotK's settings read from FF_* variables, the proc registration
// before hostfn_seal, and the entry boot.c's nvnBootstrapLoader hook calls (FF_NVN=vulkan or FF_NVN=nullgpu).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "gfx.h"
#include "perf_stats.h"
#include "host.h"
#include "nvn_api.h"
#include "vk_ahead.h"

// ---- settings: TOTK_X -> FF_X
const char *cfg_get(const char *name) {
    if (!name) return NULL;
    if (!strncmp(name, "TOTK_", 5)) {
        char ff[128];
        snprintf(ff, sizeof ff, "FF_%s", name + 5);
        const char *v = plat_getenv(ff);
        return v && *v ? v : NULL;
    }
    return plat_getenv(name);
}
const char *cfg_value(const char *name) { const char *v = cfg_get(name); return v ? v : ""; }
int cfg_int(const char *name) { const char *v = cfg_get(name); return v ? atoi(v) : 0; }
int cfg_bool(const char *name) { const char *v = cfg_get(name); return v && strcmp(v, "0") != 0; }

// ---- TotK runtime services, FF answers
const int rt_game_version = 0;   // not TotK: the version-specific sites (sync-ahead wait, LOD guard) stay off
int rt_ab(void) { return 0; }
int rt_knob(const char *name, const char *def) {
    char t[96];
    snprintf(t, sizeof t, "TOTK_%s", name);
    const char *v = cfg_get(t);
    if (!v) v = def;
    if (!v) return 0;
    if (!strcmp(v, "ab")) return 2;
    return strcmp(v, "0") != 0;
}
int rt_kwork(void) { return 0; }
int rt_patch_set(const char *name) { (void)name; return -1; }
void rt_patch_switch(int set, int on) { (void)set, (void)on; }
void rt_oom_request(void) {}
uint64_t perf_begin(void) { return 0; }
void perf_end(int kind, uint64_t t0) { (void)kind, (void)t0; }
uint64_t rt_original(Cpu *c) { (void)c; rt_fatal("gfx: rt_original: FF has no observers"); }
void res_present(Cpu *c) { (void)c; }
void gfx_exit_log(void) {}
void plat_commit_info(double *proc_mb, double *used_mb, double *limit_mb) {
    if (proc_mb) *proc_mb = 0;
    if (used_mb) *used_mb = 0;
    if (limit_mb) *limit_mb = 0;
}
int frame_step_realtime(void) { return 0; }
uint64_t frame_step_cap_ns(void) { return 0; }
void frame_step_present(uint64_t slot_ns, int interval) { (void)slot_ns, (void)interval; }
void movie_tick(Cpu *c) { (void)c; }

// ---- the parts of TotK's Vulkan back end the front end asks about (vk_memory.c, vk_ahead.c, vk_exec_xfer.c,
// gfx_present.c): no shadow storage, no VRAM mirror, no frame-ahead detector, no Reflex
int vk_ahead_on;
void vk_ahead_frame_entry(void) {}
void vk_ahead_frame_lag(uint64_t asked, uint64_t lagged, int behind) { (void)asked, (void)lagged, (void)behind; }
void vk_ahead_frame_done(int ok) { (void)ok; }
uint64_t vk_ahead_oneshot(uint64_t lo, uint64_t hi) { (void)lo; return hi; }
int vk_mem_shadow_on(void) { return 0; }
int vk_mem_mirror_on(void) { return 0; }
void vk_mem_shadow_fence(void) {}
void vk_mem_shadow_read(uint64_t addr, uint64_t size) { (void)addr, (void)size; }
void vk_counter_frame(void) {}
uint64_t vk_counter_timestamp(uint64_t addr, uint64_t t) { (void)addr; return t; }
void gfx_replay_wait_value(uint64_t v) { (void)v; }
void vk_reflex_marker(int marker, uint64_t present_id) { (void)marker, (void)present_id; }
uint64_t vk_reflex_frame_begin(void) { static uint64_t n; return __atomic_add_fetch(&n, 1, __ATOMIC_RELAXED); }
uint64_t vk_reflex_frame(void) { return 0; }
void vk_reflex_sleep(void) {}
void vk_antilag_input(uint64_t frame) { (void)frame; }
int vk_memx_mode = 0;
void vk_memx_init(void) {}
void vk_memx_bad(const char *file, int line, size_t n) { (void)file, (void)line, (void)n; }

// ---- presents: the front end calls this after every nvnQueuePresentTexture
static uint64_t g_t0;
int gfx_force_null;   // FF_NVN=nullgpu: the null back end (gfx_null.c gfx_backend)
void rt_frame_presented(const tex_t *t, uint64_t n) {
    uint64_t total = __atomic_add_fetch(&gfx_counters.frames, 0, __ATOMIC_RELAXED);
    if (n <= 10 || (n & (n - 1)) == 0 || n % 600 == 0)
        rt_log("gfx: present #%llu of a %dx%d texture (format %d), %.2f s after the first NVN call, %llu frames shown",
               (unsigned long long)n, t ? (int)t->d.width : 0, t ? (int)t->d.height : 0, t ? t->d.format : 0,
               g_t0 ? (plat_now_ns() - g_t0) / 1e9 : 0.0, (unsigned long long)total);
    const char *stop = plat_getenv("FF_FRAMES");
    if (stop && n >= (uint64_t)atoll(stop)) {
        void rt_stats_line(const char *why);
        GfxStats s = gfx_stats();
        rt_log("gfx: %llu NVN calls (%llu distinct procs), %llu presents", (unsigned long long)s.nvn_calls,
               (unsigned long long)s.nvn_distinct, (unsigned long long)n);
        rt_stats_line("FF_FRAMES presents reached");
        gfx_backend()->finish();
        plat_exit(0);
    }
}

// ---- start-up: the proc table needs its synthetic addresses before hostfn_seal (boot.c seals in rt_boot), as in
// TotK's ov_gfx.c
__attribute__((constructor)) static void gfx_procs_register(void) { nvn_procs_register(); }

// Every 5 s: presents, NVN calls and the back end's counters; when no present came in that time, the last 8 procs
// called by each host thread (where the game's graphics stopped).
static void gfx_monitor(void *arg) {
    (void)arg;
    plat_thread_name("gfx-monitor");
    uint64_t last_frames = 0, last_calls = 0, stalled = 0;
    for (;;) {
        plat_sleep_ns(5000000000ull);
        GfxStats s = gfx_stats();
        int stall = s.frames == last_frames;
        rt_log("gfx: %llu presents, %llu NVN calls (%llu distinct, %llu to unimplemented procs)%s",
               (unsigned long long)s.frames, (unsigned long long)s.nvn_calls, (unsigned long long)s.nvn_distinct,
               (unsigned long long)s.unimplemented, stall ? "; no present for 5 s" : "");
        if (stall && (stalled++ < 2 || s.nvn_calls != last_calls)) {
            char line[2048];
            nvn_recent_text(line, sizeof line);
            rt_log("gfx: last procs of each thread (oldest first):%s", line);
            gfx_backend()->finish();   // the back end's counters
        }
        if (!stall) stalled = 0;
        last_frames = s.frames;
        last_calls = s.nvn_calls;
    }
}

// boot.c, FF_NVN=vulkan|nullgpu: nvnBootstrapLoader(name) returns the host proc for name (NULL for an unknown one).
uint64_t gfx_bootstrap(const char *name, const char *mode) {
    static int once;
    if (!__atomic_exchange_n(&once, 1, __ATOMIC_ACQ_REL)) {
        g_t0 = plat_now_ns();
        perf_note_game_thread();
        const char *tr = plat_getenv("FF_TRACE");
        if (tr && (strstr(tr, "gfx") || strstr(tr, "all"))) rt_trace |= RT_TRACE_GFX;
        if (mode && !strcmp(mode, "nullgpu")) gfx_force_null = 1;
        rt_log("gfx: host NVN front end (TotK Recomp port), back end %s", gfx_backend()->name);
        plat_thread_start(gfx_monitor, NULL, "gfx-monitor", 1 << 20);
    }
    return nvn_proc_address(name);
}
