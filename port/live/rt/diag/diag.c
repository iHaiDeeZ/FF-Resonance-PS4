// Diagnostics (diag.h): settings, status, the capture shortcut, the freeze watchdog, the long-wait log, frame times
// and the CPU sampling profiler. The graphics parts (frame capture, GPU pass timing, the draw inspector, the Linux
// replay) are in diag/vk_diag.inc, compiled inside gfx/vk_backend.c; the weak defaults below stand in for them in the
// runtime without the graphics layer.
#if !defined(FF_PS4) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   // glibc's REG_RIP (ucontext.h) for the profiler on Linux
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "diag.h"
#include "../rt.h"
#include "../settings.h"

#if defined(FF_PS4)
#define DIAG_DATA "/data/FFRL00001"
#endif

// ---------------------------------------------------------------- data folder, status
const char *diag_data_dir(void) {
#ifdef DIAG_DATA
    return DIAG_DATA;
#else
    const char *e = plat_getenv("FF_DIAG_DIR");
    return e && *e ? e : "build/live-linux";
#endif
}

static PlatMutex g_lock;   // zeroed: valid on both platforms
static char g_status[192];
static uint64_t g_status_t;
static volatile int g_busy_capture, g_busy_profile;

static void status_set(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void status_set(const char *fmt, ...) {
    char b[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    plat_mutex_lock(&g_lock);
    memcpy(g_status, b, sizeof g_status);
    g_status_t = plat_now_ns();
    plat_mutex_unlock(&g_lock);
    rt_log("diag: %s", b);
}

const char *diag_status(char *buf, size_t n) {
    if (!n) return buf;
    plat_mutex_lock(&g_lock);
    int fresh = g_status[0] && plat_now_ns() - g_status_t < 15000000000ull;
    snprintf(buf, n, "%s", fresh || g_busy_capture || g_busy_profile ? g_status : "");
    plat_mutex_unlock(&g_lock);
    return buf;
}

uint64_t diag_status_age_ms(void) { return g_status_t ? (plat_now_ns() - g_status_t) / 1000000ull : ~0ull; }
int diag_busy(void) { return g_busy_capture || g_busy_profile; }

// The next free number NNN of <dir>/<prefix>NNN[suffix]
typedef struct { const char *prefix; int max; } NextCtx;
static void next_cb(void *ctx, const char *name, int is_dir, uint64_t size) {
    (void)is_dir, (void)size;
    NextCtx *c = ctx;
    size_t n = strlen(c->prefix);
    if (strncmp(name, c->prefix, n)) return;
    int v = atoi(name + n);
    if (v > c->max) c->max = v;
}
static int next_index(const char *dir, const char *prefix) {
    NextCtx c = {prefix, 0};
    plat_dir_list(dir, next_cb, &c);
    return c.max + 1;
}

// ---------------------------------------------------------------- settings (cached by generation)
static DiagCfg g_cfg;
static uint32_t g_cfg_gen = ~0u;
static int g_long_wait_ms = 2000, g_freeze_on = 1, g_freeze_s = 10, g_profile_s = 10;
static uint64_t g_combo;   // buttons of the capture shortcut, 0 off

static int on_off(const char *v, int def) {
    if (!v) return def;
    if (!strcmp(v, "on") || !strcmp(v, "1") || !strcmp(v, "true")) return 1;
    if (!strcmp(v, "off") || !strcmp(v, "0") || !strcmp(v, "false")) return 0;
    return def;
}

static void cfg_load(void) {
    uint32_t gen = settings_generation();
    if (gen == __atomic_load_n(&g_cfg_gen, __ATOMIC_ACQUIRE)) return;
    plat_mutex_lock(&g_lock);
    DiagCfg c;
    memset(&c, 0, sizeof c);
    c.gpu_passes = on_off(settings_get("diag_gpu_passes", "off"), 0);
    c.skip_markers = on_off(settings_get("diag_skip_markers", "off"), 0);
    const char *astc = settings_get("diag_astc", "auto");
    c.astc = !strcmp(astc, "cpu") ? 1 : !strcmp(astc, "off") ? 2 : 0;
    c.capture_passes = on_off(settings_get("diag_capture_passes", "on"), 1);
    c.capture_data = on_off(settings_get("diag_capture_data", "on"), 1);
    c.nan_guard = on_off(settings_get("diag_nan_guard", "on"), 1);
    c.race = on_off(settings_get("diag_race", "off"), 0);
    c.hide_pass = settings_get_int("diag_hide_pass", 0);
    c.hide_fs = settings_get_int("diag_hide_fs", 0);
    const char *hs = settings_get("diag_hide_shader", "");
    for (const char *p = hs; *p && c.nhide_shader < 8;) {
        while (*p == ',' || *p == ' ') p++;
        int k = 0;
        char *d = c.hide_shader[c.nhide_shader];
        while (*p && *p != ',' && *p != ' ' && k < 16) {
            char ch = *p++;
            d[k++] = (char)(ch >= 'A' && ch <= 'F' ? ch - 'A' + 'a' : ch);
        }
        d[k] = 0;
        while (*p && *p != ',') p++;
        if (k) c.nhide_shader++;
    }
    const char *lw = settings_get("diag_long_wait_ms", "2000");
    g_long_wait_ms = !strcmp(lw, "off") ? 0 : atoi(lw);
    g_freeze_on = on_off(settings_get("diag_freeze_report", "on"), 1);
    g_freeze_s = settings_get_int("diag_freeze_seconds", 10);
    if (g_freeze_s < 3) g_freeze_s = 3;
    g_profile_s = settings_get_int("diag_profile_seconds", 10);
    if (g_profile_s < 1) g_profile_s = 1;
    if (g_profile_s > 120) g_profile_s = 120;
    const char *cb = settings_get("diag_capture_combo", "touchpad_r3");
    g_combo = !strcmp(cb, "off") ? 0 : !strcmp(cb, "l1_r1_r3") ? (uint64_t)(PAD_L | PAD_R | PAD_STICK_R)
                                                               : (uint64_t)(PAD_MINUS | PAD_STICK_R);
    g_cfg = c;
    __atomic_store_n(&g_cfg_gen, gen, __ATOMIC_RELEASE);
    plat_mutex_unlock(&g_lock);
}

const DiagCfg *diag_cfg(void) {
    cfg_load();
    return &g_cfg;
}

// ---------------------------------------------------------------- weak defaults of the graphics side
__attribute__((weak)) int diag_gfx_capture_arm(const char *dir, int index) { (void)dir, (void)index; return 0; }
__attribute__((weak)) int diag_gfx_replay(const char *dir) {
    rt_log("diag: replay needs the graphics build (ffrs_live_gfx): %s", dir);
    return 2;
}
__attribute__((weak)) int diag_gfx_text(char *buf, size_t n) { if (n) buf[0] = 0; return 0; }
__attribute__((weak)) void diag_gfx_row(const char *key, char *buf, size_t n) { snprintf(buf, n, "%s", settings_get(key, "0")); }
int diag_gpu_text(char *buf, size_t n) { return diag_gfx_text(buf, n); }
void diag_row_value(const char *key, char *buf, size_t n) {
    if (!strcmp(key, "diag_hide_pass") || !strcmp(key, "diag_hide_fs")) diag_gfx_row(key, buf, n);
    else snprintf(buf, n, "%s", settings_get(key, ""));
}

// ---------------------------------------------------------------- frame capture (request side)
static int g_capture_index;
void diag_capture_request(void) {
    if (g_busy_capture) {
        status_set("Capture %d is still being written", g_capture_index);
        return;
    }
    char dir[256];
    snprintf(dir, sizeof dir, "%s/diag", diag_data_dir());
    plat_mkdir_p(dir);
    int idx = next_index(dir, "capture_");
    snprintf(dir, sizeof dir, "%s/diag/capture_%03d", diag_data_dir(), idx);
    if (!plat_mkdir_p(dir) && plat_exists(dir) != 2) {
        status_set("Capture: cannot make %s", dir);
        return;
    }
    g_capture_index = idx;
    g_busy_capture = 1;
    if (!diag_gfx_capture_arm(dir, idx)) {
        g_busy_capture = 0;
        status_set("Capture needs the graphics layer (this runtime has none)");
        return;
    }
    status_set("Capture %d: waiting for the next frame...", idx);
}

void diag_capture_done(int index, const char *dir, uint64_t bytes, const char *summary) {
    g_busy_capture = 0;
    if (!dir) status_set("Capture %d failed: %s", index, summary ? summary : "?");
    else status_set("Capture %d saved: %s, %.0f MiB%s%s", index, dir, bytes / 1048576.0, summary && *summary ? "; " : "",
                    summary ? summary : "");
}

// ---------------------------------------------------------------- pad shortcut (hid sampling thread)
void diag_pad(HostPad *pad) {
    static uint64_t latched;
    static int script_prev;
    cfg_load();
    int script = (pad->buttons & PAD_DIAG_CAPTURE) != 0;
    pad->buttons &= ~PAD_DIAG_CAPTURE;
    if (script && !script_prev) diag_capture_request();
    script_prev = script;
    // Trigger once on the chord edge so short attack effects can be captured.
    // Consume both buttons through release, including a trailing touchpad click.
    if (latched) {
        uint64_t held = pad->buttons & latched;
        pad->buttons &= ~latched;
        if (!held) latched = 0;
    } else if (g_combo && (pad->buttons & g_combo) == g_combo) {
        latched = g_combo;
        pad->buttons &= ~latched;
        diag_capture_request();
    }
}

// ---------------------------------------------------------------- frame times and the freeze watchdog
#define FT_N 240
static float g_ft[FT_N];
static uint64_t g_ft_n, g_last_present, g_presents;

void diag_present(void) {
    uint64_t now = plat_now_ns();
    plat_mutex_lock(&g_lock);
    if (g_last_present) g_ft[g_ft_n++ % FT_N] = (float)((now - g_last_present) / 1e6);
    g_last_present = now;
    g_presents++;
    plat_mutex_unlock(&g_lock);
}

int diag_frame_times(float *ms, int max) {
    plat_mutex_lock(&g_lock);
    int n = g_ft_n < FT_N ? (int)g_ft_n : FT_N;
    if (n > max) n = max;
    for (int i = 0; i < n; i++) ms[i] = g_ft[(g_ft_n - (uint64_t)n + (uint64_t)i) % FT_N];
    plat_mutex_unlock(&g_lock);
    return n;
}

// ---- per-thread records (profiler registration, last SVC): a fixed table any thread may read
#define DT_MAX 256
typedef struct {
    volatile int used;
    uint64_t guest_id;           // kern_thread_id
    uint32_t os_tid;             // plat_thread_id
    volatile uint32_t svc;       // last SVC number (0x18 WaitSynchronization, ...)
    volatile uint64_t svc_pc, svc_t;
    void *pt;                    // the profiler's thread handle (pthread_t)
} DiagThread;
static DiagThread g_thr[DT_MAX];
static _Thread_local int t_slot = -1;

void diag_thread_begin(void) {
    for (int i = 0; i < DT_MAX; i++) {
        int z = 0;
        if (!g_thr[i].used && __atomic_compare_exchange_n(&g_thr[i].used, &z, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            g_thr[i].guest_id = kern_thread_id();
            g_thr[i].os_tid = plat_thread_id();
            g_thr[i].svc = 0, g_thr[i].svc_pc = 0, g_thr[i].svc_t = 0;
            void *diag_prof_self(void);
            g_thr[i].pt = diag_prof_self();
            t_slot = i;
            __atomic_store_n(&g_thr[i].used, 1, __ATOMIC_RELEASE);
            return;
        }
    }
}

void diag_thread_end(void) {
    if (t_slot >= 0) __atomic_store_n(&g_thr[t_slot].used, 0, __ATOMIC_RELEASE);
    t_slot = -1;
}

void diag_svc(uint32_t imm, uint64_t pc) {
    int s = t_slot;
    if (s < 0) {
        diag_thread_begin();   // the guest main thread and threads made before diag_init
        s = t_slot;
        if (s < 0) return;
    }
    g_thr[s].svc = imm;
    g_thr[s].svc_pc = pc;
    g_thr[s].svc_t = plat_now_ns();
}

// ---- long waits (kernel.c block, holding the kernel lock: log only)
void diag_wait_done(uint64_t thread_id, int prio, int kind, uint64_t addr, uint64_t key, uint64_t ns, uint64_t lr) {
    int ms = g_long_wait_ms;
    if (!ms || ns < (uint64_t)ms * 1000000ull) return;
    static const char *const kinds[] = {"?", "lock", "condition variable", "address", "WaitSynchronization"};
    char d[200];
    rt_log("diag: long wait: thread #%llx (prio %d) waited %.2f s on a %s at %#llx%s%s, caller %s", (unsigned long long)thread_id,
           prio, ns / 1e9, kinds[kind >= 0 && kind <= 4 ? kind : 0], (unsigned long long)addr, key ? " key " : "",
           key ? "set" : "", ldr_describe(lr, d, sizeof d));
}

// ---- the thread report (hang.log): kernel.c's per-thread lines and each thread's last SVC and host pc
int kern_threads_report(void (*line)(void *ctx, const char *s), void *ctx);   // kernel.c
int diag_prof_snapshot(uint64_t *pcs, int max);                               // below: one host pc per slot
static void hang_line(void *ctx, const char *s) {
    PlatFile *f = ctx;
    int64_t at = plat_file_size(f);
    size_t n = strlen(s);
    plat_pwrite(f, s, n, (uint64_t)(at < 0 ? 0 : at));
    plat_pwrite(f, "\n", 1, (uint64_t)(at < 0 ? 0 : at) + n);
}
static void describe_pc(uint64_t pc, char *buf, int n);
// Each registered thread's last SVC (and, where pcs is given, the host pc it was at)
static void svc_lines(void (*line)(void *ctx, const char *s), void *ctx, const uint64_t *pcs) {
    char b[600];
    uint64_t now = plat_now_ns();
    line(ctx, pcs ? "-- every registered thread: last SVC, host pc now" : "-- every registered guest thread: last SVC");
    for (int i = 0; i < DT_MAX; i++) {
        if (g_thr[i].used != 1) continue;
        char at[200] = "", hp[220] = "";
        if (g_thr[i].svc_pc) ldr_describe(g_thr[i].svc_pc, at, sizeof at);
        if (pcs && pcs[i]) describe_pc(pcs[i], hp, sizeof hp);
        snprintf(b, sizeof b, "thread #%llx (os %u): last svc %#x %.2f s ago at %s%s%s", (unsigned long long)g_thr[i].guest_id,
                 g_thr[i].os_tid, g_thr[i].svc, g_thr[i].svc_t ? (now - g_thr[i].svc_t) / 1e9 : -1.0, at[0] ? at : "-",
                 pcs ? "; host pc " : "", pcs ? (hp[0] ? hp : "(not sampled)") : "");
        line(ctx, b);
    }
}

#if defined(FF_PS4)
#include <stdbool.h>
#include <unistd.h>
// ps4-kit (ps4_kit_diag.h), weak: the thread dump (every watched thread's pc and return addresses; it calls
// ps4_hang_guest_threads below at its end, in crash.log too) and the burst profiler.
extern void ps4_dump_thread_stacks(const char *path, const char *reason) __attribute__((weak));
extern bool ps4_profile_start(double seconds, const char *reason) __attribute__((weak));
extern void ps4_profile_set_enabled(int on) __attribute__((weak));
extern int ps4_profile_running(void) __attribute__((weak));
static void fd_line(void *ctx, const char *s) {
    int fd = *(int *)ctx;
    write(fd, s, strlen(s));
    write(fd, "\n", 1);
}
// The kit's hook at the end of every thread dump (hang.log, crash.log): the guest threads
void ps4_hang_guest_threads(int fd);
void ps4_hang_guest_threads(int fd) {
    fd_line(&fd, "-- guest threads (FF Resonance kernel): state, wait, guest lr and frame chain");
    kern_threads_report(fd_line, &fd);
    svc_lines(fd_line, &fd, NULL);
}
// The kit's burst profiler names threads with this: guest threads get their guest id and last SVC
const char *ps4_profile_thread_description(int tid);
const char *ps4_profile_thread_description(int tid) {
    static char b[64];
    for (int i = 0; i < DT_MAX; i++)
        if (g_thr[i].used == 1 && g_thr[i].os_tid == (uint32_t)tid) {
            snprintf(b, sizeof b, "guest #%llx", (unsigned long long)g_thr[i].guest_id);
            return b;
        }
    return NULL;
}
#endif

static void thread_report(const char *why) {
    char path[256];
    snprintf(path, sizeof path, "%s/hang.log", diag_data_dir());
    PlatFile *f = plat_open(path, 1);   // (appended: earlier reports stay)
    if (!f) {
        rt_log("diag: cannot write %s", path);
        return;
    }
    char b[512];
    uint64_t now = plat_now_ns();
    snprintf(b, sizeof b, "==== %s at %.1f s (last present %.1f s ago, %llu presents) ====", why, now / 1e9,
             g_last_present ? (now - g_last_present) / 1e9 : -1.0, (unsigned long long)g_presents);
    hang_line(f, b);
#if defined(FF_PS4)
    if (ps4_dump_thread_stacks) {   // the kit's dump: host stacks of every thread, then ps4_hang_guest_threads
        plat_close(f);
        ps4_dump_thread_stacks(path, why);
        rt_log("diag: %s: thread report written to %s", why, path);
        return;
    }
    kern_threads_report(hang_line, f);
    svc_lines(hang_line, f, NULL);
#else
    kern_threads_report(hang_line, f);
    static uint64_t pcs[DT_MAX];   // where each thread's host code is now (a signal each)
    int got = diag_prof_snapshot(pcs, DT_MAX);
    svc_lines(hang_line, f, got ? pcs : NULL);
#endif
    hang_line(f, "");
    plat_close(f);
    rt_log("diag: %s: thread report written to %s", why, path);
}

void diag_freeze_report_now(void) {
    thread_report("thread report on request");
    char path[256];
    snprintf(path, sizeof path, "%s/hang.log", diag_data_dir());
    status_set("Thread report written to %s", path);
}

static void watchdog(void *arg) {
    (void)arg;
    plat_thread_name("diag watchdog");
    int reported = 0;
    for (;;) {
        plat_sleep_ns(500000000ull);
        cfg_load();
        uint64_t last = __atomic_load_n(&g_last_present, __ATOMIC_RELAXED), now = plat_now_ns();
        if (!last || !g_freeze_on || g_busy_capture) {   // (a capture stalls the frame on purpose)
            reported = 0;
            continue;
        }
        uint64_t idle = now - last;
        if (idle < (uint64_t)g_freeze_s * 1000000000ull) {
            reported = 0;
            continue;
        }
        if (reported == 0 || (reported == 1 && idle >= (uint64_t)g_freeze_s * 3000000000ull)) {
            char why[96];
            snprintf(why, sizeof why, "freeze: no frame for %.0f s", idle / 1e9);
            thread_report(why);
            reported++;
        }
    }
}

// ---------------------------------------------------------------- CPU sampling profiler
// Every registered thread gets SIGPROF every 10 ms; its handler stores the interrupted host pc. Linux: tgkill through
// pthread_kill; PS4: as ps4-kit's burst profiler (ps4_profile.cpp, measured on hardware): libthr's pthread_kill, the
// handler set through the libc's sigaction with FreeBSD's flag values, rip at ucontext+0x40 [20]. Signal 27 (SIGPROF:
// the kit's 1 kHz sampler, which this port never starts; its burst profiler has 26). As the kit warns, a thread
// interrupted inside a GPU wait may stall: the profile is on request only and lasts a few seconds.
// The report groups pcs by function: the lifted game code to its guest function (f_<address> symbols on Linux, the
// lifted library's table on the PS4), the runtime's own code by symbol (Linux) or ELF offset (PS4, for
// llvm-symbolizer). A thread inside a system call shows as "system" with its last SVC.
#include <pthread.h>
#include <signal.h>
#if defined(FF_PS4)
#define DIAG_SIGPROF 27
#else
#include <ucontext.h>
#define DIAG_SIGPROF SIGPROF
#endif

typedef struct { uint16_t slot; uint16_t svc; uint32_t pad; uint64_t pc; } Sample;
static Sample *g_samples;
static volatile uint32_t g_nsamples, g_capsamples;
static volatile int g_sampling;           // 1: the handler appends to g_samples; 2: snapshot mode (g_snap)
static uint64_t *volatile g_snap;

void *diag_prof_self(void) { return (void *)(uintptr_t)pthread_self(); }

static void on_prof(int sig, void *info, void *ctx) {
    (void)sig, (void)info;
    uint64_t pc;
#if defined(FF_PS4)
    pc = ((const uint64_t *)((const char *)ctx + 0x40))[20];   // mcontext rip (platform_ps4.c MCONTEXT, R_RIP)
#else
    pc = (uint64_t)((ucontext_t *)ctx)->uc_mcontext.gregs[REG_RIP];
#endif
    int s = t_slot;
    if (s < 0) return;
    if (g_sampling == 2) {
        uint64_t *snap = g_snap;
        if (snap) snap[s] = pc;
        return;
    }
    uint32_t i = __atomic_fetch_add(&g_nsamples, 1, __ATOMIC_RELAXED);
    if (i < g_capsamples) g_samples[i] = (Sample){(uint16_t)s, (uint16_t)g_thr[s].svc, 0, pc};
}

static int g_prof_ok = -1;   // the handler is installed and threads can be signalled
static int prof_install(void) {
    if (g_prof_ok >= 0) return g_prof_ok;
#if defined(FF_PS4)
    struct sigaction a;
    memset(&a, 0, sizeof a);
    void (*h)(int, void *, void *) = on_prof;
    memcpy(&a, &h, sizeof h);              // (the handler union's member names differ between headers)
    a.sa_flags = 0x40 | 0x2 | 0x1;         // FreeBSD SA_SIGINFO | SA_RESTART | SA_ONSTACK (the kit's signal stacks)
    sigemptyset(&a.sa_mask);
    g_prof_ok = sigaction(DIAG_SIGPROF, &a, NULL) == 0;
#else
    struct sigaction a;
    memset(&a, 0, sizeof a);
    a.sa_sigaction = (void (*)(int, siginfo_t *, void *))(void *)on_prof;
    a.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&a.sa_mask);
    g_prof_ok = sigaction(DIAG_SIGPROF, &a, NULL) == 0;
#endif
    if (!g_prof_ok) rt_log("diag: cannot install the profiler's signal handler: the profiler records the last SVCs only");
    return g_prof_ok;
}

static void signal_all(void) {
    for (int i = 0; i < DT_MAX; i++)
        if (g_thr[i].used == 1 && g_thr[i].pt) pthread_kill((pthread_t)(uintptr_t)g_thr[i].pt, DIAG_SIGPROF);
}

// One pc per registered thread now (hang.log); 0 when signals cannot be used or a profile runs.
int diag_prof_snapshot(uint64_t *pcs, int max) {
    if (max < DT_MAX || !prof_install() || g_sampling) return 0;
    memset(pcs, 0, sizeof *pcs * DT_MAX);
    g_snap = pcs;
    g_sampling = 2;
    signal_all();
    plat_sleep_ns(50000000ull);   // the handlers run when their threads next get the CPU
    g_sampling = 0;
    g_snap = NULL;
    return 1;
}

// ---- symbols
// Linux: the FUNC symbols of our own executable (.symtab of /proc/self/exe), sorted; lifted functions are f_<guest>.
// PS4: the lifted library's own table (full_library.c ffrl_describe_host_pc) and the eboot's code as crash.log has
// it ("elf 0x..": from __text_start of the OpenOrbis link.x, to __eh_frame_start).
extern int ffrl_describe_host_pc(uint64_t pc, char *buf, int n) __attribute__((weak));
#if defined(FF_PS4)
extern char __text_start[] __attribute__((weak));
extern char __eh_frame_start[] __attribute__((weak));
#endif
typedef struct { uint64_t a, n; const char *name; } Sym;
static Sym *g_sym;
static int g_nsym;
static char *g_symstr;
static int sym_cmp(const void *x, const void *y) {
    const Sym *a = x, *b = y;
    return a->a < b->a ? -1 : a->a > b->a;
}
static void syms_load(void) {
#if !defined(FF_PS4)
    static int tried;
    if (tried++) return;
    PlatFile *f = plat_open("/proc/self/exe", 0);
    if (!f) return;
    int64_t size = plat_file_size(f);
    uint8_t eh[64];
    if (size < 64 || plat_pread(f, eh, 64, 0) != 64 || memcmp(eh, "\177ELF\2", 5)) { plat_close(f); return; }
    uint64_t shoff, shentsize, shnum;
    memcpy(&shoff, eh + 0x28, 8);
    shentsize = *(uint16_t *)(eh + 0x3a), shnum = *(uint16_t *)(eh + 0x3c);
    uint8_t *sh = malloc(shentsize * shnum);
    if (!sh || plat_pread(f, sh, shentsize * shnum, shoff) != (int64_t)(shentsize * shnum)) { free(sh); plat_close(f); return; }
    for (uint64_t i = 0; i < shnum; i++) {
        const uint8_t *s = sh + i * shentsize;
        if (*(const uint32_t *)(s + 4) != 2) continue;   // SHT_SYMTAB
        uint64_t off, sz, link = *(const uint32_t *)(s + 0x28), ent;
        memcpy(&off, s + 0x18, 8), memcpy(&sz, s + 0x20, 8), memcpy(&ent, s + 0x38, 8);
        const uint8_t *ls = sh + link * shentsize;
        uint64_t soff, ssz;
        memcpy(&soff, ls + 0x18, 8), memcpy(&ssz, ls + 0x20, 8);
        uint8_t *syms = malloc(sz);
        g_symstr = malloc(ssz + 1);
        if (!syms || !g_symstr || plat_pread(f, syms, sz, off) != (int64_t)sz || plat_pread(f, g_symstr, ssz, soff) != (int64_t)ssz) {
            free(syms);
            break;
        }
        g_symstr[ssz] = 0;
        uint64_t n = ent ? sz / ent : 0;
        g_sym = malloc(sizeof *g_sym * (n ? n : 1));
        for (uint64_t k = 0; k < n; k++) {
            const uint8_t *e = syms + k * ent;
            uint32_t name = *(const uint32_t *)e;
            uint8_t info = e[4];
            uint64_t v, z;
            memcpy(&v, e + 8, 8), memcpy(&z, e + 16, 8);
            if ((info & 0xf) != 2 || !v || name >= ssz) continue;   // STT_FUNC
            g_sym[g_nsym++] = (Sym){v, z, g_symstr + name};
        }
        free(syms);
        break;
    }
    free(sh);
    plat_close(f);
    qsort(g_sym, (size_t)g_nsym, sizeof *g_sym, sym_cmp);
    // load bias (PIE): our own diag_init's address against its symbol
    uint64_t bias = 0;
    for (int i = 0; i < g_nsym; i++)
        if (!strcmp(g_sym[i].name, "diag_init")) { bias = (uint64_t)(uintptr_t)&diag_init - g_sym[i].a; break; }
    for (int i = 0; i < g_nsym; i++) g_sym[i].a += bias;
#endif
}
static const Sym *sym_find(uint64_t pc) {
    int lo = 0, hi = g_nsym;
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (g_sym[m].a <= pc) lo = m + 1;
        else hi = m;
    }
    if (lo == 0) return NULL;
    const Sym *s = &g_sym[lo - 1];
    return pc - s->a < (s->n ? s->n : 0x10000) ? s : NULL;
}

// The function of a host pc: "game <guest description>" for the lifted code, "rt <symbol>" or "eboot elf+0x.." for the
// runtime, "system" for code outside both (libkernel, the driver).
static void describe_pc(uint64_t pc, char *buf, int n) {
    char d[200];
    if (ffrl_describe_host_pc && ffrl_describe_host_pc(pc, d, sizeof d)) {
        const char *g = strstr(d, "lift of guest ");
        snprintf(buf, (size_t)n, "game %s", g ? g + 14 : d);
        return;
    }
    syms_load();
    const Sym *s = g_nsym ? sym_find(pc) : NULL;
    if (s) {
        if (s->name[0] == 'f' && s->name[1] == '_') {
            uint64_t ga = strtoull(s->name + 2, NULL, 16);
            snprintf(buf, (size_t)n, "game %s", ga ? ldr_describe(ga, d, sizeof d) : s->name);
        } else snprintf(buf, (size_t)n, "rt %s", s->name);
        return;
    }
#if defined(FF_PS4)
    uint64_t ts = (uint64_t)(uintptr_t)__text_start, te = (uint64_t)(uintptr_t)__eh_frame_start;
    if (ts && te > ts && pc >= ts && pc < te) {
        snprintf(buf, (size_t)n, "eboot elf %#llx", (unsigned long long)(pc - ts));
        return;
    }
    if (pc >= 0x800000000ull && pc < 0x1000000000ull) {   // Sony's modules (libkernel, the GPU driver's libraries)
        const uint8_t *c = (const uint8_t *)(uintptr_t)pc;   // (their code is readable) on or after a `syscall`: a wait
        int wait = ((pc & 0xfff) >= 2 && c[-2] == 0x0f && c[-1] == 0x05) || ((pc & 0xfff) <= 0xffe && c[0] == 0x0f && c[1] == 0x05);
        snprintf(buf, (size_t)n, wait ? "system: waiting in a system call" : "system: a system module's code");
        return;
    }
#endif
    snprintf(buf, (size_t)n, "system");
}

typedef struct { char name[160]; uint32_t n; } Agg;
static int agg_cmp(const void *x, const void *y) {
    const Agg *a = x, *b = y;
    return a->n < b->n ? 1 : a->n > b->n ? -1 : 0;
}
static int pc_cmp(const void *x, const void *y) {
    const Sample *a = x, *b = y;
    return a->pc < b->pc ? -1 : a->pc > b->pc;
}

// Adds n samples under name to the table (linear: a report has a few thousand distinct functions at most)
static int agg_add(Agg **t, int *nt, int *cap, const char *name, uint32_t n) {
    for (int i = 0; i < *nt; i++)
        if (!strcmp((*t)[i].name, name)) { (*t)[i].n += n; return i; }
    if (*nt == *cap) *t = realloc(*t, sizeof **t * (size_t)(*cap = *cap ? *cap * 2 : 256));
    snprintf((*t)[*nt].name, sizeof (*t)[*nt].name, "%s", name);
    (*t)[*nt].n = n;
    return (*nt)++;
}

static void profile_thread(void *arg) {
    int seconds = (int)(intptr_t)arg;
    plat_thread_name("diag profiler");
    int idx;
    char dir[256], path[300];
    snprintf(dir, sizeof dir, "%s/profiles", diag_data_dir());
    plat_mkdir_p(dir);
    idx = next_index(dir, "profile_");
    snprintf(path, sizeof path, "%s/profile_%03d.txt", dir, idx);
    int sig = prof_install();
    uint64_t period = 10000000ull;   // 10 ms per round
    uint32_t cap = (uint32_t)((uint64_t)seconds * 100 * 64 + 4096);
    g_samples = calloc(cap, sizeof *g_samples);
    if (!g_samples) {
        status_set("Profile: out of memory");
        g_busy_profile = 0;
        return;
    }
    g_capsamples = cap;
    g_nsamples = 0;
    // SVC census for the threads that cannot be signalled (and for every thread: where it waits)
    uint32_t svc_rounds[DT_MAX] = {0}, svc_hits[DT_MAX][4] = {{0}};
    uint32_t svc_code[DT_MAX][4] = {{0}};
    g_sampling = 1;
    uint64_t t0 = plat_now_ns(), rounds = 0;
    while (plat_now_ns() - t0 < (uint64_t)seconds * 1000000000ull) {
        if (sig) signal_all();
        for (int i = 0; i < DT_MAX; i++) {
            if (g_thr[i].used != 1) continue;
            svc_rounds[i]++;
            uint32_t s = g_thr[i].svc;
            for (int k = 0; k < 4; k++)
                if (svc_code[i][k] == s || !svc_hits[i][k]) { svc_code[i][k] = s, svc_hits[i][k]++; break; }
        }
        rounds++;
        uint64_t next = t0 + rounds * period, now = plat_now_ns();
        if (next > now) plat_sleep_ns(next - now);
    }
    g_sampling = 0;
    plat_sleep_ns(20000000ull);   // late handlers
    uint32_t n = g_nsamples < cap ? g_nsamples : cap;
    double secs = (plat_now_ns() - t0) / 1e9;
    // aggregate: sort by pc, describe each distinct pc once (the lifted library's lookup is a scan)
    qsort(g_samples, n, sizeof *g_samples, pc_cmp);
    Agg *all = NULL, *per = NULL;
    int nall = 0, capall = 0, nper = 0, capper = 0;
    uint32_t per_thread[DT_MAX] = {0};
    char d[200], key[200];
    for (uint32_t i = 0; i < n;) {
        uint32_t j = i;
        while (j < n && g_samples[j].pc == g_samples[i].pc) j++;
        describe_pc(g_samples[i].pc, d, sizeof d);
        agg_add(&all, &nall, &capall, d, j - i);
        for (uint32_t k = i; k < j; k++) {
            per_thread[g_samples[k].slot]++;
            snprintf(key, sizeof key, "%03u %s", g_samples[k].slot, d);
            agg_add(&per, &nper, &capper, key, 1);
        }
        i = j;
    }
    qsort(all, (size_t)nall, sizeof *all, agg_cmp);
    qsort(per, (size_t)nper, sizeof *per, agg_cmp);
    PlatFile *f = plat_open(path, 1);
    if (!f) {
        status_set("Profile: cannot write %s", path);
        free(g_samples), g_samples = NULL;
        free(all), free(per);
        g_busy_profile = 0;
        return;
    }
    size_t bcap = 1 << 20, bn = 0;
    char *b = malloc(bcap);
#define OUT(...) do { if (bn + 512 > bcap) b = realloc(b, bcap *= 2); bn += (size_t)snprintf(b + bn, bcap - bn, __VA_ARGS__); } while (0)
    OUT("FF Resonance CPU profile %d: %.1f s, %u samples (%s), %llu rounds of 10 ms\n", idx, secs, n,
        sig ? "host pc by SIGPROF" : "no signals here: SVC census only", (unsigned long long)rounds);
    OUT("Lines: share of all samples, samples, function. 'game X' = lifted game code of guest function X; 'rt X' = the "
        "runtime; 'system' = libkernel / the driver / a system call (see the thread's SVCs below);\n'eboot elf+0x..' = "
        "runtime code of the PS4 eboot: llvm-symbolizer --obj=build/live-ps4/v<version>/ffrl_live-gfx.elf 0x...\n\n");
    OUT("== top functions, all threads\n");
    for (int i = 0; i < nall && i < 60; i++) OUT("%6.2f%% %7u  %s\n", n ? all[i].n * 100.0 / n : 0, all[i].n, all[i].name);
    OUT("\n== per thread (samples; share of that thread's samples)\n");
    for (int s = 0; s < DT_MAX; s++) {
        if (!per_thread[s] && !svc_rounds[s]) continue;
        OUT("-- thread #%llx (os %u): %u samples = %.0f%% of a core busy or waiting in its own code", (unsigned long long)g_thr[s].guest_id,
            g_thr[s].os_tid, per_thread[s], rounds ? per_thread[s] * 100.0 / (double)rounds : 0);
        OUT("; last SVC census:");
        for (int k = 0; k < 4; k++)
            if (svc_hits[s][k]) OUT(" %#x %.0f%%", svc_code[s][k], svc_rounds[s] ? svc_hits[s][k] * 100.0 / svc_rounds[s] : 0);
        OUT("\n");
        int shown = 0;
        char pre[8];
        snprintf(pre, sizeof pre, "%03u ", s);
        for (int i = 0; i < nper && shown < 15; i++)
            if (!strncmp(per[i].name, pre, 4)) {
                OUT("   %6.2f%% %6u  %s\n", per_thread[s] ? per[i].n * 100.0 / per_thread[s] : 0, per[i].n, per[i].name + 4);
                shown++;
            }
    }
#undef OUT
    plat_pwrite(f, b, bn, 0);
    plat_close(f);
    free(b);
    free(all), free(per);
    free(g_samples), g_samples = NULL;
    g_busy_profile = 0;
    status_set("Profile %d saved: %s (%.0f s, %u samples)", idx, path, secs, n);
}

void diag_profile_start(int seconds) {
    cfg_load();
    if (seconds <= 0) seconds = g_profile_s;
    if (g_busy_profile) {
        status_set("A profile is already being recorded");
        return;
    }
    g_busy_profile = 1;
    status_set("Recording a CPU profile for %d s...", seconds);
    if (!plat_thread_start(profile_thread, (void *)(intptr_t)seconds, "diag profiler", 1 << 20)) {
        g_busy_profile = 0;
        status_set("Profile: cannot start its thread");
    }
}

// ---------------------------------------------------------------- start, replay mode
static uint64_t g_t0;
static void capture_at(void *p) {
    double s = *(const double *)p;
    while ((plat_now_ns() - g_t0) / 1e9 < s) plat_sleep_ns(100000000ull);
    diag_capture_request();
}
static void profile_at(void *p) {
    const double *s = p;
    while ((plat_now_ns() - g_t0) / 1e9 < s[0]) plat_sleep_ns(100000000ull);
    diag_profile_start((int)s[1]);
}

void diag_init(void) {
    static int done;
    if (done++) return;
    g_t0 = plat_now_ns();
    cfg_load();
    diag_thread_begin();   // the booting thread (the guest main thread later registers itself at its first SVC)
    if (!plat_thread_start(watchdog, NULL, "diag watchdog", 1 << 20)) rt_log("diag: cannot start the watchdog");
    rt_log("diag: data in %s; capture shortcut %s (press together), freeze report %s after %d s, long waits %d ms, GPU pass "
           "timing %s", diag_data_dir(), g_combo == (uint64_t)(PAD_MINUS | PAD_STICK_R) ? "touchpad + R3"
                                         : g_combo ? "L1 + R1 + R3" : "off",
           g_freeze_on ? "on" : "off", g_freeze_s, g_long_wait_ms, g_cfg.gpu_passes ? "on" : "off");
    // FF_DIAG_CAPTURE_AT=<seconds>: a capture that many seconds after the start (Linux tests, the PS4's env.txt)
    const char *at = plat_getenv("FF_DIAG_CAPTURE_AT");
    if (at && *at) {
        static double secs;
        secs = atof(at);
        plat_thread_start(capture_at, &secs, "diag capture timer", 1 << 20);
    }
    const char *pa = plat_getenv("FF_DIAG_PROFILE_AT");   // <seconds>[,<length>]
    if (pa && *pa) {
        static double ps[2];
        ps[0] = atof(pa);
        const char *c = strchr(pa, ',');
        ps[1] = c ? atof(c + 1) : 0;
        plat_thread_start(profile_at, ps, "diag profile timer", 1 << 20);
    }
}

int diag_replay_requested(void) {
    const char *e = plat_getenv("FF_DIAG_REPLAY");
    return e && *e;
}

int diag_replay_main(void) {
    const char *dir = plat_getenv("FF_DIAG_REPLAY");
    settings_load();   // (the inspector's settings: diag_hide_*, diag_skip_markers apply to the replay too)
    rt_log("diag: replaying the capture in %s", dir);
    return diag_gfx_replay(dir);
}
