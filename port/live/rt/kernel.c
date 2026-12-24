// Threads and synchronization of the Horizon kernel. Adapted from TotK Recomp runtime/kernel.c (MIT; itself from
// MacNativeGames games/totk/runtime/threads.c @ b75be8c, d2r-mobile dm/host/thread.c @ 53e7c5b and LAS Recomp
// runtime/kernel.c @ da35b83, all MIT). Kept: one host thread per guest thread, one global lock G with a condition
// variable per thread, Horizon's wake order (priority, then first come), the lock/condvar/arbiter/event semantics.
// Dropped for this first live runtime: virtual cores and preemption, fibers, scheduler accounting.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "rt.h"
#include "diag/diag.h"   // diag: thread registration, long waits, the thread report

#define R_OK 0u
#define R_TIMEOUT KERN_R_TIMEOUT
#define R_CANCELLED KERN_R_CANCELLED
#define R_BAD_HANDLE KERN_R_BAD_HANDLE
#define R_BAD_STATE KERN_R_BAD_STATE
#define R_INVALID_ENUM 0xF001u
#define WAITERS_BIT 0x40000000u
#define H_CUR_THREAD 0xFFFF8000u
#define H_CUR_PROCESS 0xFFFF8001u

#define MAX_H 8192
#define HOST_STACK (256ull << 20)   // every guest BL is a host call: deep recursion needs a deep host stack
#define TLR_SIZE 0x200
#define THREAD_OBJ_SIZE 0x400       // placeholder "current thread object" at TLR+0x1F8 until nn::os sets its own
#define TLS_SIZE 0x2000

enum { O_FREE, O_THREAD, O_EVENT_R, O_EVENT_W, O_SESSION = KERN_SESSION, O_TMEM = KERN_TMEM, O_SHMEM = KERN_SHMEM,
       O_PROCESS };
enum { W_NONE, W_LOCK, W_CONDVAR, W_ADDRESS, W_SYNC };

typedef struct Event { int signaled, refs; } Event;

struct RtThread {
    uint32_t handle;
    uint64_t id;
    Cpu *cpu;
    uint64_t entry, arg, stack_top;
    int prio, core;
    uint64_t mask;
    int started, exited, closed, cancel, is_main;
    PlatCond cv;
    int wkind, woke;
    uint64_t waddr, wkey;
    uint32_t wtag, wres;
    uint64_t wseq;
    RtThread *next, *all;
    uint64_t wait_ns, born_ns;   // time blocked in waits and sleeps, creation time (gfx/perf_stats.c: busy share)
    uint64_t cpu_ns;             // the thread's CPU time when it last sampled it (kern_cpu_sample)
    uint64_t wait_t0;            // diag: when the current wait began (0: not waiting)
    uint64_t big_wait, big_lr[6];   // the longest wait since kern_long_waits_reset and its guest callers (the "gap:" line)
    int big_kind;
    uint8_t *tlr, *tls;
    PlatJmp exit_jmp;
    PlatThread *host;
};

static PlatMutex G;
static struct { int type; void *obj; } g_h[MAX_H];
static _Thread_local RtThread *tcur;
static RtThread *g_all, *g_wait, *g_main;
static uint64_t g_next_id = 0x51, g_wseq, g_created;
static uint64_t g_main_stack, g_main_stack_size;
static int g_ready;

static void kinit(void) {
    if (!g_ready) {
        plat_mutex_init(&G);
        g_ready = 1;
    }
}
static void lock(void) { plat_mutex_lock(&G); }
static void unlock(void) { plat_mutex_unlock(&G); }

uint64_t kern_now_ns(void) { return plat_now_ns(); }

// ---- handles (holding G)
static uint32_t h_new(int type, void *obj) {
    for (int i = 1; i < MAX_H; i++)
        if (!g_h[i].type) {
            g_h[i].type = type;
            g_h[i].obj = obj;
            return 0x1000 + i;
        }
    rt_fatal("kernel: handle table full (%d handles)", MAX_H);
}

static void *h_peek(uint32_t h, int type) {
    if (h == H_CUR_THREAD && type == O_THREAD) return tcur;
    unsigned i = h - 0x1000;
    if (i == 0 || i >= MAX_H || g_h[i].type != type) return NULL;
    return g_h[i].obj;
}

static void *h_get(uint32_t h, int type) {
    void *o = h_peek(h, type);
    if (!o) rt_log("kernel: invalid handle %#x (want kind %d)", h, type);
    return o;
}

static RtThread *cur(uint32_t svc) {
    if (!tcur) rt_fatal("kernel: svc %#x on a host thread (no guest thread)", svc);
    return tcur;
}

// ---- wait primitives (holding G)
static void wait_unlink(RtThread *t) {
    for (RtThread **p = &g_wait; *p; p = &(*p)->next)
        if (*p == t) {
            *p = t->next;
            break;
        }
    t->next = NULL;
}

static RtThread *pick(int kind, uint64_t a) {
    RtThread *b = NULL;
    for (RtThread *t = g_wait; t; t = t->next) {
        if (t->wkind != kind || (kind == W_CONDVAR ? t->wkey : t->waddr) != a) continue;
        if (!b || t->prio < b->prio || (t->prio == b->prio && t->wseq < b->wseq)) b = t;
    }
    return b;
}

static void wake(RtThread *t, uint32_t res) {
    wait_unlink(t);
    t->wkind = W_NONE;
    t->woke = 1;
    t->wres = res;
    plat_cond_signal(&t->cv);
}

static void wake_sync_waiters(void) {
    for (RtThread *w = g_wait; w;) {
        RtThread *n = w->next;
        if (w->wkind == W_SYNC) wake(w, (uint32_t)-1);
        w = n;
    }
}

// A wait of 20 ms and more: kept with the guest's callers when it is the longest of the thread's since the last present.
static void note_wait(RtThread *t, int kind, uint64_t waited) {
    if (waited < 20000000ull || waited <= t->big_wait) return;
    t->big_wait = waited, t->big_kind = kind;
    memset(t->big_lr, 0, sizeof t->big_lr);
    t->big_lr[0] = t->cpu->x[30];
    uint64_t fp = t->cpu->x[29];
    for (int f = 1; f < 6 && fp && !(fp & 7) && mem_guest_readable(fp, 16); f++) {
        uint64_t next = LD64(fp);
        t->big_lr[f] = LD64(fp + 8);
        if (next <= fp || next - fp > (64u << 20)) break;
        fp = next;
    }
}

static uint32_t block(RtThread *t, int kind, int64_t ns) {
    t->wkind = kind;
    t->woke = 0;
    t->wseq = ++g_wseq;
    t->next = g_wait;
    g_wait = t;
    if (ns == 0) {
        wait_unlink(t);
        t->wkind = W_NONE;
        return R_TIMEOUT;
    }
    uint64_t now = kern_now_ns();
    int forever = ns < 0 || (uint64_t)ns > UINT64_MAX / 2 - now;
    uint64_t deadline = forever ? 0 : now + (uint64_t)ns;
    t->wait_t0 = now;   // diag: the thread report shows how long it waits
    while (!t->woke) {
        if (forever) {
            plat_cond_wait(&t->cv, &G);
            continue;
        }
        if (kern_now_ns() >= deadline) {
            wait_unlink(t);
            t->wkind = W_NONE;
            t->wait_ns += kern_now_ns() - now;
            t->wait_t0 = 0;
            note_wait(t, kind, kern_now_ns() - now);
            return R_TIMEOUT;
        }
        plat_cond_wait_until(&t->cv, &G, deadline);
    }
    uint64_t waited = kern_now_ns() - now;
    t->wait_ns += waited;
    t->wait_t0 = 0;
    note_wait(t, kind, waited);
    diag_wait_done(t->id, t->prio, kind, t->waddr, kind == W_CONDVAR ? t->wkey : 0, waited, t->cpu->x[30]);   // diag: long-wait log
    return t->wres;
}

// ---- locks: tag word = owner handle | WAITERS_BIT
static inline uint32_t ld32(uint64_t a) { return __atomic_load_n((uint32_t *)(uintptr_t)a, __ATOMIC_SEQ_CST); }
static inline void st32(uint64_t a, uint32_t v) { __atomic_store_n((uint32_t *)(uintptr_t)a, v, __ATOMIC_SEQ_CST); }
static inline int cas32(uint64_t a, uint32_t *exp, uint32_t v) {
    return __atomic_compare_exchange_n((uint32_t *)(uintptr_t)a, exp, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

static void lock_handoff(uint64_t addr) {
    RtThread *w = pick(W_LOCK, addr);
    if (!w) {
        st32(addr, 0);
        return;
    }
    int more = 0;
    for (RtThread *t = g_wait; t && !more; t = t->next) more = t != w && t->wkind == W_LOCK && t->waddr == addr;
    st32(addr, w->wtag | (more ? WAITERS_BIT : 0));
    wake(w, 0);
}

static void lock_acquire_for(RtThread *t, uint64_t addr, uint32_t tag) {
    uint32_t v = ld32(addr);
    for (;;) {
        if (v == 0) {
            if (cas32(addr, &v, tag)) {
                wake(t, 0);
                return;
            }
            continue;
        }
        if (cas32(addr, &v, v | WAITERS_BIT)) break;
    }
    t->wkind = W_LOCK;
    t->waddr = addr;
    t->wtag = tag;
    t->wseq = ++g_wseq;
}

// ---- threads
static RtThread *thr_new(int prio, int core, uint64_t mask) {
    RtThread *t = calloc(1, sizeof *t);
    Cpu *c = aligned_alloc(64, sizeof(Cpu));
    if (!t || !c) rt_fatal("kernel: thread allocation");
    memset(c, 0, sizeof *c);
    rt_fpcr_threshold(c);
    plat_cond_init(&t->cv);
    t->prio = prio;
    t->core = core;
    t->mask = mask;
    t->born_ns = plat_now_ns();
    t->tlr = mem_kernel_alloc(TLR_SIZE + THREAD_OBJ_SIZE, TLR_SIZE);
    *(uint64_t *)(t->tlr + 0x1F8) = (uint64_t)(uintptr_t)(t->tlr + TLR_SIZE);
    t->tls = mem_kernel_alloc(TLS_SIZE, 16);
    c->tpidrro = (uint64_t)(uintptr_t)t->tlr;
    c->tpidr = (uint64_t)(uintptr_t)t->tls;
    c->excl_addr = ~0ull;
    c->thread = t;
    t->cpu = c;
    return t;
}

static void thr_link(RtThread *t) {
    t->handle = h_new(O_THREAD, t);
    t->id = g_next_id++;
    t->all = g_all;
    g_all = t;
    g_created++;
}

static void thr_free(RtThread *t) {
    for (RtThread **p = &g_all; *p; p = &(*p)->all)
        if (*p == t) {
            *p = t->all;
            break;
        }
    mem_kernel_free(t->tlr, TLR_SIZE + THREAD_OBJ_SIZE);
    mem_kernel_free(t->tls, TLS_SIZE);
    free(t->cpu);
    free(t);
}

static void thread_finish(RtThread *t) {
    diag_thread_end();
    tcur = NULL;
    lock();
    t->exited = 1;
    wake_sync_waiters();
    if (rt_trace & RT_TRACE_THREAD) rt_log("thread %#x exited", t->handle);
    if (t->closed) thr_free(t);
    unlock();
}

static void thread_main(void *p) {
    RtThread *t = p;
    tcur = t;
    lock();
    while (!t->started) plat_cond_wait(&t->cv, &G);
    unlock();
    diag_thread_begin();   // diag: the profiler samples it, the thread report lists its last SVC
    Cpu *c = t->cpu;
    c->sp = t->stack_top & ~15ull;
    if (!plat_jmp_save(&t->exit_jmp)) {
        rt_call(c, t->entry, 1, t->arg);
        char d[160];
        rt_fatal("guest thread %#x: entry %s returned (Horizon threads end with ExitThread)", t->handle,
                 ldr_describe(t->entry, d, sizeof d));
    }
    thread_finish(tcur);
}

uint64_t kern_threads_created(void) {
    lock();
    uint64_t n = g_created;
    unlock();
    return n;
}

Cpu *kern_cpu(void) { return tcur ? tcur->cpu : NULL; }

// A thread's CPU time can only be read by the thread itself here (the PS4 has no clock id for another thread), so
// each guest thread samples it at every SVC (rt_svc) and where the back end notes it; perf_stats.c takes differences.
// PS4: the kernel's clock_gettime with FreeBSD's CLOCK_THREAD_CPUTIME_ID (14), a system call of about 0.8 us.
#ifdef FF_PS4
int32_t ff_k_clock_gettime(int32_t id, struct timespec *ts) __asm__("sceKernelClockGettime");
#define THREAD_CPU_CLOCK(ts) ff_k_clock_gettime(14, ts)
#else
#define THREAD_CPU_CLOCK(ts) clock_gettime(CLOCK_THREAD_CPUTIME_ID, ts)
#endif
static int g_cpu_clock;   // 1 works, -1 failed
int kern_cpu_clock(void) { return __atomic_load_n(&g_cpu_clock, __ATOMIC_RELAXED); }
void kern_cpu_sample(void) {
    RtThread *t = tcur;
    if (!t || g_cpu_clock < 0) return;
    struct timespec ts;
    if (THREAD_CPU_CLOCK(&ts) != 0) {
        if (!__atomic_exchange_n(&g_cpu_clock, -1, __ATOMIC_RELAXED)) rt_log("kernel: no thread CPU clock; busy is wall time minus waits");
        return;
    }
    if (!g_cpu_clock) __atomic_store_n(&g_cpu_clock, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&t->cpu_ns, (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec, __ATOMIC_RELAXED);
}

// For gfx/perf_stats.c: the calling guest thread's id (0 on host threads), and every live thread's blocked time.
uint64_t kern_thread_id(void) { return tcur ? tcur->id : 0; }
// The longest wait of thread `id` since the last reset, as text ("0.52 s on a condition variable, callers ..."); 0: none.
uint64_t kern_long_wait(uint64_t id, char *buf, size_t size) {
    static const char *const wk[] = {"?", "lock", "condition variable", "address", "WaitSynchronization"};
    uint64_t ns = 0, lr[6];
    int kind = 0;
    if (size) buf[0] = 0;
    lock();
    for (RtThread *t = g_all; t; t = t->all)
        if (t->id == id) {
            uint64_t t0 = t->wkind != W_NONE ? t->wait_t0 : 0;   // still waiting: that wait counts as well
            if (t0) note_wait(t, t->wkind, kern_now_ns() - t0);
            ns = t->big_wait, kind = t->big_kind;
            memcpy(lr, t->big_lr, sizeof lr);
        }
    unlock();
    if (!ns) return 0;
    int n = snprintf(buf, size, "%.0f ms on a %s, callers", ns / 1e6, wk[kind >= 0 && kind <= 4 ? kind : 0]);
    for (int i = 0; i < 6 && lr[i] && n > 0 && (size_t)n < size; i++) {
        char d[200];
        ldr_describe(lr[i], d, sizeof d);
        char *sp = strchr(d, ' ');   // main+0x1234 without the symbol
        if (sp) *sp = 0;
        n += snprintf(buf + n, size - (size_t)n, " %s", d);
    }
    return ns;
}
void kern_long_waits_reset(void) {
    lock();
    for (RtThread *t = g_all; t; t = t->all) t->big_wait = 0;
    unlock();
}
int kern_thread_times(KernThreadTime *out, int max) {
    int n = 0;
    lock();
    for (RtThread *t = g_all; t && n < max; t = t->all) {
        if (!t->started || t->exited) continue;
        out[n++] = (KernThreadTime){t->id, __atomic_load_n(&t->wait_ns, __ATOMIC_RELAXED), t->born_ns,
                                    __atomic_load_n(&t->cpu_ns, __ATOMIC_RELAXED), t->prio, t->core, t->is_main};
    }
    unlock();
    return n;
}

void mem_main_stack(uint64_t size, uint64_t *base);
extern int rt_main_prio, rt_main_core;
extern uint64_t rt_main_stack_size;

uint32_t kern_main_thread(Cpu **cpu) {
    kinit();
    if (tcur) {
        *cpu = tcur->cpu;
        return tcur->handle;
    }
    if (g_main) rt_fatal("kern_main_thread: the main thread already runs on another host thread");
    uint64_t stack;
    mem_main_stack(rt_main_stack_size, &stack);
    RtThread *t = thr_new(rt_main_prio, rt_main_core, 1ull << rt_main_core);
    t->started = 1;
    t->is_main = 1;
    t->stack_top = stack + rt_main_stack_size;
    t->cpu->sp = t->stack_top;
    lock();
    thr_link(t);
    g_main = t;
    g_main_stack = stack;
    g_main_stack_size = rt_main_stack_size;
    unlock();
    tcur = t;
    *cpu = t->cpu;
    return t->handle;
}

void kern_main_stack(uint64_t *base, uint64_t *size) {
    *base = g_main_stack;
    *size = g_main_stack_size;
}

static void guest_main(void *p) {
    void (*fn)(Cpu *) = (void (*)(Cpu *))p;
    Cpu *c;
    kern_main_thread(&c);
    plat_thread_name("guest main");
    if (!plat_jmp_save(&tcur->exit_jmp)) fn(c);
    thread_finish(tcur);
}

void kern_run_on_guest_main(void (*fn)(Cpu *c)) {
    kinit();
    PlatThread *h = plat_thread_start(guest_main, (void *)fn, "guest main", HOST_STACK);
    if (!h) rt_fatal("kernel: cannot start the guest main thread");
    plat_thread_join(h);
}

// ---- synchronization objects
static int sig_obj(uint32_t h, int *bad) {   // 1 = signaled (holding G)
    unsigned i = h - 0x1000;
    if (h == H_CUR_THREAD) return 0;
    if (i == 0 || i >= MAX_H) {
        *bad = 1;
        return 0;
    }
    switch (g_h[i].type) {
    case O_THREAD: return ((RtThread *)g_h[i].obj)->exited;
    case O_EVENT_R: return ((Event *)g_h[i].obj)->signaled;
    default: *bad = 1; return 0;
    }
}

static uint32_t handle_close(uint32_t h) {
    unsigned i = h - 0x1000;
    int ok = 0, kind = 0;
    void *ipc = NULL;
    lock();
    if (i > 0 && i < MAX_H) {
        int type = g_h[i].type;
        void *o = g_h[i].obj;
        if (type == O_EVENT_R || type == O_EVENT_W) {
            Event *e = o;
            if (--e->refs == 0) free(e);
            ok = 1;
        } else if (type == O_SESSION || type == O_TMEM) {
            kind = type;
            ipc = o;
            ok = 1;
        } else if (type == O_SHMEM) {
            ok = 1;   // the service keeps the object
        } else if (type == O_THREAD) {
            RtThread *t = o;
            t->closed = 1;
            if (t->exited) thr_free(t);
            ok = 1;
        }
        if (ok) {
            g_h[i].type = O_FREE;
            g_h[i].obj = NULL;
        }
    }
    unlock();
    if (ipc) ipc_handle_closed(kind, ipc);
    if (!ok) rt_log("kernel: CloseHandle(%#x): bad handle", h);
    return ok ? R_OK : R_BAD_HANDLE;
}

void kern_backtrace(const Cpu *c) {
    char d[200];
    rt_logf("  lr %s\n", ldr_describe(c->x[30], d, sizeof d));
    uint64_t fp = c->x[29];
    for (int n = 0; n < 32 && fp && !(fp & 7) && mem_guest_readable(fp, 16); n++) {
        uint64_t next = LD64(fp), lr = LD64(fp + 8);
        rt_logf("  guest frame %2d: %s\n", n, ldr_describe(lr, d, sizeof d));
        if (next <= fp || next - fp > (64u << 20)) break;
        fp = next;
    }
}

// diag (diag.c thread_report, hang.log): one line per guest thread with its state, and its guest frame chain while it
// waits (the Cpu registers are current inside an SVC). Read without the kernel lock: the report must not hang on a
// thread that holds it (a thread may exit while this runs; the report is a best effort).
int kern_threads_report(void (*line)(void *ctx, const char *s), void *ctx) {
    static const char *const wk[] = {"running", "lock", "condition variable", "address", "WaitSynchronization"};
    char b[600], d[200];
    int n = 0;
    uint64_t now = kern_now_ns();
    for (RtThread *t = g_all; t && n < 512; t = t->all, n++) {
        int k = t->wkind >= 0 && t->wkind <= 4 ? t->wkind : 0;
        uint64_t w0 = t->wait_t0;
        int len = snprintf(b, sizeof b, "thread #%llx handle %#x prio %d core %d%s%s: %s", (unsigned long long)t->id,
                           t->handle, t->prio, t->core, t->is_main ? " (main)" : "",
                           !t->started ? " not started" : t->exited ? " exited" : "", wk[k]);
        if (k) len += snprintf(b + len, sizeof b - (size_t)len, " at %#llx%s for %.2f s", (unsigned long long)t->waddr,
                               k == W_CONDVAR ? " (key set)" : "", w0 && now > w0 ? (now - w0) / 1e9 : 0.0);
        if (t->cpu && t->started && !t->exited)
            len += snprintf(b + len, sizeof b - (size_t)len, "; lr %s", ldr_describe(t->cpu->x[30], d, sizeof d));
        line(ctx, b);
        if (!k || !t->cpu) continue;
        uint64_t fp = t->cpu->x[29];
        for (int f = 0; f < 12 && fp && !(fp & 7) && mem_guest_readable(fp, 16); f++) {
            uint64_t next = LD64(fp), lr = LD64(fp + 8);
            snprintf(b, sizeof b, "    guest frame %2d: %s", f, ldr_describe(lr, d, sizeof d));
            line(ctx, b);
            if (next <= fp || next - fp > (64u << 20)) break;
            fp = next;
        }
    }
    return n;
}

int kern_svc(Cpu *c, uint32_t imm) {
    uint64_t *x = c->x;
    switch (imm) {
    case 0x08: {   // CreateThread(-> w1 handle; x1 entry, x2 arg, x3 stack top, w4 priority, w5 core)
        int prio = (int)x[4], core = (int)x[5];
        if (!x[1] || !x[3] || prio < 0 || prio > 63 || core < -3 || core > 3) {
            x[0] = R_BAD_STATE;
            return 1;
        }
        RtThread *t = thr_new(prio, core >= 0 ? core : rt_main_core, core >= 0 ? 1ull << core : 7);
        t->entry = x[1];
        t->arg = x[2];
        t->stack_top = x[3] & ~15ull;
        lock();
        thr_link(t);
        unlock();
        t->host = plat_thread_start(thread_main, t, "guest", HOST_STACK);
        if (!t->host) rt_fatal("kernel: cannot start a guest thread");
        char d[160];
        rt_log("CreateThread %#x entry %s arg %#llx stack %#llx prio %d core %d", t->handle,
               ldr_describe(t->entry, d, sizeof d), (unsigned long long)t->arg, (unsigned long long)t->stack_top, prio,
               core);
        x[0] = R_OK;
        x[1] = t->handle;
        return 1;
    }
    case 0x09: {   // StartThread(w0)
        lock();
        RtThread *t = h_get((uint32_t)x[0], O_THREAD);
        if (t) {
            t->started = 1;
            plat_cond_signal(&t->cv);
        }
        unlock();
        if (t && (rt_trace & RT_TRACE_THREAD)) rt_log("StartThread %#x", t->handle);
        x[0] = t ? R_OK : R_BAD_HANDLE;
        return 1;
    }
    case 0x0A:   // ExitThread
        plat_jmp_go(&cur(imm)->exit_jmp);
    case 0x0B: {   // SleepThread(x0 ns); 0, -1, -2 yield
        int64_t ns = (int64_t)x[0];
        RtThread *t = cur(imm);
        if (ns > 0) {
            uint64_t t0 = plat_now_ns();
            plat_sleep_ns((uint64_t)ns);
            __atomic_fetch_add(&t->wait_ns, plat_now_ns() - t0, __ATOMIC_RELAXED);
        } else plat_yield();
        return 1;
    }
    case 0x0C: {   // GetThreadPriority(w1 handle -> w1)
        lock();
        RtThread *t = h_get((uint32_t)x[1], O_THREAD);
        x[0] = t ? R_OK : R_BAD_HANDLE;
        if (t) x[1] = (uint64_t)t->prio;
        unlock();
        return 1;
    }
    case 0x0D: {   // SetThreadPriority(w0 handle, w1 priority)
        lock();
        RtThread *t = h_get((uint32_t)x[0], O_THREAD);
        if (t) t->prio = (int)x[1];
        x[0] = t ? R_OK : R_BAD_HANDLE;
        unlock();
        if (t && (rt_trace & RT_TRACE_THREAD)) rt_log("SetThreadPriority %#x %d", t->handle, (int)x[1]);
        return 1;
    }
    case 0x0E: {   // GetThreadCoreMask(w2 handle -> w1 core, x2 mask)
        lock();
        RtThread *t = h_get((uint32_t)x[2], O_THREAD);
        x[0] = t ? R_OK : R_BAD_HANDLE;
        if (t) {
            x[1] = (uint64_t)(uint32_t)t->core;
            x[2] = t->mask;
        }
        unlock();
        return 1;
    }
    case 0x0F: {   // SetThreadCoreMask(w0 handle, w1 ideal core, x2 mask): -1 process default, -2/-3 keep the ideal core
        lock();
        RtThread *t = h_get((uint32_t)x[0], O_THREAD);
        if (t) {
            int core = (int)x[1];
            if (core >= 0) t->core = core;
            else if (core == -1) t->core = rt_main_core;
            if (x[2]) t->mask = x[2];
        }
        x[0] = t ? R_OK : R_BAD_HANDLE;
        unlock();
        if (t) rt_log("SetThreadCoreMask %#x ideal %d mask %#llx", t->handle, (int)x[1], (unsigned long long)x[2]);
        return 1;
    }
    case 0x10: {   // GetCurrentProcessorNumber: the ideal core (no virtual cores in this runtime)
        RtThread *t = cur(imm);
        x[0] = (uint64_t)(uint32_t)t->core;
        return 1;
    }
    case 0x36: {   // SynchronizePreemptionState: clear the interrupt flag at TLR+0x102
        RtThread *t = cur(imm);
        *(volatile uint16_t *)(t->tlr + 0x102) = 0;
        x[0] = R_OK;
        return 1;
    }
    case 0x25: {   // GetThreadId(w1 handle -> x1)
        lock();
        RtThread *t = h_get((uint32_t)x[1], O_THREAD);
        x[0] = t ? R_OK : R_BAD_HANDLE;
        if (t) x[1] = t->id;
        unlock();
        return 1;
    }
    case 0x24:   // GetProcessId(w1 handle -> x1)
        x[0] = R_OK;
        x[1] = 0x51;
        return 1;
    case 0x1A: {   // ArbitrateLock(w0 owner handle, x1 address, w2 tag)
        RtThread *t = cur(imm);
        uint64_t addr = x[1];
        uint32_t r = R_OK;
        lock();
        if (ld32(addr) == ((uint32_t)x[0] | WAITERS_BIT)) {
            t->waddr = addr;
            t->wtag = (uint32_t)x[2];
            r = block(t, W_LOCK, -1);
        }
        unlock();
        x[0] = r;
        return 1;
    }
    case 0x1B:   // ArbitrateUnlock(x0 address)
        lock();
        lock_handoff(x[0]);
        unlock();
        x[0] = R_OK;
        return 1;
    case 0x1C: {   // WaitProcessWideKeyAtomic(x0 lock, x1 key, w2 tag, x3 timeout); the key is set before the lock
                   // is released (TotK kernel.c, MNG threads.c 439-446)
        RtThread *t = cur(imm);
        uint64_t addr = x[0], key = x[1];
        lock();
        st32(key, 1);
        t->wkey = key;
        t->waddr = addr;
        t->wtag = (uint32_t)x[2];
        lock_handoff(addr);
        uint32_t r = block(t, W_CONDVAR, (int64_t)x[3]);
        unlock();
        x[0] = r;
        return 1;
    }
    case 0x1D: {   // SignalProcessWideKey(x0 key, w1 count; <= 0 all)
        uint64_t key = x[0];
        int cnt = (int)x[1], n = 0;
        lock();
        for (RtThread *w; (cnt <= 0 || n < cnt) && (w = pick(W_CONDVAR, key)); n++) lock_acquire_for(w, w->waddr, w->wtag);
        int left = 0;
        for (RtThread *w = g_wait; w && !left; w = w->next) left = w->wkind == W_CONDVAR && w->wkey == key;
        if (!left) st32(key, 0);
        unlock();
        x[0] = R_OK;
        return 1;
    }
    case 0x34: {   // WaitForAddress(x0 address, w1 type, w2 value, x3 timeout)
        RtThread *t = cur(imm);
        uint64_t addr = x[0];
        int type = (int)x[1];
        int32_t val = (int32_t)x[2];
        if (type < 0 || type > 2) {
            x[0] = R_INVALID_ENUM;
            return 1;
        }
        lock();
        uint32_t r, v = ld32(addr);
        int ok = type == 2 ? (int32_t)v == val : (int32_t)v < val;
        if (ok && type == 1)
            while (!cas32(addr, &v, v - 1))
                if (!((int32_t)v < val)) {
                    ok = 0;
                    break;
                }
        if (!ok) r = R_BAD_STATE;
        else {
            t->waddr = addr;
            r = block(t, W_ADDRESS, (int64_t)x[3]);
        }
        unlock();
        x[0] = r;
        return 1;
    }
    case 0x35: {   // SignalToAddress(x0 address, w1 type, w2 value, w3 count)
        uint64_t addr = x[0];
        int type = (int)x[1], cnt = (int)x[3];
        int32_t val = (int32_t)x[2];
        if (type < 0 || type > 2) {
            x[0] = R_INVALID_ENUM;
            return 1;
        }
        lock();
        int nw = 0;
        for (RtThread *w = g_wait; w; w = w->next) nw += w->wkind == W_ADDRESS && w->waddr == addr;
        uint32_t r = R_OK;
        if (type != 0) {
            int32_t nv = val + 1;
            if (type == 2) {
                if (cnt <= 0) nv = nw > 0 ? val - 2 : val + 1;
                else nv = nw == 0 ? val + 1 : nw <= cnt ? val - 1 : val;
            }
            uint32_t e = (uint32_t)val;
            if (!cas32(addr, &e, (uint32_t)nv)) r = R_BAD_STATE;
        }
        if (!r)
            for (int n = 0; cnt <= 0 || n < cnt; n++) {
                RtThread *w = pick(W_ADDRESS, addr);
                if (!w) break;
                wake(w, 0);
            }
        unlock();
        x[0] = r;
        return 1;
    }
    case 0x45: {   // CreateEvent(-> w1 writable, w2 readable)
        Event *e = calloc(1, sizeof *e);
        if (!e) rt_fatal("kernel: event allocation");
        e->refs = 2;
        lock();
        uint32_t hw = h_new(O_EVENT_W, e), hr = h_new(O_EVENT_R, e);
        unlock();
        x[0] = R_OK;
        x[1] = hw;
        x[2] = hr;
        return 1;
    }
    case 0x11: case 0x12: case 0x17: {   // SignalEvent(writable), ClearEvent(either end), ResetSignal(readable)
        uint32_t h = (uint32_t)x[0];
        uint32_t r = R_OK;
        lock();
        Event *e = imm == 0x11 ? h_peek(h, O_EVENT_W) : imm == 0x17 ? h_peek(h, O_EVENT_R)
                 : h_peek(h, O_EVENT_W) ? h_peek(h, O_EVENT_W) : h_peek(h, O_EVENT_R);
        if (!e) {
            r = imm == 0x17 && h_peek(h, O_THREAD) ? R_BAD_STATE : R_BAD_HANDLE;
            if (r == R_BAD_HANDLE) rt_log("kernel: event svc %#x: invalid handle %#x", imm, h);
        } else if (imm == 0x11) {
            e->signaled = 1;
            wake_sync_waiters();
        } else if (imm == 0x17 && !e->signaled) {
            r = R_BAD_STATE;
        } else {
            e->signaled = 0;
        }
        unlock();
        x[0] = r;
        return 1;
    }
    case 0x18: {   // WaitSynchronization(-> w1 index; x1 handles, w2 count, x3 timeout)
        RtThread *t = cur(imm);
        const uint32_t *hs = (const uint32_t *)(uintptr_t)x[1];
        int n = (int)x[2];
        int64_t ns = (int64_t)x[3];
        if (n < 0 || n > 64 || (!hs && n)) {
            x[0] = 0xEE01u;   // OutOfRange
            return 1;
        }
        uint64_t start = kern_now_ns();
        uint32_t r, woke = 0;
        int idx = -1;
        lock();
        for (;;) {
            if (woke == R_CANCELLED) {
                t->cancel = 0;
                r = R_CANCELLED;
                break;
            }
            int bad = 0;
            for (int i = 0; i < n && idx < 0; i++)
                if (sig_obj(hs[i], &bad)) idx = i;
            if (bad) {
                r = R_BAD_HANDLE;
                break;
            }
            if (idx >= 0) {
                r = R_OK;
                break;
            }
            if (ns == 0) {
                r = R_TIMEOUT;
                break;
            }
            if (t->cancel) {
                t->cancel = 0;
                r = R_CANCELLED;
                break;
            }
            int64_t left = ns;
            if (ns > 0) {
                uint64_t spent = kern_now_ns() - start;
                if (spent >= (uint64_t)ns) {
                    r = R_TIMEOUT;
                    break;
                }
                left = ns - (int64_t)spent;
            }
            woke = block(t, W_SYNC, left);
            if (woke == R_TIMEOUT) {
                r = R_TIMEOUT;
                break;
            }
        }
        unlock();
        x[0] = r;
        x[1] = idx >= 0 ? (uint64_t)idx : 0;
        return 1;
    }
    case 0x19: {   // CancelSynchronization(w0 thread)
        lock();
        RtThread *t = h_get((uint32_t)x[0], O_THREAD);
        if (t) {
            t->cancel = 1;
            if (t->wkind == W_SYNC) wake(t, R_CANCELLED);
        }
        unlock();
        x[0] = t ? R_OK : R_BAD_HANDLE;
        return 1;
    }
    case 0x16:   // CloseHandle(w0)
        x[0] = handle_close((uint32_t)x[0]);
        return 1;
    }
    return 0;
}

// ---- handles and events for host services
uint32_t kern_handle_new(int kind, void *obj) {
    if (kind != KERN_SESSION && kind != KERN_TMEM && kind != KERN_SHMEM) rt_fatal("kern_handle_new: kind %d", kind);
    kinit();
    lock();
    uint32_t h = h_new(kind, obj);
    unlock();
    return h;
}

void *kern_handle_get(uint32_t h, int kind) {
    lock();
    void *o = h_peek(h, kind);
    unlock();
    return o;
}

uint32_t kern_shmem_new(RtShmem *s) { return kern_handle_new(KERN_SHMEM, s); }

uint32_t kern_event_new(void) {
    Event *e = calloc(1, sizeof *e);
    if (!e) rt_fatal("kernel: event allocation");
    e->refs = 1;
    kinit();
    lock();
    uint32_t hw = h_new(O_EVENT_W, e);
    unlock();
    return hw;
}

uint32_t kern_event_readable(uint32_t hw) {
    lock();
    Event *e = h_peek(hw, O_EVENT_W);
    if (!e) rt_fatal("kern_event_readable: %#x is not a writable event handle", hw);
    e->refs++;
    uint32_t hr = h_new(O_EVENT_R, e);
    unlock();
    return hr;
}

void kern_event_signal(uint32_t hw) {
    lock();
    Event *e = h_peek(hw, O_EVENT_W);
    if (!e) rt_fatal("kern_event_signal: %#x is not a writable event handle", hw);
    e->signaled = 1;
    wake_sync_waiters();
    unlock();
}

void kern_event_clear(uint32_t hw) {
    lock();
    Event *e = h_peek(hw, O_EVENT_W);
    if (e) e->signaled = 0;
    unlock();
}
