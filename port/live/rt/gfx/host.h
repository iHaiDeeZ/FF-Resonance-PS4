// Compatibility shim: the TotK Recomp NVN front end (nvn_api_*.c, nvn_ext.c, nvn_tex.c, nvn_procs.c, gfx_null.c,
// ported from references/totk/runtime) includes "host.h", TotK's runtime interface. This header maps it onto the FF
// Resonance live runtime (../rt.h) and declares the few TotK-only services the front end calls; their FF versions
// (mostly "off" answers: no frame-ahead, no A/B switches, no patch sets, no Reflex) are in gfx_compat.c.
#pragma once
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../rt.h"

// ---- argument access (TotK host.h; rt.h has arg_x and ret_x)
static inline void *arg_p(const Cpu *c, int i) { return (void *)(uintptr_t)arg_x(c, i); }
static inline float arg_s(const Cpu *c, int i) { uint32_t b = (uint32_t)c->v[i]; float f; memcpy(&f, &b, 4); return f; }
static inline double arg_d(const Cpu *c, int i) { uint64_t b = (uint64_t)c->v[i]; double d; memcpy(&d, &b, 8); return d; }
static inline void ret_s(Cpu *c, float f) { uint32_t b; memcpy(&b, &f, 4); c->v[0] = b; }
static inline void ret_d(Cpu *c, double d) { uint64_t b; memcpy(&b, &d, 8); c->v[0] = b; }

// ---- trace bits the front end tests (FF_TRACE=gfx sets RT_TRACE_GFX through gfx_init, gfx_compat.c)
#define RT_TRACE_GFX 0x100u
#define RT_TRACE_PERF 0x200u

// ---- scheduling: the FF runtime runs every guest thread on its own host thread with no virtual cores
static inline int kern_core_away(void) { return 0; }
static inline void kern_core_back(int *away) { (void)away; }

// ---- TotK services the front end consults (gfx_compat.c)
uint64_t rt_ticks(void);                                   // 19.2 MHz ticks (GetSystemTick's base)
int rt_ab(void);                                           // A/B switch blocks: always 0 (A)
int rt_knob(const char *name, const char *def);            // 0 off, 1 on, 2 ab, from FF_<name without TOTK_> or def
#define RT_KNOB_ON(mode) ((mode) == 2 ? rt_ab() : (mode))
int rt_kwork(void);
int rt_patch_set(const char *name);                        // -1: no TotK patch sets here
void rt_patch_switch(int set, int on);
void rt_oom_request(void);
extern const int rt_game_version;                          // 0: not TotK; every version-specific path stays off
#define RT_V110 (rt_game_version == 110)
#define RT_V143 (rt_game_version >= 143)
uint64_t perf_begin(void);
void perf_end(int kind, uint64_t t0);
enum { PERF_PACE, PERF_FENCE, PERF_DRAIN, PERF_PIPE, PERF_XLATE, PERF_TEX, PERF_ASTC, PERF_N };
uint64_t rt_original(Cpu *c);
void res_present(Cpu *c);
void gfx_exit_log(void);

// ---- TotK-only platform helpers (platform.h has the rest)
#define PLAT_MUTEX_INIT {{0}}                              // glibc: zeroed pthread_mutex_t is PTHREAD_MUTEX_INITIALIZER
static inline void plat_mutex_lock_shared(PlatMutex *m) { plat_mutex_lock(m); }
static inline void plat_mutex_unlock_shared(PlatMutex *m) { plat_mutex_unlock(m); }
static inline uint64_t plat_now_ms(void) { return plat_now_ns() / 1000000u; }
static inline void plat_sleep_ms(uint32_t ms) { plat_sleep_ns((uint64_t)ms * 1000000u); }
void plat_commit_info(double *proc_mb, double *used_mb, double *limit_mb);

// ---- TotK's by-name overrides and observers of guest functions: none in FF (the front end is reached only through
// nvnBootstrapLoader), so the few the front end defines (memcpy of rendered pool storage, a TotK LOD lock) stay unused.
#define HOST_OVERRIDE(sym, fn) _Static_assert(1, sym)
#define HOST_OBSERVER(sym, fn) _Static_assert(1, sym)

// ---- present pacing hooks of TotK (frame_rate.c, ov_movie.c); gfx_compat.c
int frame_step_realtime(void);
uint64_t frame_step_cap_ns(void);
void frame_step_present(uint64_t slot_ns, int interval);
void movie_tick(Cpu *c);
