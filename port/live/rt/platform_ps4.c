// PS4 implementation of platform.h: OpenOrbis libkernel under the ps4-kit runtime (port/live/ps4/CMakeLists.txt).
// Measured facts it rests on: docs/live-runtime-plan.md, "PS4 memory probe results" (memprobe 01.03).
//
// Memory. Guest addresses are host addresses, as on Linux (rt.h). A constructor reserves the whole guest window
// [RT_ASLR_BASE, RT_ADDRESS_LIMIT) (448 GiB) before main, so nothing the system or the kit places lands in it, and the
// window game_full.so is loaded into (port/live/ps4/full_library.c). plat_reserve inside the guest window only books
// the range in a table. Committed memory is direct memory, backed lazily: plat_commit marks the pages, and the first
// access to one faults into lazy_fault (the SIGSEGV handler), which maps a 16 KiB page of direct memory there, zeroes
// it and resumes the access (memprobe P7). The PS4 maps and protects in 16 KiB pages (memprobe P4) while Horizon
// commits 4 KiB ones, so each 16 KiB page keeps the mask of its committed 4 KiB quarters: it is backed while any
// quarter is committed and given back when the last one is decommitted (a decommitted quarter of a page that stays is
// zeroed: a later commit reads zeros, as on Linux). Protection to none rounds inward (it must not take neighbours'
// access away), to read or read/write outward.
// System calls do not fault on our behalf (EFAULT), so plat_pread and plat_pwrite back their buffers first.
// Host thread stacks: kernel.c asks for 256 MiB a guest thread; the kit's lazy stacks reserve that and back it with
// direct memory as the thread reaches it (ps4_kit_set_lazy_thread_stacks, faults handled by ps4_lazy_stack_fault).
//
// Files are plain open/pread on /app0 and /data. The log is /data/FFRL00001/live.log, one write() per line (nothing
// buffered, so a crash loses nothing); the previous run's is kept as live.prev.log. The kit's own crash.log and
// boot-trace.log go to the same folder. Environment: /data/FFRL00001/env.txt, then /app0/env.txt (KEY=VALUE lines).
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "platform.h"
#include "rt.h"
#include "x86_fault_addr.h"

#ifndef FFRL_DATA
#define FFRL_DATA "/data/FFRL00001"   // (port/live/ps4/check_platform_linux.sh runs this file on Linux with other folders)
#endif
#ifndef FFRL_APP0
#define FFRL_APP0 "/app0"
#endif
#ifndef FFRL_VERSION
#define FFRL_VERSION "dev"   // port/live/ps4/CMakeLists.txt passes the package version
#endif
#define PG 0x4000ull                // the PS4's page for mapping and protection
#define Q 0x1000ull                  // Horizon's page
#define PHYS_CHUNK (32ull << 20)     // direct memory is taken from the system in chunks of this size
#define TABLE_TOP 1024               // page state for host addresses below 2^40, in 1 GiB chunks
#define CHUNK_PAGES 65536            // 16 KiB pages in 1 GiB
#define MAX_BOOK 8192

// ---- libkernel, by symbol (no dependence on header versions; memprobe.c uses the same declarations)
int32_t k_alloc_direct(off_t, off_t, size_t, size_t, int32_t, off_t *) __asm__("sceKernelAllocateDirectMemory");
size_t k_direct_size(void) __asm__("sceKernelGetDirectMemorySize");
int32_t k_map_direct(void **, size_t, int32_t, int32_t, off_t, size_t) __asm__("sceKernelMapDirectMemory");
int32_t k_release_direct(off_t, size_t) __asm__("sceKernelReleaseDirectMemory");
int32_t k_avail_direct(off_t, off_t, size_t, off_t *, size_t *) __asm__("sceKernelAvailableDirectMemorySize");
int32_t k_reserve(void **, size_t, int32_t, size_t) __asm__("sceKernelReserveVirtualRange");
int32_t k_munmap(void *, size_t) __asm__("sceKernelMunmap");
int32_t k_mprotect(const void *, size_t, int) __asm__("sceKernelMprotect");
int32_t k_qprot(void *, void **, void **, int32_t *) __asm__("sceKernelQueryMemoryProtection");
uint64_t k_tsc(void) __asm__("sceKernelReadTsc");
uint64_t k_tsc_freq(void) __asm__("sceKernelGetTscFrequency");
int32_t k_usleep(uint32_t) __asm__("sceKernelUsleep");
int32_t k_getdents(int, char *, int) __asm__("sceKernelGetdents");
int32_t k_mutex_init(void *m, const void *attr, const char *name) __asm__("scePthreadMutexInit");
int32_t k_mutex_lock(void *m) __asm__("scePthreadMutexLock");
int32_t k_mutex_unlock(void *m) __asm__("scePthreadMutexUnlock");
int32_t k_mutex_destroy(void *m) __asm__("scePthreadMutexDestroy");
int32_t k_cond_init(void *c, const void *attr, const char *name) __asm__("scePthreadCondInit");
int32_t k_cond_destroy(void *c) __asm__("scePthreadCondDestroy");
int32_t k_cond_wait(void *c, void *m) __asm__("scePthreadCondWait");
int32_t k_cond_timedwait(void *c, void *m, uint32_t usec) __asm__("scePthreadCondTimedwait");
int32_t k_cond_signal(void *c) __asm__("scePthreadCondSignal");
int32_t k_cond_broadcast(void *c) __asm__("scePthreadCondBroadcast");
int pthread_getthreadid_np(void);
#ifdef FF_PS4_HOST_CHECK
int pthread_set_name_np(pthread_t, const char *);   // libkernel's (FreeBSD libthr); glibc has none
#endif
int getentropy(void *, size_t);   // ps4-kit runtime/ps4_random.c (the kernel's kern.arandom)
enum { K_PROT_NONE = 0, K_PROT_R = 1, K_PROT_RW = 3, K_MAP_FIXED = 0x10, K_MAP_NO_OVERWRITE = 0x80 };

// FreeBSD's sigaction and signal frame (ps4-kit ps4_crashlog.cpp, memprobe.c P7, measured on hardware).
struct KSigaction { void (*handler)(int, void *, void *); int flags; uint32_t mask[4]; };
#ifdef FF_PS4_HOST_CHECK   // the Linux check's shim translates to and from Linux's sigaction and signal frame
int k_sigaction(int, const struct KSigaction *, struct KSigaction *) __asm__("host_sigaction");
#else
int k_sigaction(int, const struct KSigaction *, struct KSigaction *) __asm__("sigaction");
#endif
enum { K_SA_ONSTACK = 0x1, K_SA_NODEFER = 0x10, K_SA_SIGINFO = 0x40, K_SIGILL = 4, K_SIGFPE = 8, K_SIGBUS = 10, K_SIGSEGV = 11 };
enum { SI_ADDR = 24, MCONTEXT = 0x40, R_RBP = 9, R_ERR = 19, R_RIP = 20, R_RSP = 23 };

// ps4-kit (weak: the Linux-side compile checks of this file link without the kit)
extern int ps4_lazy_stack_fault(uint64_t address) __attribute__((weak));
extern void ps4_kit_set_lazy_thread_stacks(size_t from, size_t initial) __attribute__((weak));
extern void ps4_diag_set_signal_stack_size(size_t bytes) __attribute__((weak));
// port/live/ps4/full_library.c (weak: builds without the library)
extern uint64_t ffrl_library_base(void) __attribute__((weak));
extern uint64_t ffrl_library_window(void) __attribute__((weak));
extern int ffrl_describe_host_pc(uint64_t pc, char *buf, int n) __attribute__((weak));
extern const char __ehdr_start[];

// The kit's folder for crash.log and boot-trace.log (ps4_kit_diag.h PS4_DIAG_DATA_DIR).
__attribute__((used)) const char ps4_diag_config_data_dir[] = FFRL_DATA;

static uint64_t up16(uint64_t a) { return (a + PG - 1) & ~(PG - 1); }
static uint64_t down16(uint64_t a) { return a & ~(PG - 1); }
static void early_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

extern void ac_ps4_get_stats(uint64_t *submitted, uint64_t *completed, uint64_t *bo_bytes, uint64_t *bo_count)
    __attribute__((weak));   // (the driver's; absent on Linux)
// (ps4-kit's heap; absent on Linux)
extern void ps4_heap_trim(void) __attribute__((weak));
extern void ps4rt_heap_report(char *out, size_t size) __attribute__((weak));
void plat_housekeep(void) { if (ps4_heap_trim) ps4_heap_trim(); }   // (the stats thread, every 5 s)

// ---- page state
enum { ST_QUARTERS = 0x0F, ST_BACKED = 0x10, ST_BUSY = 0x20, ST_RO = 0x40, ST_NOACC = 0x80, ST_PROT = 0xC0 };
typedef struct { _Atomic uint8_t st[CHUNK_PAGES]; uint32_t phys[CHUNK_PAGES]; } Chunk;
static Chunk *_Atomic g_chunks[TABLE_TOP];
static PlatMutex g_mlock;   // bookings and chunk creation (never taken in the fault handler)
static int g_arena_ok;
static uint64_t g_lib_lo, g_lib_hi;
static struct { uint64_t a, n; } g_book[MAX_BOOK];
static int g_nbook;

static Chunk *chunk_get(uint64_t a) {
    return (a >> 40) ? NULL : atomic_load_explicit(&g_chunks[a >> 30], memory_order_acquire);
}

static Chunk *chunk_make(uint64_t a) {   // holding g_mlock
    Chunk *c = chunk_get(a);
    if (c || (a >> 40)) return c;
    c = calloc(1, sizeof *c);
    if (c) atomic_store_explicit(&g_chunks[a >> 30], c, memory_order_release);
    return c;
}

static _Atomic uint8_t *page_st(Chunk *c, uint64_t a) { return &c->st[(a >> 14) & (CHUNK_PAGES - 1)]; }

static uint8_t page_lock(_Atomic uint8_t *p) {
    uint8_t s = atomic_load_explicit(p, memory_order_acquire);
    for (;;) {
        if (s & ST_BUSY) {
            __builtin_ia32_pause();
            s = atomic_load_explicit(p, memory_order_acquire);
            continue;
        }
        if (atomic_compare_exchange_weak_explicit(p, &s, (uint8_t)(s | ST_BUSY), memory_order_acquire,
                                                  memory_order_acquire))
            return s;
    }
}
static void page_unlock(_Atomic uint8_t *p, uint8_t s) {
    atomic_store_explicit(p, (uint8_t)(s & ~ST_BUSY), memory_order_release);
}

// The 4 KiB quarters of the 16 KiB page at `page` that [a, a+n) covers (outward: any byte; inward: whole quarters).
static uint8_t quarters(uint64_t page, uint64_t a, uint64_t n, int inward) {
    uint64_t lo = a > page ? a : page, hi = a + n < page + PG ? a + n : page + PG;
    if (inward) lo = (lo + Q - 1) & ~(Q - 1), hi &= ~(Q - 1);
    else lo &= ~(Q - 1), hi = (hi + Q - 1) & ~(Q - 1);
    uint8_t m = 0;
    for (uint64_t q = lo; q < hi; q += Q) m |= (uint8_t)(1u << ((q - page) / Q));
    return m;
}

// ---- direct memory pages: taken from the system in chunks, handed out and back in 16 KiB pages
static atomic_flag g_plock = ATOMIC_FLAG_INIT;
static uint32_t *g_free;
static uint32_t g_nfree;
static uint64_t g_cur, g_cur_end, g_chunk_bytes, g_pages_in_use, g_pages_peak;
static int32_t g_last_error;

static void plock(void) { while (atomic_flag_test_and_set_explicit(&g_plock, memory_order_acquire)) __builtin_ia32_pause(); }
static void punlock(void) { atomic_flag_clear_explicit(&g_plock, memory_order_release); }

// Kept from the start for the moment the system has none left: a guest page fault cannot free images or wait for the
// GPU (it runs in a signal handler), so it takes this and plat_direct_low() tells the replay thread to trim. With that
// gone too the fault waits a while for what the trim gives back (phys_wait), all but the last PHYS_LAST pages: those are
// for the threads the trim itself depends on, which cannot wait for it (plat_fault_nowait).
#define PHYS_RESERVE (16ull << 20)
#define PHYS_LAST 512u
#define PHYS_SMALL (1ull << 20)
#define PHYS_WAIT_NS 3000000000ull
static uint64_t g_phys_reserve = ~0ull, g_filled;   // its address (~0: none); bytes of plat_lazy_fill pages read
static _Atomic int g_phys_low;   // times the system had none
static _Atomic int g_phys_dry;   // the reserve is in use (until plat_direct_rearm)
static _Thread_local int t_fault_nowait;
int plat_direct_low(void) { return atomic_load_explicit(&g_phys_low, memory_order_relaxed); }
void plat_fault_nowait(void) { t_fault_nowait = 1; }

static uint64_t pool_left(void) { return g_nfree + (g_cur_end - g_cur) / PG; }   // holding g_plock

static int phys_alloc(uint32_t *idx) {
    int ok = 1;
    plock();
    if (!pool_left() && !atomic_load_explicit(&g_phys_dry, memory_order_relaxed)) {
        // Down to PHYS_SMALL only (a refusal takes about 1 ms): with nothing but smaller holes left the reserve is
        // opened and a trim asked for, and the holes go page by page below.
        off_t p = 0;
        uint64_t size = PHYS_CHUNK;
        int32_t rc;
        while ((rc = k_alloc_direct(0, (off_t)k_direct_size(), size, PG, 0, &p)) != 0 && size > PHYS_SMALL) size /= 2;
        if (rc) {
            g_last_error = rc;
            atomic_fetch_add_explicit(&g_phys_low, 1, memory_order_relaxed), atomic_store(&g_phys_dry, 1);
            if (g_phys_reserve != ~0ull) {
                p = (off_t)g_phys_reserve, size = PHYS_RESERVE, rc = 0;
                g_phys_reserve = ~0ull;
            }
        }
        if (!rc) {
            g_cur = (uint64_t)p;
            g_cur_end = g_cur + size;
            g_chunk_bytes += size;
        }
    }
    if (atomic_load_explicit(&g_phys_dry, memory_order_relaxed) && pool_left() <= PHYS_LAST) {
        punlock();   // one page from the system, if it has any (not under the lock); the last pages stay for when it has not
        off_t p = 0;
        int32_t rc = k_alloc_direct(0, (off_t)k_direct_size(), PG, PG, 0, &p);
        plock();
        if (!rc) {
            *idx = (uint32_t)((uint64_t)p / PG);
            g_chunk_bytes += PG;
            goto got;
        }
        g_last_error = rc;
        atomic_fetch_add_explicit(&g_phys_low, 1, memory_order_relaxed);
        if (!t_fault_nowait) ok = 0;
    }
    if (ok && g_nfree) *idx = g_free[--g_nfree];
    else if (ok && g_cur < g_cur_end) *idx = (uint32_t)(g_cur / PG), g_cur += PG;
    else ok = 0;
got:
    if (ok && ++g_pages_in_use > g_pages_peak) g_pages_peak = g_pages_in_use;
    punlock();
    return ok;
}

// None left: 1 after a short sleep, to try again; 0 when the wait is over (*until: its end, 0 before the first call).
static int phys_wait(uint64_t *until) {
    uint64_t now = plat_now_ns();
    if (!*until) *until = now + PHYS_WAIT_NS;
    if (t_fault_nowait || now >= *until) return 0;
    struct timespec t = {0, 10000000};
    nanosleep(&t, NULL);
    return 1;
}

static void phys_free(uint32_t idx) {
    plock();
    if (g_free) g_free[g_nfree++] = idx;   // never more than were handed out: the list holds them all
    g_pages_in_use--;
    punlock();
}

uint64_t plat_direct_free(void);
// The reserve again once there is room (the replay thread, at a present). Until one block can hold it, the last pages
// again from what there is: the threads that cannot wait may have used them.
void plat_direct_rearm(void) {
    if (g_phys_reserve != ~0ull) return;
    uint64_t room = plat_direct_free();
    off_t p = 0;
    if (room >= 4 * PHYS_RESERVE && k_alloc_direct(0, (off_t)k_direct_size(), PHYS_RESERVE, PG, 0, &p) == 0) {
        plock();
        g_phys_reserve = (uint64_t)p;
        atomic_store(&g_phys_dry, 0);
        punlock();
        return;
    }
    for (int i = 0; i < 16 && room != ~0ull && room >= PG; i++, room = plat_direct_free()) {
        plock();
        uint64_t left = pool_left();
        punlock();
        if (left >= PHYS_LAST) return;
        uint64_t n = (PHYS_LAST - left) * PG < room ? (PHYS_LAST - left) * PG : room & ~(PG - 1);
        if (k_alloc_direct(0, (off_t)k_direct_size(), n, PG, 0, &p) != 0) return;
        plock();
        for (uint64_t k = 0; k < n / PG; k++) g_free[g_nfree++] = (uint32_t)((uint64_t)p / PG + k);
        g_chunk_bytes += n;
        punlock();
    }
}

// The largest free block of direct memory (vk_backend.c tex_trim frees idle texture images when it runs low).
uint64_t plat_direct_free(void) {
    off_t start = 0;
    size_t sz = 0;
    int32_t rc = k_avail_direct(0, (off_t)k_direct_size(), PG, &start, &sz);
    return rc == 0 ? (uint64_t)sz : rc == (int32_t)0x8002000c ? 0 : ~0ull;   // (ENOMEM: none; anything else: unknown)
}

// For the stats thread's "mem:" line (perf_stats.c): the guest's share of direct memory, and what is left.
void plat_mem_text(char *buf, size_t n) {
    uint64_t used = g_pages_in_use * PG, taken = g_chunk_bytes, avail = 0, total = k_direct_size();
    size_t sz = 0;
    off_t start = 0;
    if (k_avail_direct(0, (off_t)total, PG, &start, &sz) == 0) avail = sz;
    uint64_t sub = 0, don = 0, bytes = 0, count = 0;   // what the driver holds (image blocks, staging, shaders, ...)
    if (ac_ps4_get_stats) ac_ps4_get_stats(&sub, &don, &bytes, &count);
    char heap[128] = "";
    if (ps4rt_heap_report) ps4rt_heap_report(heap, sizeof heap);
    snprintf(buf, n, "driver %llu MiB in %llu buffers (+ %llu MiB behind them); %s; reserve %s, %d times short; code pages read %llu KiB; "
             "guest %llu MiB (peak %llu, %llu taken) of %llu MiB direct memory, largest free block %llu MiB",
             (unsigned long long)(bytes >> 20), (unsigned long long)count, (unsigned long long)(count >> 4), heap,
             g_phys_reserve != ~0ull ? "held" : "used", plat_direct_low(), (unsigned long long)(g_filled >> 10),
             (unsigned long long)(used >> 20), (unsigned long long)(g_pages_peak * PG >> 20),
             (unsigned long long)(taken >> 20), (unsigned long long)(total >> 20), (unsigned long long)(avail >> 20));
}

// Pages whose first contents come from a file instead of being zero (loader.c: the modules' ARM code, which the lifted
// library replaces and hardly anything reads). fill() runs in the fault handler, one page at a time.
static struct { uint64_t a, e; int (*fill)(uint64_t va, void *dst, uint64_t n); } g_fill[4];
static _Atomic int g_nfill;
int plat_lazy_fill(uint64_t a, uint64_t n, int (*fill)(uint64_t va, void *dst, uint64_t n2)) {
    int i = atomic_load(&g_nfill);
    if (i == 4 || !n || ((a | n) & (PG - 1))) return 0;
    g_fill[i].a = a, g_fill[i].e = a + n, g_fill[i].fill = fill;
    atomic_store(&g_nfill, i + 1);
    return 1;
}

// 1 when [a, a+n) is committed and reads as zero, without backing any of it: pages never touched are zero, the others
// are looked at. A plain read would back every page with direct memory for good (vk_backend.c tex_upload_zeros).
int plat_range_zero(uint64_t a, uint64_t n) {
    for (uint64_t va = down16(a); va < a + n; va += PG) {
        Chunk *c = chunk_get(va);
        uint8_t s = c ? atomic_load_explicit(page_st(c, va), memory_order_acquire) : 0;
        if (!(s & ST_QUARTERS) || (s & (ST_BUSY | ST_NOACC))) return 0;
        if (!(s & ST_BACKED)) continue;
        uint64_t lo = va > a ? va : a, hi = va + PG < a + n ? va + PG : a + n;
        const uint8_t *p = (const uint8_t *)(uintptr_t)lo;
        if (p[0] || memcmp(p, p + 1, hi - lo - 1)) return 0;
    }
    return 1;
}

// Map a fresh zeroed page at va with the page's protection (holding its lock). 1 done, 0 failed, -1 out of direct memory:
// the caller gives the lock back before it waits (phys_wait), as another thread may spin on it that cannot wait.
// The page is cleared through a private view before it appears at va. Mapped at va first (every eboot up to 01.06),
// it was reachable by every thread without a fault while the memset ran, and the memset wiped what they wrote
// meanwhile: fault_around backs a 64 KiB block's neighbours, where the game's allocator was placing new objects
// (01.06 console crash: a new UEnum's ClassPrivate read 0 in f_700049a290; Linux with the PS4 layer on 2 CPUs 6 of 9
// runs, 0 of 18 with this order).
static int back_page(Chunk *c, uint64_t va, uint8_t s) {
    uint32_t idx;
    if (!phys_alloc(&idx)) return -1;
    void *z = NULL;   // the private view: placed by the kernel, below the reserved guest window
    int32_t rc = k_map_direct(&z, PG, K_PROT_RW, 0, (off_t)idx * PG, PG);
    if (rc != 0) {
        g_last_error = rc;
        phys_free(idx);
        return 0;
    }
    int nf = atomic_load_explicit(&g_nfill, memory_order_acquire), file = 0, filled = 0;
    for (int i = 0; i < nf && !file; i++)
        if (va >= g_fill[i].a && va < g_fill[i].e) file = 1, filled = g_fill[i].fill(va, z, PG), g_filled += PG;
    if (file && !filled) {   // zeros here would be wrong constants: the fault is reported instead
        early_log("[ps4] the file's bytes for page %#llx could not be read", (unsigned long long)va);
        k_munmap(z, PG);
        phys_free(idx);
        return 0;
    }
    if (!file) memset(z, 0, PG);   // direct memory keeps what it held before
    k_munmap(z, PG);    // (one view at a time: the console refuses a second one without dmem aliasing)
    void *p = (void *)(uintptr_t)va;
    rc = k_map_direct(&p, PG, K_PROT_RW, K_MAP_FIXED, (off_t)idx * PG, PG);
    if (rc != 0 || p != (void *)(uintptr_t)va) {
        g_last_error = rc ? rc : -2;
        phys_free(idx);
        return 0;
    }
    if (s & ST_PROT) k_mprotect((void *)(uintptr_t)va, PG, (s & ST_NOACC) ? K_PROT_NONE : K_PROT_R);
    c->phys[(va >> 14) & (CHUNK_PAGES - 1)] = idx;
    return 1;
}

static _Atomic uint64_t g_backed, g_backed_tsc;
static int back(Chunk *c, uint64_t va, uint8_t s) {
    uint64_t t0 = k_tsc();
    int ok = back_page(c, va, s);
    atomic_fetch_add_explicit(&g_backed_tsc, k_tsc() - t0, memory_order_relaxed);
    if (ok > 0) atomic_fetch_add_explicit(&g_backed, 1, memory_order_relaxed);
    return ok;
}
void plat_backed_stats(uint64_t *pages, uint64_t *ns) {
    *pages = atomic_load_explicit(&g_backed, memory_order_relaxed);
    *ns = (uint64_t)(atomic_load_explicit(&g_backed_tsc, memory_order_relaxed) * (1e9 / k_tsc_freq()));
}

// c->phys of a page that another mapping holds (plat_guest_rebind: the GPU's placed maps); such a page is ST_BACKED.
#define PHYS_PLACED 0xFFFFFFFFu

// Give the page at va back and leave its address range reserved again (holding its lock).
static void unback(Chunk *c, uint64_t va) {
    if (c->phys[(va >> 14) & (CHUNK_PAGES - 1)] == PHYS_PLACED) return;   // (not ours: plat_guest_unbind ends it)
    k_munmap((void *)(uintptr_t)va, PG);
    void *p = (void *)(uintptr_t)va;
    if (k_reserve(&p, PG, K_MAP_FIXED, 0) != 0) g_last_error = -3;
    phys_free(c->phys[(va >> 14) & (CHUNK_PAGES - 1)]);
}

// After a fault: back the other committed pages of the same 64 KiB block too (one fault instead of four for memory
// used in order). Only committed pages, and only those no other thread is working on.
static void fault_around(Chunk *c, uint64_t va) {
    if (atomic_load_explicit(&g_phys_dry, memory_order_relaxed)) return;   // (only what is asked for)
    for (uint64_t b = va & ~0xFFFFull, e = b + 0x10000; b < e; b += PG) {
        if (b == va) continue;
        _Atomic uint8_t *p = page_st(c, b);
        uint8_t s = atomic_load_explicit(p, memory_order_acquire);
        if (!(s & ST_QUARTERS) || (s & (ST_BACKED | ST_BUSY | ST_NOACC))) continue;
        if (!atomic_compare_exchange_strong_explicit(p, &s, (uint8_t)(s | ST_BUSY), memory_order_acquire,
                                                     memory_order_acquire))
            continue;
        page_unlock(p, back(c, b, s) > 0 ? (uint8_t)(s | ST_BACKED) : s);
    }
}

// The fault path: 1 when the page was committed and is backed now (the access runs again).
static _Thread_local uint64_t t_last_fault;
static _Thread_local unsigned t_repeats;

static int lazy_fault(uint64_t addr, int write) {
    Chunk *c = chunk_get(addr);
    if (!c) return 0;
    uint64_t va = down16(addr);
    _Atomic uint8_t *p = page_st(c, va);
    uint64_t until = 0;
    for (;;) {
        uint8_t s = atomic_load_explicit(p, memory_order_acquire);
        if (!(s & ST_QUARTERS) || (s & ST_NOACC)) return 0;
        if (s & ST_BUSY) {
            __builtin_ia32_pause();
            continue;
        }
        if (s & ST_BACKED) {
            // Another thread backed it between the fault and now: run the access again, unless this is a write to
            // a read-only page or the same access keeps faulting.
            if (write && (s & ST_RO)) return 0;
            if (t_last_fault == addr && ++t_repeats > 3) return 0;
            if (t_last_fault != addr) t_last_fault = addr, t_repeats = 0;
            return 1;
        }
        if (atomic_compare_exchange_weak_explicit(p, &s, (uint8_t)(s | ST_BUSY), memory_order_acquire,
                                                  memory_order_acquire)) {
            int ok = back(c, va, s);
            page_unlock(p, ok > 0 ? (uint8_t)(s | ST_BACKED) : s);
            if (ok > 0) fault_around(c, va);
            if (ok >= 0 || !phys_wait(&until)) return ok > 0;
        }
    }
}

// 1 when addr's page is committed and waits for its backing (the fault path would back it).
static int lazy_pending(uint64_t addr) {
    Chunk *c = chunk_get(addr);
    if (!c) return 0;
    uint8_t s = atomic_load_explicit(page_st(c, down16(addr)), memory_order_acquire);
    return (s & ST_QUARTERS) && !(s & (ST_BACKED | ST_NOACC));
}

// Back every committed page of [a, a+n) now (a system call is about to touch it).
static void ensure_backed(uint64_t a, uint64_t n) {
    uint64_t until = 0;   // (one wait for the whole range)
    for (uint64_t va = down16(a); va < a + n; va += PG) {
        Chunk *c = chunk_get(va);
        if (!c) continue;
        _Atomic uint8_t *p = page_st(c, va);
        uint8_t s = atomic_load_explicit(p, memory_order_acquire);
        if (!(s & ST_QUARTERS) || (s & (ST_BACKED | ST_NOACC))) continue;
        for (;;) {
            s = page_lock(p);
            int ok = (s & ST_QUARTERS) && !(s & (ST_BACKED | ST_NOACC)) ? back(c, va, s) : 0;
            page_unlock(p, ok > 0 ? (uint8_t)(s | ST_BACKED) : s);
            if (ok >= 0 || !phys_wait(&until)) break;
        }
    }
}

static int untouched(uint64_t va) {
    Chunk *c = chunk_get(va);
    uint8_t s = c ? atomic_load_explicit(page_st(c, down16(va)), memory_order_acquire) : 0;
    if (!(s & ST_QUARTERS) || (s & (ST_BACKED | ST_BUSY | ST_NOACC))) return 0;
    for (int i = 0, n = atomic_load_explicit(&g_nfill, memory_order_acquire); i < n; i++)
        if (va >= g_fill[i].a && va < g_fill[i].e) return 0;   // (its contents are in a file)
    return 1;
}
int plat_run(uint64_t a, uint64_t n, uint64_t *len) {
    *len = n;
    if (!chunk_get(a)) return 0;   // (not the guest's)
    int first = untouched(a);
    for (uint64_t va = down16(a) + PG; va < a + n; va += PG)
        if (untouched(va) != first) {
            *len = va - a;
            break;
        }
    return first;
}

// ---- reservations
static int in_arena(uint64_t a, uint64_t n) {
    return g_arena_ok && a >= RT_ASLR_BASE && n <= RT_ADDRESS_LIMIT - RT_ASLR_BASE && a - RT_ASLR_BASE <= RT_ADDRESS_LIMIT - RT_ASLR_BASE - n;
}

static int book_find(uint64_t a) {   // first booking with base > a
    int lo = 0, hi = g_nbook;
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (g_book[m].a <= a) lo = m + 1;
        else hi = m;
    }
    return lo;
}

static int booked_within(uint64_t a, uint64_t n) {   // holding g_mlock
    int i = book_find(a) - 1;
    return i >= 0 && a - g_book[i].a <= g_book[i].n && n <= g_book[i].n - (a - g_book[i].a);
}

int plat_reserve(uint64_t a, uint64_t n) {
    if (!n) return 0;
    plat_mutex_lock(&g_mlock);
    int i = book_find(a), ok = 0;
    int clash = (i > 0 && g_book[i - 1].a + g_book[i - 1].n > a) || (i < g_nbook && g_book[i].a < a + n);
    if (!clash && g_nbook < MAX_BOOK) {
        if (in_arena(a, n)) ok = 1;   // reserved before main as part of the guest window
        else {
            void *p = (void *)(uintptr_t)down16(a);
            uint64_t len = up16(a + n) - down16(a);
            ok = k_reserve(&p, len, K_MAP_FIXED | K_MAP_NO_OVERWRITE, 0) == 0 && p == (void *)(uintptr_t)down16(a);
            if (!ok && p && p != (void *)(uintptr_t)down16(a)) k_munmap(p, len);
        }
        if (ok) {
            memmove(&g_book[i + 1], &g_book[i], (size_t)(g_nbook - i) * sizeof g_book[0]);
            g_book[i].a = a, g_book[i].n = n;
            g_nbook++;
        }
    }
    plat_mutex_unlock(&g_mlock);
    return ok;
}

int plat_commit(uint64_t a, uint64_t n) {
    if (!n) return 1;
    plat_mutex_lock(&g_mlock);
    int ok = booked_within(a, n);
    for (uint64_t c0 = a & ~((1ull << 30) - 1); ok && c0 < a + n; c0 += 1ull << 30) ok = chunk_make(c0) != NULL;
    plat_mutex_unlock(&g_mlock);
    if (!ok) return 0;
    for (uint64_t va = down16(a); va < a + n; va += PG) {
        Chunk *c = chunk_get(va);
        _Atomic uint8_t *p = page_st(c, va);
        uint8_t s = page_lock(p);
        if ((s & ST_BACKED) && (s & ST_PROT)) k_mprotect((void *)(uintptr_t)va, PG, K_PROT_RW);
        s = (uint8_t)((s | quarters(va, a, n, 0)) & ~ST_PROT);
        page_unlock(p, s);
    }
    return 1;
}

void plat_decommit(uint64_t a, uint64_t n) {
    for (uint64_t va = down16(a); va < a + n; va += PG) {
        Chunk *c = chunk_get(va);
        if (!c) continue;
        uint8_t gone = quarters(va, a, n, 1);
        if (!gone) continue;
        _Atomic uint8_t *p = page_st(c, va);
        uint8_t s = page_lock(p);
        uint8_t left = (uint8_t)(s & ST_QUARTERS & ~gone);
        if (!left && (s & ST_BACKED) && c->phys[(va >> 14) & (CHUNK_PAGES - 1)] == PHYS_PLACED) {
            // under another mapping (plat_guest_rebind): its bytes are cleared, the page stays that mapping's until
            // plat_guest_unbind (which leaves it reserved then)
            if (s & ST_PROT) k_mprotect((void *)(uintptr_t)va, PG, K_PROT_RW);
            memset((void *)(uintptr_t)va, 0, PG);
            s = ST_BACKED;
        } else if (!left) {
            if (s & ST_BACKED) unback(c, va);
            s = 0;
        } else {
            if ((s & ST_BACKED) && (s & ST_QUARTERS & gone)) {
                if (s & ST_PROT) k_mprotect((void *)(uintptr_t)va, PG, K_PROT_RW);
                for (unsigned q = 0; q < 4; q++)
                    if (gone & (1u << q)) memset((void *)(uintptr_t)(va + q * Q), 0, Q);
                if (s & ST_PROT) k_mprotect((void *)(uintptr_t)va, PG, (s & ST_NOACC) ? K_PROT_NONE : K_PROT_R);
            }
            s = (uint8_t)((s & ~ST_QUARTERS) | left);
        }
        page_unlock(p, s);
    }
}

int plat_protect(uint64_t a, uint64_t n, int prot) {
    uint64_t lo = prot == PLAT_PROT_NONE ? up16(a) : down16(a), hi = prot == PLAT_PROT_NONE ? down16(a + n) : up16(a + n);
    int kp = prot == PLAT_PROT_RW ? K_PROT_RW : prot == PLAT_PROT_READ ? K_PROT_R : K_PROT_NONE, ok = 1;
    uint8_t bits = prot == PLAT_PROT_RW ? 0 : prot == PLAT_PROT_READ ? ST_RO : ST_NOACC;
    uint64_t run = 0;   // start of a run of pages this table does not manage (other mappings: one mprotect each run)
    for (uint64_t va = lo; va < hi; va += PG) {
        Chunk *c = chunk_get(va);
        _Atomic uint8_t *p = c ? page_st(c, va) : NULL;
        if (!p || !(atomic_load_explicit(p, memory_order_acquire) & ST_QUARTERS)) {
            if (!run) run = va;
            continue;
        }
        if (run) ok &= k_mprotect((void *)(uintptr_t)run, va - run, kp) == 0, run = 0;
        uint8_t s = page_lock(p);
        if (s & ST_BACKED) ok &= k_mprotect((void *)(uintptr_t)va, PG, kp) == 0;
        page_unlock(p, (uint8_t)((s & ~ST_PROT) | bits));
    }
    if (run) ok &= k_mprotect((void *)(uintptr_t)run, hi - run, kp) == 0;
    return ok;
}

// n bytes that read as zero and take direct memory only where they are touched (dispatch.c's table: a third of it lies
// between the modules' code). NULL: no address range.
void *plat_alloc_lazy(uint64_t n) {
    n = up16(n);
    void *p = NULL;
    uint64_t a = 0;
    if (k_reserve(&p, n, 0, 0x10000) == 0 && p) k_munmap(p, n), a = (uint64_t)(uintptr_t)p;   // a free range
    // The page table covers 2^40; the system's choice can lie above it (Linux): then the first free 4 GiB from 2^39.
    for (int i = 0; i < 64; i++, a = (1ull << 39) + ((uint64_t)i << 32)) {
        if (!a || a + n > (1ull << 40) || !plat_reserve(a, n)) continue;
        return plat_commit(a, n) ? (void *)(uintptr_t)a : NULL;
    }
    return NULL;
}

void *plat_alloc_pages(uint64_t n) {
    uint64_t size = (n + 0xFFFF) & ~0xFFFFull;
    off_t phys = 0;
    if (k_alloc_direct(0, (off_t)k_direct_size(), size, 0x10000, 0, &phys) != 0) return NULL;
    void *p = NULL;
    if (k_map_direct(&p, size, K_PROT_RW, 0, phys, 0x10000) != 0) {
        k_release_direct(phys, size);
        return NULL;
    }
    memset(p, 0, size);
    return p;
}

static off_t high_at(uint64_t back, uint64_t n) { return (off_t)((k_direct_size() - back - n) & ~((2ull << 20) - 1)); }
void *plat_high_take(uint64_t back, uint64_t n) {
    if (back + n > k_direct_size() / 4) return NULL;
    off_t at = high_at(back, n), phys = 0;
    if (k_alloc_direct(at, at + (off_t)n, n, PG, 0, &phys) != 0) return NULL;
    void *p = NULL;
    if (phys != at || k_map_direct(&p, n, K_PROT_RW, 0, phys, 2u << 20) != 0) {
        k_release_direct(phys, n);
        return NULL;
    }
    return p;
}
void plat_high_give(void *p, uint64_t back, uint64_t n) {
    k_munmap(p, n);
    k_release_direct(high_at(back, n), n);
}

int plat_readable(uint64_t a, uint64_t n) {
    if (!n) return 1;
    if (a + n < a) return 0;
    for (uint64_t va = down16(a); va < a + n;) {
        Chunk *c = chunk_get(va);
        uint8_t s = c ? atomic_load_explicit(page_st(c, va), memory_order_acquire) : 0;
        if ((s & ST_QUARTERS) && !(s & ST_NOACC)) {   // committed: a read backs it if it is not yet
            va += PG;
            continue;
        }
        void *start = NULL, *end = NULL;
        int32_t prot = 0;
        if (k_qprot((void *)(uintptr_t)va, &start, &end, &prot) != 0 || !(prot & K_PROT_R) || (uint64_t)(uintptr_t)end <= va)
            return 0;
        va = (uint64_t)(uintptr_t)end;
    }
    return 1;
}

// ---- guest memory under another mapping (platform.h; vk_backend.c placed pools through memory.c)
// rebind: the pages are held (ST_BUSY) while map() puts its mapping over them with MAP_FIXED, then the direct memory
// that backed them goes back to the page pool and they count as backed (c->phys = PHYS_PLACED). unbind: the bytes are
// copied into one new block of direct memory (else page by page), map's mapping ends (unmap), the block is mapped in
// its place and its pages join the page pool as the range's backing. Pages decommitted meanwhile end reserved.
static uint64_t g_placed_pages, g_placed_rebinds, g_placed_unbinds;

static void hold_range(uint64_t a, uint64_t e) {
    for (uint64_t va = a; va < e; va += PG) page_lock(page_st(chunk_get(va), va));
}
static void release_range(uint64_t a, uint64_t e) {
    for (uint64_t va = a; va < e; va += PG) {
        _Atomic uint8_t *p = page_st(chunk_get(va), va);
        page_unlock(p, atomic_load_explicit(p, memory_order_acquire));
    }
}

int plat_guest_rebind(uint64_t a, uint64_t n, int (*map)(void *), void *ctx) {
    if (!n || ((a | n) & (PG - 1)) || a + n < a) return 0;
    uint64_t e = a + n, va;
    for (va = a; va < e; va += PG) {   // every page ours, committed, read/write and not under a mapping already
        Chunk *c = chunk_get(va);
        if (!c) break;
        _Atomic uint8_t *p = page_st(c, va);
        uint8_t s = page_lock(p);
        if (!(s & ST_QUARTERS) || (s & ST_PROT) ||
            ((s & ST_BACKED) && c->phys[(va >> 14) & (CHUNK_PAGES - 1)] == PHYS_PLACED)) {
            page_unlock(p, s);
            break;
        }
    }
    if (va < e) {
        release_range(a, va);
        return 0;
    }
    // map() goes over a reserved range, as the console's RADV was tested (docs/ps4-vkprobe-01.00.log placed-map):
    // the runtime's pages come off first (their direct memory keeps the bytes; it is mapped back if map fails)
    void *r = (void *)(uintptr_t)a;
    int ok = k_munmap(r, n) == 0 && k_reserve(&r, n, K_MAP_FIXED, 0) == 0 && r == (void *)(uintptr_t)a && map(ctx);
    if (!ok) {
        for (va = a; va < e; va += PG) {
            Chunk *c = chunk_get(va);
            uint8_t s = atomic_load_explicit(page_st(c, va), memory_order_acquire);
            void *t = (void *)(uintptr_t)va;
            if (!(s & ST_BACKED)) k_reserve(&t, PG, K_MAP_FIXED, 0);   // (still reserved, not backed)
            else if (k_map_direct(&t, PG, K_PROT_RW, K_MAP_FIXED, (off_t)c->phys[(va >> 14) & (CHUNK_PAGES - 1)] * PG,
                                  PG) != 0)
                rt_fatal("platform: guest page %#llx cannot be mapped again after a failed placed map",
                         (unsigned long long)va);
        }
        release_range(a, e);
        return 0;
    }
    for (va = a; va < e; va += PG) {
        Chunk *c = chunk_get(va);
        _Atomic uint8_t *p = page_st(c, va);
        uint8_t s = (uint8_t)(atomic_load_explicit(p, memory_order_acquire) & ~ST_BUSY);
        uint32_t *ph = &c->phys[(va >> 14) & (CHUNK_PAGES - 1)];
        if (s & ST_BACKED) phys_free(*ph);   // (map replaced its mapping: the page is free for others)
        *ph = PHYS_PLACED;
        page_unlock(p, (uint8_t)(s | ST_BACKED));
    }
    plock();
    g_placed_pages += n / PG, g_placed_rebinds++;
    punlock();
    return 1;
}

void plat_guest_unbind(uint64_t a, uint64_t n, void (*unmap)(void *), void *ctx) {
    uint64_t e = a + n, np = n / PG;
    if (!n || ((a | n) & (PG - 1)) || e < a) rt_fatal("platform: plat_guest_unbind of %#llx+%#llx", (unsigned long long)a,
                                                     (unsigned long long)n);
    for (uint64_t va = a; va < e; va += PG) {   // (only what plat_guest_rebind took)
        Chunk *c = chunk_get(va);
        if (!c || c->phys[(va >> 14) & (CHUNK_PAGES - 1)] != PHYS_PLACED)
            rt_fatal("platform: guest page %#llx is not under another mapping (plat_guest_unbind of %#llx+%#llx)",
                     (unsigned long long)va, (unsigned long long)a, (unsigned long long)n);
    }
    hold_range(a, e);
    for (uint64_t va = a; va < e; va += PG) {   // the bytes must be readable for the copy
        uint8_t s = atomic_load_explicit(page_st(chunk_get(va), va), memory_order_acquire);
        if (s & ST_NOACC) k_mprotect((void *)(uintptr_t)va, PG, K_PROT_R);
    }
    // one block: copy through a temporary mapping, swap the mappings
    off_t blk = 0;
    void *tmp = NULL;
    int whole = k_alloc_direct(0, (off_t)k_direct_size(), n, PG, 0, &blk) == 0;
    if (whole && k_map_direct(&tmp, n, K_PROT_RW, 0, blk, PG) != 0) {
        k_release_direct(blk, n);
        whole = 0;
    }
    if (whole) {
        memcpy(tmp, (const void *)(uintptr_t)a, n);
        k_munmap(tmp, n);
    } else {   // page by page: fresh pool pages, the bytes copied in through a temporary mapping each
        for (uint64_t va = a; va < e; va += PG) {
            uint32_t idx;
            void *t = NULL;
            if (!phys_alloc(&idx) || k_map_direct(&t, PG, K_PROT_RW, 0, (off_t)idx * PG, PG) != 0)
                rt_fatal("platform: out of direct memory taking guest memory %#llx+%#llx back from a mapping (%#x)",
                         (unsigned long long)a, (unsigned long long)n, (unsigned)g_last_error);
            memcpy(t, (const void *)(uintptr_t)va, PG);
            k_munmap(t, PG);
            Chunk *c = chunk_get(va);
            c->phys[(va >> 14) & (CHUNK_PAGES - 1)] = idx;   // (the page is held: nothing reads it meanwhile)
        }
    }
    unmap(ctx);
    if (whole) {
        void *p = (void *)(uintptr_t)a;
        if (k_map_direct(&p, n, K_PROT_RW, K_MAP_FIXED, blk, PG) != 0 || p != (void *)(uintptr_t)a)
            rt_fatal("platform: guest memory %#llx+%#llx cannot be mapped again after a mapping over it",
                     (unsigned long long)a, (unsigned long long)n);
        plock();
        g_chunk_bytes += n;   // (the block's pages join the pool: phys_free takes them like any other)
        g_pages_in_use += np;
        if (g_pages_in_use > g_pages_peak) g_pages_peak = g_pages_in_use;
        punlock();
    }
    for (uint64_t va = a, i = 0; va < e; va += PG, i++) {
        Chunk *c = chunk_get(va);
        _Atomic uint8_t *p = page_st(c, va);
        uint8_t s = (uint8_t)(atomic_load_explicit(p, memory_order_acquire) & ~ST_BUSY);
        uint32_t *ph = &c->phys[(va >> 14) & (CHUNK_PAGES - 1)];
        if (whole) *ph = (uint32_t)((uint64_t)blk / PG + i);
        else {
            void *t = (void *)(uintptr_t)va;
            if (k_map_direct(&t, PG, K_PROT_RW, K_MAP_FIXED, (off_t)*ph * PG, PG) != 0)
                rt_fatal("platform: guest page %#llx cannot be mapped again after a mapping over it",
                         (unsigned long long)va);
        }
        if (!(s & ST_QUARTERS)) {   // decommitted while under the mapping: given back, reserved
            unback(c, va);
            s = 0;
        } else if (s & ST_PROT) {
            k_mprotect((void *)(uintptr_t)va, PG, (s & ST_NOACC) ? K_PROT_NONE : K_PROT_R);
        }
        page_unlock(p, s);
    }
    plock();
    g_placed_pages -= np, g_placed_unbinds++;
    punlock();
}

// ---- threads
struct PlatThread { pthread_t t; void (*fn)(void *); void *arg; char name[32]; };

static void *thread_entry(void *p) {
    PlatThread *t = p;
    if (t->name[0]) pthread_set_name_np(pthread_self(), t->name);
    t->fn(t->arg);
    return NULL;
}

PlatThread *plat_thread_start(void (*fn)(void *), void *arg, const char *name, uint64_t stack_bytes) {
    PlatThread *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->fn = fn;
    t->arg = arg;
    snprintf(t->name, sizeof t->name, "%s", name ? name : "");
    pthread_attr_t at;
    pthread_attr_init(&at);
    // At least 256 KiB; 256 MiB guest-thread stacks get the kit's lazily backed stacks (see the top of this file).
    if (stack_bytes) pthread_attr_setstacksize(&at, up16(stack_bytes < (256u << 10) ? (256u << 10) : stack_bytes));
    int r = pthread_create(&t->t, &at, thread_entry, t);
    pthread_attr_destroy(&at);
    if (r) {
        free(t);
        return NULL;
    }
    return t;
}

void plat_thread_join(PlatThread *t) {
    pthread_join(t->t, NULL);
    free(t);
}

void plat_thread_name(const char *name) {
    char n[32];
    snprintf(n, sizeof n, "%s", name);
    pthread_set_name_np(pthread_self(), n);
}

// Priorities: 256 highest .. 767 lowest, the game's threads run at the default 700.
struct pthread;
int32_t scePthreadSetprio(struct pthread *thread, int prio);
struct pthread *scePthreadSelf(void);
void plat_thread_background(void) { scePthreadSetprio(scePthreadSelf(), 740); }
void plat_thread_urgent(PlatThread *t, int on) { if (t) scePthreadSetprio((struct pthread *)t->t, on ? 700 : 740); }

__attribute__((weak)) size_t ps4rt_heap_size(void);
__attribute__((weak)) size_t ps4_heap_in_use_mib(int *overflow_heaps);
uint64_t plat_heap_free(void) {
    if (!ps4rt_heap_size || !ps4_heap_in_use_mib) return ~0ull;
    uint64_t have = ps4rt_heap_size(), used = (uint64_t)ps4_heap_in_use_mib(NULL) << 20;
    return used < have ? have - used : 0;
}

void plat_yield(void) { sched_yield(); }
void plat_pause(void) { __builtin_ia32_pause(); }
uint32_t plat_thread_id(void) { return (uint32_t)pthread_getthreadid_np(); }

// scePthread objects: the first 8 bytes of the opaque storage hold the kernel's object pointer. Zeroed storage is a
// valid unlocked mutex / condition variable, as glibc's zeroed pthread types are (gfx/host.h PLAT_MUTEX_INIT relies
// on it): the object is made on first use, once (a racing second one is destroyed). Condition waits with a timeout
// take a relative time (scePthreadCondTimedwait), so no absolute clock has to agree with plat_now_ns.
static void *sync_obj(unsigned char *s, int cond) {
    void **slot = (void **)s;
    if (__atomic_load_n(slot, __ATOMIC_ACQUIRE)) return slot;
    void *made = NULL, *expected = NULL;
    if (cond) k_cond_init(&made, NULL, "plat");
    else k_mutex_init(&made, NULL, "plat");
    if (!__atomic_compare_exchange_n(slot, &expected, made, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (cond) k_cond_destroy(&made);
        else k_mutex_destroy(&made);
    }
    return slot;
}
void plat_mutex_init(PlatMutex *m) {
    memset(m, 0, sizeof *m);
    sync_obj(m->s, 0);
}
void plat_mutex_lock(PlatMutex *m) { k_mutex_lock(sync_obj(m->s, 0)); }
void plat_mutex_unlock(PlatMutex *m) { k_mutex_unlock(m->s); }
void plat_cond_init(PlatCond *c) {
    memset(c, 0, sizeof *c);
    sync_obj(c->s, 1);
}
void plat_cond_wait(PlatCond *c, PlatMutex *m) { k_cond_wait(sync_obj(c->s, 1), m->s); }
void plat_cond_wait_until(PlatCond *c, PlatMutex *m, uint64_t deadline_ns) {
    uint64_t now = plat_now_ns();
    if (deadline_ns <= now) return;
    uint64_t us = (deadline_ns - now + 999) / 1000;
    if (us > 0xFFFFFFF0ull) us = 0xFFFFFFF0ull;   // early returns are fine: callers wait in a loop
    k_cond_timedwait(sync_obj(c->s, 1), m->s, (uint32_t)us);
}
void plat_cond_signal(PlatCond *c) { k_cond_signal(sync_obj(c->s, 1)); }
void plat_cond_broadcast(PlatCond *c) { k_cond_broadcast(sync_obj(c->s, 1)); }

// ---- time: the time stamp counter (what the kit's CLOCK_MONOTONIC reads too)
static uint64_t g_tsc_hz;

uint64_t plat_now_ns(void) {
    uint64_t hz = g_tsc_hz;
    if (!hz) g_tsc_hz = hz = k_tsc_freq();
    return (uint64_t)((unsigned __int128)k_tsc() * 1000000000u / hz);
}

uint64_t plat_wall_s(void) { return (uint64_t)time(NULL); }

void plat_sleep_ns(uint64_t ns) {
    if (ns < 1000) {
        sched_yield();
        return;
    }
    for (uint64_t us = ns / 1000; us;) {
        uint32_t step = us > 1000000000u ? 1000000000u : (uint32_t)us;
        k_usleep(step);
        us -= step;
    }
}

// ---- files
struct PlatFile { int fd; };

PlatFile *plat_open(const char *path, int write) {
    int fd = open(path, write ? O_RDWR | O_CREAT : O_RDONLY, 0666);
    if (fd < 0) return NULL;
    PlatFile *f = malloc(sizeof *f);
    if (!f) {
        close(fd);
        return NULL;
    }
    f->fd = fd;
    return f;
}

int64_t plat_file_size(PlatFile *f) {
    struct stat st;
    return fstat(f->fd, &st) ? -1 : (int64_t)st.st_size;
}

#ifdef FF_PS4_HOST_CHECK
ssize_t shim_pread(int fd, void *buf, size_t n, off_t off);   // ps4_shim_linux.c: the console's disk times (FF_SHIM_DISK)
#define file_pread shim_pread
#else
#define file_pread pread
#endif
int64_t plat_pread(PlatFile *f, void *buf, uint64_t n, uint64_t off) {
    ensure_backed((uint64_t)(uintptr_t)buf, n);
    uint64_t done = 0;
    while (done < n) {
        uint64_t want = n - done < (16u << 20) ? n - done : (16u << 20);   // bounded reads, as elf_loader.c
        ssize_t r = file_pread(f->fd, (char *)buf + done, want, (off_t)(off + done));
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return -1;
        if (r == 0) break;
        done += (uint64_t)r;
    }
    return (int64_t)done;
}

int64_t plat_pwrite(PlatFile *f, const void *buf, uint64_t n, uint64_t off) {
    ensure_backed((uint64_t)(uintptr_t)buf, n);
    uint64_t done = 0;
    while (done < n) {
        uint64_t want = n - done < (16u << 20) ? n - done : (16u << 20);
        ssize_t r = pwrite(f->fd, (const char *)buf + done, want, (off_t)(off + done));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        done += (uint64_t)r;
    }
    return (int64_t)done;
}

void plat_close(PlatFile *f) {
    if (!f) return;
    close(f->fd);
    free(f);
}

int plat_mkdir_p(const char *path) {
    char p[1024];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++)
        if (*s == '/') {
            *s = 0;
            mkdir(p, 0777);
            *s = '/';
        }
    return mkdir(p, 0777) == 0 || errno == EEXIST || plat_exists(p) == 2;
}

int plat_exists(const char *path) {
    struct stat st;
    if (stat(path, &st)) return 0;
    return S_ISDIR(st.st_mode) ? 2 : 1;
}

int plat_truncate(PlatFile *f, uint64_t size) { return ftruncate(f->fd, (off_t)size) ? -1 : 0; }
int plat_remove(const char *path) { return (plat_exists(path) == 2 ? rmdir(path) : unlink(path)) ? -1 : 0; }
int plat_rename(const char *from, const char *to) { return rename(from, to) ? -1 : 0; }
int plat_mkdir(const char *path) { return mkdir(path, 0777) ? -1 : 0; }

// FreeBSD's struct dirent, read with sceKernelGetdents (musl's readdir would use Linux's getdents layout).
int plat_dir_list(const char *path, void (*fn)(void *ctx, const char *name, int is_dir, uint64_t size), void *ctx) {
    int fd = open(path, O_RDONLY);
    if (fd < 0 || plat_exists(path) != 2) {
        if (fd >= 0) close(fd);
        return -1;
    }
    enum { SIZE = 0x2000 };
    char *buf = malloc(SIZE);   // each call's own: fn may list a folder in this one (fs.c remove_tree)
    if (!buf) {
        close(fd);
        return -1;
    }
    for (;;) {
        int n = k_getdents(fd, buf, SIZE);
        if (n <= 0) break;
        for (int off = 0; off + 8 <= n;) {
            uint16_t reclen;
            memcpy(&reclen, buf + off + 4, 2);
            uint8_t type = (uint8_t)buf[off + 6], namlen = (uint8_t)buf[off + 7];
            if (reclen < 8 || off + reclen > n) break;
            char name[256];
            memcpy(name, buf + off + 8, namlen);
            name[namlen] = 0;
            off += reclen;
            if (!name[0] || !strcmp(name, ".") || !strcmp(name, "..")) continue;
            char full[1280];
            struct stat st;
            snprintf(full, sizeof full, "%s/%s", path, name);
            int is_dir = type == 4;   // DT_DIR
            uint64_t size = 0;
            if (!stat(full, &st)) is_dir = S_ISDIR(st.st_mode), size = is_dir ? 0 : (uint64_t)st.st_size;
            fn(ctx, name, is_dir, size);
        }
    }
    free(buf);
    close(fd);
    return 0;
}

// ---- log
static int g_log_fd = -1;

static void log_open(void) {
    mkdir(FFRL_DATA, 0777);
    rename(FFRL_DATA "/live.log", FFRL_DATA "/live.prev.log");
    g_log_fd = open(FFRL_DATA "/live.log", O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0666);
}

void plat_log_write(const char *p, size_t n) {
    if (g_log_fd < 0) return;
    ensure_backed((uint64_t)(uintptr_t)p, n);   // rt_log_raw may pass guest text straight through
    while (n) {
        ssize_t w = write(g_log_fd, p, n);
        if (w <= 0) return;
        p += w;
        n -= (size_t)w;
    }
}

static void early_log(const char *fmt, ...) {
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof b - 2) n = (int)sizeof b - 2;
    b[n++] = '\n';
    plat_log_write(b, (size_t)n);
}

// ---- environment: KEY=VALUE lines from /data/FFRL00001/env.txt, then /app0/env.txt
#define MAX_ENV 64
static struct { char *k, *v; } g_env[MAX_ENV];
static int g_nenv;

static void env_load(const char *path) {
    PlatFile *f = plat_open(path, 0);
    if (!f) return;
    int64_t size = plat_file_size(f);
    char *t = size > 0 && size < (1 << 20) ? malloc((size_t)size + 1) : NULL;
    if (t && plat_pread(f, t, (uint64_t)size, 0) == size) {
        t[size] = 0;
        for (char *line = strtok(t, "\r\n"); line; line = strtok(NULL, "\r\n")) {
            while (*line == ' ' || *line == '\t') line++;
            char *eq = strchr(line, '=');
            if (*line == '#' || !eq || eq == line || g_nenv == MAX_ENV) continue;
            *eq = 0;
            int dup = 0;
            for (int i = 0; i < g_nenv; i++) dup |= !strcmp(g_env[i].k, line);
            if (dup) continue;   // the first file wins
            g_env[g_nenv].k = strdup(line);
            g_env[g_nenv].v = strdup(eq + 1);
            early_log("[ps4] env %s=%s (%s)", line, eq + 1, path);
            g_nenv++;
        }
    }
    free(t);
    plat_close(f);
}

const char *plat_getenv(const char *name) {
    for (int i = 0; i < g_nenv; i++)
        if (!strcmp(g_env[i].k, name)) return g_env[i].v;
    return getenv(name);
}

// ---- misc
int plat_random(void *p, size_t n) {
    for (size_t done = 0; done < n;) {
        size_t step = n - done < 256 ? n - done : 256;
        if (getentropy((char *)p + done, step)) return 0;
        done += step;
    }
    return 1;
}

void plat_exit(int code) {
    early_log("[ps4] exit %d; direct memory: %llu pages (%llu MiB) in use, peak %llu MiB, %llu MiB taken; "
              "guest memory under placed GPU maps: %llu MiB now, %llu placed, %llu ended", code,
              (unsigned long long)g_pages_in_use, (unsigned long long)(g_pages_in_use * PG >> 20),
              (unsigned long long)(g_pages_peak * PG >> 20), (unsigned long long)(g_chunk_bytes >> 20),
              (unsigned long long)(g_placed_pages * PG >> 20), (unsigned long long)g_placed_rebinds,
              (unsigned long long)g_placed_unbinds);
#ifdef FF_PS4_HOST_CHECK
    _exit(code);   // (lavapipe's exit handlers crash while its threads still draw)
#endif
    exit(code);   // ps4-kit: --wrap=exit closes the app through the shell
}

#ifdef FF_PS4_HOST_CHECK
void plat_restart(void) {}
#else
int sceSystemServiceLoadExec(const char *path, char *const argv[]);

// The shell ends this process (its threads, GPU work and memory with it, as when the user closes the game) and starts
// the package's eboot again. ps4-kit ends an app through the same call ("exit").
void plat_restart(void) {
    early_log("[ps4] asking the shell to start the game again");
    fsync(g_log_fd);
    int rc = sceSystemServiceLoadExec("/app0/eboot.bin", NULL);
    for (int i = 0; rc == 0 && i < 100; i++) usleep(100000);   // the shell comes for the process within moments
    early_log("[ps4] the game was not started again (%#x)", (unsigned)rc);
}
#endif

uint32_t plat_cpu_count(void) { return 6; }   // the game cores a PS4 title gets

// ---- faults: lazy backing first, then the kit's lazy stacks, then a crash report and the kit's crash.log
static void (*g_report)(uint64_t, uint64_t, int);
static struct KSigaction g_old[32];
static _Atomic int g_crashing;

static void where(uint64_t pc, char *buf, int n) {
    uint64_t base = (uint64_t)(uintptr_t)__ehdr_start;
    if (ffrl_describe_host_pc && ffrl_describe_host_pc(pc, buf, n)) return;
    if (pc >= base && pc - base < (512ull << 20)) snprintf(buf, n, "eboot ELF vaddr %#llx", (unsigned long long)(pc - base));
    else snprintf(buf, n, "outside the eboot and game_full.so");
}

// The instruction at pc can be read in the fault handler: our code (the eboot, game_full.so's window,
// full_library.c) without a system call, other code when the kernel says its page is mapped.
static int pc_readable(uint64_t pc) {
    uint64_t base = (uint64_t)(uintptr_t)__ehdr_start;
    if ((pc >= base && pc - base < (512ull << 20)) || (pc >= 0x40000000ull && pc < 0x60000000ull)) return 1;
    void *start, *end;
    int32_t prot = 0;
    return k_qprot((void *)(uintptr_t)pc, &start, &end, &prot) == 0 && (prot & (K_PROT_R | 4)) &&
           (uint64_t)(uintptr_t)end > pc;
}

static void on_signal(int sig, void *info, void *ctx) {
    uint64_t addr = *(const uint64_t *)((const char *)info + SI_ADDR);
    uint64_t *regs = (uint64_t *)((char *)ctx + MCONTEXT);
    if ((sig == K_SIGSEGV || sig == K_SIGBUS) && addr && addr == regs[R_RIP] && pc_readable(addr)) {
        // The fault address is the instruction's own while its code is mapped: not a jump to an unmapped page (the
        // console's only case of si_addr = rip) but shadPS4 on Windows, which reports si_addr = rip (and no error
        // code: mc_err holds garbage) for every exception. The data address comes from the instruction
        // (x86_fault_addr.h). The crash report below keeps the address the system gave.
        static _Atomic int noted;
        if (!atomic_exchange(&noted, 1))
            early_log("[ps4] faults report the instruction's address (shadPS4 on Windows?): the data address is "
                      "decoded from the instruction (x86_fault_addr.h)");
        uint64_t c[4];
        int n = x86_fault_candidates((const uint8_t *)(uintptr_t)addr, regs, c);
        for (int i = 0; i < n; i++)
            for (int k = 0; k < 2; k++)   // (an access can straddle into the next page: + 31, a ymm register)
                if (lazy_pending(c[i] + 31 * k) && lazy_fault(c[i] + 31 * k, 0)) return;
        for (int i = 0; i < n; i++)
            if (ps4_lazy_stack_fault && ps4_lazy_stack_fault(c[i])) return;
        if (n && !atomic_load(&g_crashing))
            early_log("[ps4] decoded data address %#llx (%d candidates): not a lazily backed page", (unsigned long long)c[0], n);
    }
    if (sig == K_SIGSEGV || sig == K_SIGBUS) {
        if (lazy_fault(addr, (regs[R_ERR] & 2) != 0)) return;
        if (ps4_lazy_stack_fault && ps4_lazy_stack_fault(addr)) return;
    }
    if (!atomic_exchange(&g_crashing, 1)) {
        char w[256];
        where(regs[R_RIP], w, sizeof w);
        early_log("[ps4] FATAL signal %d at host pc %#llx (%s), fault address %#llx (%s, error %#llx), rsp %#llx", sig,
                  (unsigned long long)regs[R_RIP], w, (unsigned long long)addr,
                  (regs[R_ERR] & 16) ? "execute" : (regs[R_ERR] & 2) ? "write" : "read",
                  (unsigned long long)regs[R_ERR], (unsigned long long)regs[R_RSP]);
        Chunk *c = chunk_get(addr);
        if (c)
            early_log("[ps4] page state of the fault address: %#x (quarters %#x%s%s%s), direct memory %llu MiB in use, "
                      "last mapping error %#x", (unsigned)c->st[(addr >> 14) & (CHUNK_PAGES - 1)],
                      c->st[(addr >> 14) & (CHUNK_PAGES - 1)] & ST_QUARTERS,
                      c->st[(addr >> 14) & (CHUNK_PAGES - 1)] & ST_BACKED ? ", backed" : "",
                      c->st[(addr >> 14) & (CHUNK_PAGES - 1)] & ST_RO ? ", read-only" : "",
                      c->st[(addr >> 14) & (CHUNK_PAGES - 1)] & ST_NOACC ? ", no access" : "",
                      (unsigned long long)(g_pages_in_use * PG >> 20), (unsigned)g_last_error);
        if (g_report) g_report(addr, regs[R_RIP], sig);
    }
    const struct KSigaction *o = sig > 0 && sig < 32 ? &g_old[sig] : NULL;
    if (o && (uintptr_t)o->handler > 1 && (o->flags & K_SA_SIGINFO)) {
        o->handler(sig, info, ctx);   // ps4-kit: crash.log with the host registers and stack, then it ends the app
        return;
    }
    _exit(71);
}

static void install_signals(void) {
    static const int sigs[] = {K_SIGILL, K_SIGFPE, K_SIGBUS, K_SIGSEGV};
    for (unsigned i = 0; i < sizeof sigs / sizeof *sigs; i++) {
        // NODEFER: a crash report that reads a committed page nobody touched yet faults again, into lazy_fault.
        struct KSigaction a = {on_signal, K_SA_SIGINFO | K_SA_ONSTACK | K_SA_NODEFER, {0}};
        k_sigaction(sigs[i], &a, &g_old[sigs[i]]);
    }
}

void plat_install_crash_handler(void (*report)(uint64_t addr, uint64_t host_pc, int sig)) { g_report = report; }

// ---- the machine: PS4 Pro mode and the cores' clock (one boot log line)
// Neo mode is the PS4 Pro's own mode, which the package must ask for (param.sfo ATTRIBUTE 0x800000; ours does not:
// ps4-kit's RADV knows the base PS4's GPU only, see ps4-kit scripts/make-pkg.sh). Without it a Pro runs the app as a
// PS4, faster when Boost Mode is on (Settings > System): cores at ~2130 MHz instead of ~1600, the GPU at 911 MHz instead
// of 800 (18 compute units either way). The clock is measured (ps4_kit_cpu_mhz: the TSC keeps its own fixed rate).
extern unsigned ps4_kit_cpu_mhz(void) __attribute__((weak));
#if defined(FF_PS4) && !defined(FF_PS4_HOST_CHECK)
typedef struct { void *address; uint32_t size; int32_t prot; } KSegment;
typedef struct { size_t size; char name[256]; KSegment segments[4]; uint32_t segment_count; uint8_t fingerprint[20]; } KModule;
int32_t k_module_list(int32_t *handles, size_t count, size_t *available) __asm__("sceKernelGetModuleList");
int32_t k_module_info(int32_t handle, KModule *info) __asm__("sceKernelGetModuleInfo");
int32_t k_dlsym(int32_t handle, const char *symbol, void **address) __asm__("sceKernelDlsym");
static int kernel_flag(const char *name) {   // a libkernel int(void) by name (not every kit imports these): -1 unknown
    int32_t handles[256];
    size_t n = 0;
    if (k_module_list(handles, 256, &n) != 0) return -1;
    for (size_t i = 0; i < n && i < 256; i++) {
        KModule mi;
        memset(&mi, 0, sizeof mi);
        mi.size = sizeof mi;
        if (k_module_info(handles[i], &mi) != 0 || !strstr(mi.name, "libkernel")) continue;
        void *f = NULL;
        if (k_dlsym(handles[i], name, &f) == 0 && f) return ((int (*)(void))f)() ? 1 : 0;
    }
    return -1;
}
#else
static int kernel_flag(const char *name) { return (void)name, -1; }
#endif
static void machine_log(void) {
    unsigned mhz = ps4_kit_cpu_mhz ? ps4_kit_cpu_mhz() : 0;
    int neo = kernel_flag("sceKernelIsNeoMode"), pro = kernel_flag("sceKernelHasNeoMode");
    early_log("[ps4] machine: %s, Neo mode %s, cores at %u MHz%s; direct memory %llu MiB",
              pro < 0 ? "PS4 (Pro unknown)" : pro ? "PS4 Pro" : "PS4", neo < 0 ? "unknown" : neo ? "on" : "off (the package "
              "does not ask for it)", mhz,
              mhz >= 2000 ? " (Boost Mode)" : pro > 0 ? " (Boost Mode off: Settings > System > Boost Mode raises them to "
              "~2130)" : "", (unsigned long long)(k_direct_size() >> 20));
}

#ifdef FF_PS4_HOST_CHECK
// FF_PS4_REBIND_SELFTEST=1 (port/live/ps4/check_platform_linux.sh): plat_guest_rebind / plat_guest_unbind on the shim's
// direct memory, with a stand-in for RADV's placed map (direct memory mapped MAP_FIXED over the reserved range, a
// second view of it as the GPU's), then exit. "[ps4] rebind selftest: PASS" or the first failed check.
static off_t st_gpu;
static int st_map_ok = 1;
static int st_map(void *ctx) {
    if (!st_map_ok) return 0;
    void *p = ctx;
    return k_map_direct(&p, 1u << 20, K_PROT_RW, K_MAP_FIXED, st_gpu, PG) == 0 && p == ctx;
}
static void st_unmap(void *ctx) {   // VK_MEMORY_UNMAP_RESERVE_BIT_EXT: the range stays reserved
    void *p = ctx;
    k_munmap(p, 1u << 20);
    k_reserve(&p, 1u << 20, K_MAP_FIXED, 0);
}
static void rebind_selftest(void) {
    const uint64_t a = RT_ASLR_END - (64ull << 20), n = 1u << 20;
    volatile uint8_t *m = (volatile uint8_t *)(uintptr_t)a, *g = NULL;
    const char *fail = NULL;
#define ST_CHECK(c, what) do { if (!fail && !(c)) fail = what; } while (0)
    ST_CHECK(plat_reserve(a, n) && plat_commit(a, n), "reserve / commit");
    for (uint64_t i = 0; !fail && i < n / 2; i += 64) m[i] = (uint8_t)(i * 7 + 1);   // a pattern in the first half
    void *gv = NULL;   // the "GPU" memory, and the view the test reads it through
    ST_CHECK(k_alloc_direct(0, (off_t)k_direct_size(), n, PG, 0, &st_gpu) == 0, "gpu alloc");
    ST_CHECK(k_map_direct(&gv, n, K_PROT_RW, 0, st_gpu, PG) == 0, "gpu view");
    g = gv;
    if (!fail) memcpy(gv, (const void *)(uintptr_t)a, n);   // (vk_backend place_pool: the bytes first; backs every page)
    st_map_ok = 0;
    ST_CHECK(!plat_guest_rebind(a, n, st_map, (void *)(uintptr_t)a), "a failing map is refused");
    for (uint64_t i = 0; !fail && i < n / 2; i += 64) ST_CHECK(m[i] == (uint8_t)(i * 7 + 1), "bytes after a refused map");
    ST_CHECK(m[n - 64] == 0, "the second half after a refused map");
    st_map_ok = 1;
    uint64_t in_use = g_pages_in_use;
    ST_CHECK(plat_guest_rebind(a, n, st_map, (void *)(uintptr_t)a), "rebind");
    ST_CHECK(g_pages_in_use == in_use - n / PG, "rebind gives the runtime's pages back");
    ST_CHECK(!plat_guest_rebind(a, n, st_map, (void *)(uintptr_t)a), "a second rebind of the same range is refused");
    for (uint64_t i = 0; !fail && i < n / 2; i += 64) ST_CHECK(m[i] == (uint8_t)(i * 7 + 1), "bytes under the map");
    if (!fail) m[n - 64] = 0x5a, m[100] = 0xa5;
    ST_CHECK(g[n - 64] == 0x5a && g[100] == 0xa5, "CPU writes reach the GPU view");
    if (!fail) g[200] = 0x3c;
    ST_CHECK(m[200] == 0x3c, "GPU writes reach the CPU");
    plat_decommit(a + 4 * PG, PG);   // a page under the map decommitted: zeroed, still the map's
    ST_CHECK(m[4 * PG] == 0 && g[4 * PG] == 0, "a page decommitted under the map reads zero");
    plat_decommit(a + 6 * PG, PG);
    ST_CHECK(plat_commit(a + 6 * PG, PG), "recommit under the map");
    if (!fail) m[6 * PG + 8] = 0x77;
    uint64_t before = g_pages_in_use;
    plat_guest_unbind(a, n, st_unmap, (void *)(uintptr_t)a);
    ST_CHECK(g_pages_in_use == before + n / PG - 1, "unbind backs the range (less the decommitted page)");
    ST_CHECK(m[100] == 0xa5 && m[200] == 0x3c && m[n - 64] == 0x5a && m[6 * PG + 8] == 0x77, "bytes kept by unbind");
    for (uint64_t i = 0; !fail && i < n / 2; i += 64)
        if ((i < 4 * PG || i >= 5 * PG) && (i < 6 * PG || i >= 7 * PG)) ST_CHECK(m[i] == (uint8_t)(i * 7 + 1), "pattern kept by unbind");
    if (!fail) g[300] = 0x11;
    ST_CHECK(m[300] == 0, "after unbind the GPU's memory is not the CPU's");
    ST_CHECK(plat_commit(a + 4 * PG, PG), "commit after unbind");   // (decommitted under the map: lazy again)
    if (!fail) m[4 * PG + 1] = 2;
    ST_CHECK(m[4 * PG + 1] == 2 && m[4 * PG] == 0, "lazy backing after unbind");
    plat_decommit(a, n);
    early_log("[ps4] rebind selftest: %s%s", fail ? "FAIL: " : "PASS", fail ? fail : "");
#undef ST_CHECK
    plat_exit(fail ? 1 : 0);
}

// FF_PS4_BACKING_SELFTEST=1: lazy backing under first touches from many threads at once, then exit. Each round
// commits a fresh 64 KiB block; the threads start together and each writes its own words into all four pages (in a
// different page order), so one thread's fault backs the block (fault_around) while others write. A write that
// reached a page before back() had cleared it is wiped (the 01.06 console crash). Then the block is decommitted: its
// pages go back to the pool holding old words, as the game's do. "[ps4] backing selftest: PASS" or the lost writes.
#define BT_THREADS 8
#define BT_ROUNDS 3000
static _Atomic uint32_t bt_round, bt_done;
static uint64_t bt_block;
static void bt_thread(void *arg) {
    uint64_t t = (uint64_t)(uintptr_t)arg;
    for (uint32_t r = 1; r <= BT_ROUNDS; r++) {
        while (atomic_load_explicit(&bt_round, memory_order_acquire) < r) __builtin_ia32_pause();
        for (uint64_t k = 0; k < 4; k++) {
            uint64_t pg = (k + t) & 3;
            *(volatile uint64_t *)(uintptr_t)(bt_block + pg * PG + t * 64 + (r & 7) * 8) = (uint64_t)r << 8 | t;
        }
        atomic_fetch_add_explicit(&bt_done, 1, memory_order_release);
    }
}
static void backing_selftest(void) {
    const uint64_t a = RT_ASLR_END - (128ull << 20);
    uint64_t lost = 0, first_round = 0;
    int ok = plat_reserve(a, 0x10000) && plat_commit(a, 0x10000);
    bt_block = a;
    PlatThread *th[BT_THREADS];
    for (int t = 0; ok && t < BT_THREADS; t++) th[t] = plat_thread_start(bt_thread, (void *)(uintptr_t)t, "backing", 1u << 20);
    for (uint32_t r = 1; ok && r <= BT_ROUNDS; r++) {
        atomic_store_explicit(&bt_round, r, memory_order_release);
        while (atomic_load_explicit(&bt_done, memory_order_acquire) < r * BT_THREADS) __builtin_ia32_pause();
        for (uint64_t t = 0; t < BT_THREADS; t++)
            for (uint64_t pg = 0; pg < 4; pg++)
                if (*(volatile uint64_t *)(uintptr_t)(a + pg * PG + t * 64 + (r & 7) * 8) != ((uint64_t)r << 8 | t)) {
                    if (!lost) first_round = r;
                    lost++;
                }
        plat_decommit(a, 0x10000);   // (pages back to the pool with these words in them)
        ok = plat_commit(a, 0x10000);
    }
    for (int t = 0; ok && t < BT_THREADS; t++) plat_thread_join(th[t]);
    if (!ok) early_log("[ps4] backing selftest: FAIL: reserve / commit");
    else if (lost) early_log("[ps4] backing selftest: FAIL: %llu of %u writes lost (first in round %llu)",
                             (unsigned long long)lost, BT_ROUNDS * BT_THREADS * 4, (unsigned long long)first_round);
    else early_log("[ps4] backing selftest: PASS (%u rounds of %d threads writing a fresh 64 KiB block)", BT_ROUNDS,
                   BT_THREADS);
    plat_exit(ok && !lost ? 0 : 1);
}
#endif

// ---- before main (after the kit's own constructors, which set up the heap, the crash handler and the boot trace)
__attribute__((constructor(200))) static void ps4_platform_init(void) {
    log_open();
    early_log("[ps4] FF Resonance live runtime (PS4) %s, eboot at %p, direct memory %llu MiB, tsc %llu Hz", FFRL_VERSION,
              (void *)__ehdr_start,
              (unsigned long long)(k_direct_size() >> 20), (unsigned long long)k_tsc_freq());
    plat_mutex_init(&g_mlock);
    g_free = malloc((k_direct_size() / PG + 1) * sizeof *g_free);
    off_t rp = 0;
    if (k_alloc_direct(0, (off_t)k_direct_size(), PHYS_RESERVE, PG, 0, &rp) == 0) g_phys_reserve = (uint64_t)rp;
    void *p = (void *)(uintptr_t)RT_ASLR_BASE;
    int32_t rc = k_reserve(&p, RT_ADDRESS_LIMIT - RT_ASLR_BASE, K_MAP_FIXED | K_MAP_NO_OVERWRITE, 0);
    g_arena_ok = rc == 0 && p == (void *)(uintptr_t)RT_ASLR_BASE && g_free;
    early_log("[ps4] guest window %#llx-%#llx reserved: %s (%#x)", (unsigned long long)RT_ASLR_BASE,
              (unsigned long long)RT_ADDRESS_LIMIT, g_arena_ok ? "yes" : "NO", (unsigned)rc);
    if (ffrl_library_base && ffrl_library_window) {
        g_lib_lo = ffrl_library_base();
        g_lib_hi = g_lib_lo + ffrl_library_window();
        void *l = (void *)(uintptr_t)g_lib_lo;
        rc = k_reserve(&l, g_lib_hi - g_lib_lo, K_MAP_FIXED | K_MAP_NO_OVERWRITE, 0);
        early_log("[ps4] game_full.so window %#llx-%#llx reserved: %s (%#x)", (unsigned long long)g_lib_lo,
                  (unsigned long long)g_lib_hi, rc == 0 && l == (void *)(uintptr_t)g_lib_lo ? "yes" : "NO", (unsigned)rc);
    }
    // Guest threads ask for 256 MiB stacks (kernel.c HOST_STACK): reserved, 256 KiB backed at once, the rest as reached.
    if (ps4_kit_set_lazy_thread_stacks) ps4_kit_set_lazy_thread_stacks(32u << 20, 256u << 10);
    if (ps4_diag_set_signal_stack_size) ps4_diag_set_signal_stack_size(256u << 10);
    install_signals();
    env_load(FFRL_DATA "/env.txt");
    env_load(FFRL_APP0 "/env.txt");
    machine_log();
#ifdef FF_PS4_HOST_CHECK
    const char *rs = plat_getenv("FF_PS4_REBIND_SELFTEST");
    if (rs && *rs == '1') rebind_selftest();
    const char *bs = plat_getenv("FF_PS4_BACKING_SELFTEST");
    if (bs && *bs == '1') backing_selftest();
#endif
}
