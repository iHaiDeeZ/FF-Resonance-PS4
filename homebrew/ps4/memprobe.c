// Memory probe for the FF Resonance live runtime.
//
// v01.01/01.02 found which memory sources let this app run code it wrote itself (direct
// memory mapped RW, then mprotect RX; up to 4 GiB). Those tests are kept behind
// MEMPROBE_EXEC_TESTS. v01.03 answers the address-space questions of the direct guest memory
// design (docs/live-runtime-plan.md, probes P1-P9): which fixed ranges this process can
// reserve, whether direct memory maps MAP_FIXED inside them, at what granularity mapping and
// protection work, whether one physical page can be mapped twice, and what a fault handler
// sees and can repair.
//
// Every result is appended to the launch log before the next step, so a crash still leaves
// the answers that came before it. Every access to memory under test goes through two tiny
// assembly functions (ff_probe_ld/ff_probe_st). A fault in one of them is caught by the
// signal handler, recorded (signal, si_addr, error code), and skipped as if the function had
// returned, so one run produces all answers.
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include <errno.h>

#ifndef MEMPROBE_EXEC_TESTS
#define MEMPROBE_EXEC_TESTS 0  // the v01.01 executable-memory tests (answered, see port/live/elf_loader.h)
#endif

extern int record_status(const char *, int);

#define KB 1024ull
#define MB (1024ull * KB)
#define GB_ (1024ull * MB)
enum { PROT_NONE_ = 0, PROT_R = 1, PROT_W = 2, PROT_X = 4, PROT_RW = 3, PROT_RWX = 7 };
enum { MAP_SHARED_ = 1, MAP_PRIVATE_ = 2, MAP_FIXED_ = 0x10, MAP_NO_OVERWRITE_ = 0x80, MAP_ANON_ = 0x1000 };
#define PAGE16 0x4000ull

int32_t k_alloc_direct(off_t, off_t, size_t, size_t, int32_t, off_t *) __asm__("sceKernelAllocateDirectMemory");
size_t k_direct_size(void) __asm__("sceKernelGetDirectMemorySize");
int32_t k_map_direct(void **, size_t, int32_t, int32_t, off_t, size_t) __asm__("sceKernelMapDirectMemory");
int32_t k_release_direct(off_t, size_t) __asm__("sceKernelReleaseDirectMemory");
int32_t k_avail_flex(size_t *) __asm__("sceKernelAvailableFlexibleMemorySize");
int32_t k_reserve(void **, size_t, int, size_t) __asm__("sceKernelReserveVirtualRange");
int32_t k_map_sys_flex(void **, size_t, int, int, const char *) __asm__("sceKernelMapNamedSystemFlexibleMemory");
int32_t k_map_flex(void **, size_t, int, int, const char *) __asm__("sceKernelMapNamedFlexibleMemory");
int32_t k_munmap(void *, size_t) __asm__("sceKernelMunmap");
int32_t k_mprotect(const void *, size_t, int) __asm__("sceKernelMprotect");
int32_t k_jit_shm(const char *, size_t, int32_t, int32_t *) __asm__("sceKernelJitCreateSharedMemory");
int32_t k_jit_alias(int32_t, int32_t, int32_t *) __asm__("sceKernelJitCreateAliasOfSharedMemory");
int32_t k_close(int32_t) __asm__("sceKernelClose");
int32_t k_vquery(const void *, int32_t, void *, size_t) __asm__("sceKernelVirtualQuery");
int32_t k_qprot(void *, void **, void **, int32_t *) __asm__("sceKernelQueryMemoryProtection");
uint64_t k_tsc(void) __asm__("sceKernelReadTsc");
uint64_t k_tsc_freq(void) __asm__("sceKernelGetTscFrequency");
uint64_t k_process_time(void) __asm__("sceKernelGetProcessTime");
int32_t k_enable_alias(void) __asm__("sceKernelEnableDmemAliasing");
#ifdef MEMPROBE_HOST
void *k_mmap(void *, size_t, int, int, int, off_t) __asm__("host_mmap");
#else
void *k_mmap(void *, size_t, int, int, int, off_t) __asm__("mmap");
#endif

// FreeBSD's sigaction layout, independent of the libc headers in use.
struct Sigaction { void (*handler)(int, void *, void *); int flags; uint32_t mask[4]; };
#ifdef MEMPROBE_HOST
// Linux check (see the host shim): Linux siginfo/ucontext layout, sigaction translated.
int k_sigaction(int, const struct Sigaction *, struct Sigaction *) __asm__("host_sigaction");
enum { MCONTEXT = 40, SI_CODE = 8, SI_ADDR = 16,
       R_RAX = 13, R_RSP = 15, R_RIP = 16, R_ERR = 19, R_TRAPNO = 20, R_FADDR = 22 };
#else
int k_sigaction(int, const struct Sigaction *, struct Sigaction *) __asm__("sigaction");
// ucontext -> mcontext measured on hardware (ps4-kit); FreeBSD mcontext indices (mc_onstack = 0).
enum { MCONTEXT = 0x40, SI_CODE = 8, SI_ADDR = 24,
       R_RAX = 7, R_TRAPNO = 16, R_FADDR = 17, R_ERR = 19, R_RIP = 20, R_RSP = 23 };
#endif
enum { SIGBUS_ = 10, SIGSEGV_ = 11, SA_SIGINFO_ = 0x40 };
enum { RIP = R_RIP, RSP = R_RSP };

// ---- log lines ------------------------------------------------------------------------------
// printf-style subset: %s %d %u %x with l/ll, zero padding and width. "%llx" prints 0x....
static char *put_num(char *p, char *end, uint64_t v, int base, int width, int neg) {
    char digits[24]; int n = 0;
    do { digits[n++] = "0123456789abcdef"[v % (unsigned)base]; v /= (unsigned)base; } while (v);
    if (neg && p < end) *p++ = '-';
    if (base == 16 && p + 2 < end) { *p++ = '0'; *p++ = 'x'; }
    while (width-- > n && p < end) *p++ = '0';
    while (n && p < end) *p++ = digits[--n];
    return p;
}

__attribute__((format(printf, 2, 3)))
static int lf(int value, const char *fmt, ...) {
    char line[240];
    char *p = line, *end = line + sizeof(line) - 1;
    va_list ap;
    va_start(ap, fmt);
    for (; *fmt && p < end; ++fmt) {
        if (*fmt != '%') { *p++ = *fmt; continue; }
        ++fmt;
        int width = 0, longs = 0;
        if (*fmt == '0') ++fmt;
        while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        while (*fmt == 'l') { ++longs; ++fmt; }
        switch (*fmt) {
        case 's': for (const char *s = va_arg(ap, const char *); *s && p < end; ) *p++ = *s++; break;
        case 'd': {
            int64_t v = longs ? va_arg(ap, long long) : va_arg(ap, int);
            p = put_num(p, end, v < 0 ? (uint64_t)-v : (uint64_t)v, 10, width, v < 0);
            break;
        }
        case 'u': case 'x': {
            uint64_t v = longs ? va_arg(ap, unsigned long long) : va_arg(ap, unsigned);
            p = put_num(p, end, v, *fmt == 'x' ? 16 : 10, width, 0);
            break;
        }
        case '%': *p++ = '%'; break;
        default: if (!*fmt) --fmt; break;
        }
    }
    va_end(ap);
    *p = 0;
    return record_status(line, value);
}
typedef unsigned long long ull;
#define U(x) ((ull)(uintptr_t)(x))

// ---- fault catching -------------------------------------------------------------------------
// The only instructions that touch memory under test: a fault at either is skipped as if the
// function had returned (rax = FAULT_MARK).
__asm__(".text\n.p2align 4\n"
        ".globl ff_probe_ld\n.hidden ff_probe_ld\n.type ff_probe_ld,@function\n"
        "ff_probe_ld:\n\tmovq (%rdi), %rax\n\tret\n.size ff_probe_ld, .-ff_probe_ld\n"
        ".p2align 4\n"
        ".globl ff_probe_st\n.hidden ff_probe_st\n.type ff_probe_st,@function\n"
        "ff_probe_st:\n\tmovq %rsi, (%rdi)\n\tret\n.size ff_probe_st, .-ff_probe_st\n");
__attribute__((visibility("hidden"))) uint64_t ff_probe_ld(uintptr_t);
__attribute__((visibility("hidden"))) void ff_probe_st(uintptr_t, uint64_t);
#define FAULT_MARK 0xfa017fa017fa017full

// What the last fault looked like.
static volatile struct { int count, sig, code; uint64_t addr, faddr, err, trapno, rip; } F;
// P7: repair in the handler and resume (1: mprotect RW, 2: map direct memory) instead of skipping.
static volatile int fix_mode, fix_rc, fix_unmap_rc;
static volatile uintptr_t fix_page;
static volatile off_t fix_phys;
static struct Sigaction saved_segv, saved_bus;

static void fault_handler(int sig, void *info, void *context) {
    uint64_t *regs = (uint64_t *)((char *)context + MCONTEXT);
    F.count++;
    F.sig = sig;
    F.code = *(const int *)((const char *)info + SI_CODE);
    F.addr = *(const uint64_t *)((const char *)info + SI_ADDR);
    F.faddr = regs[R_FADDR];
    F.err = regs[R_ERR];
    F.trapno = regs[R_TRAPNO] & 0xffffffffu;
    F.rip = regs[R_RIP];
    if (fix_mode && F.count <= 2) {
        if (fix_mode == 1) {
            fix_rc = k_mprotect((void *)fix_page, PAGE16, PROT_RW);
        } else {
            void *p = (void *)fix_page;
            fix_rc = k_map_direct(&p, PAGE16, PROT_RW, MAP_FIXED_, fix_phys, PAGE16);
            if (fix_rc != 0) {  // a reservation may have to be removed first
                fix_unmap_rc = k_munmap((void *)fix_page, PAGE16);
                p = (void *)fix_page;
                fix_rc = k_map_direct(&p, PAGE16, PROT_RW, MAP_FIXED_, fix_phys, PAGE16);
            }
            if (fix_rc == 0 && p != (void *)fix_page) fix_rc = -2;
        }
        if (fix_rc == 0) return;  // resume: the faulting instruction runs again
    }
    if (F.rip == (uintptr_t)ff_probe_ld || F.rip == (uintptr_t)ff_probe_st) {
        regs[R_RIP] = *(const uint64_t *)regs[R_RSP];  // as if the ret had run
        regs[R_RSP] += 8;
        regs[R_RAX] = FAULT_MARK;
        return;
    }
    k_sigaction(SIGSEGV_, &saved_segv, NULL);  // some other fault: let it crash normally
    k_sigaction(SIGBUS_, &saved_bus, NULL);
}

static void catch_faults(int on) {
    if (on) {
        struct Sigaction action = {fault_handler, SA_SIGINFO_, {0}};
        k_sigaction(SIGSEGV_, &action, &saved_segv);
        k_sigaction(SIGBUS_, &action, &saved_bus);
    } else {
        k_sigaction(SIGSEGV_, &saved_segv, NULL);
        k_sigaction(SIGBUS_, &saved_bus, NULL);
    }
}

// Returns the number of faults (0: the access worked).
static int try_ld(uintptr_t a, uint64_t *out) {
    F.count = 0;
    uint64_t v = ff_probe_ld(a);
    if (out) *out = v;
    return F.count;
}
static int try_st(uintptr_t a, uint64_t v) {
    F.count = 0;
    ff_probe_st(a, v);
    return F.count;
}
static void log_fault(const char *what, uintptr_t expect) {
    lf(F.count, "%s fault sig %d code %d si_addr %llx (%s) mc_addr %llx err %llx trapno %llu rip %s",
       what, F.sig, F.code, U(F.addr), F.addr == expect ? "exact" : "differs", U(F.faddr), U(F.err),
       U(F.trapno), F.rip == (uintptr_t)ff_probe_ld ? "probe_ld" : F.rip == (uintptr_t)ff_probe_st ? "probe_st" : "other");
}

// Pattern test: the first and last qword of every 4 KiB page of [a, a+len), written then read.
static int pattern_test(const char *what, uintptr_t a, size_t len, uint64_t seed) {
    unsigned wfault = 0, rfault = 0, bad = 0, n = 0;
    for (uintptr_t p = a; p < a + len; p += 4096) {
        wfault += try_st(p, p ^ seed) != 0;
        wfault += try_st(p + 4088, (p + 4088) ^ seed) != 0;
        n += 2;
    }
    for (uintptr_t p = a; p < a + len; p += 4096) {
        uint64_t v0 = 0, v1 = 0;
        rfault += try_ld(p, &v0) != 0;
        rfault += try_ld(p + 4088, &v1) != 0;
        bad += (v0 != (p ^ seed)) + (v1 != ((p + 4088) ^ seed));
    }
    int ok = !wfault && !rfault && !bad;
    lf(ok ? 0 : -1, "%s readback %llx+%llx: %u words, %u write faults, %u read faults, %u wrong",
       what, U(a), U(len), n, wfault, rfault, bad);
    return ok;
}

// ---- address space bookkeeping ----------------------------------------------------------------
struct VQInfo {  // SceKernelVirtualQueryInfo, 0x48 bytes
    uint64_t start, end;
    int64_t offset;
    int32_t prot, type;
    uint8_t flags;  // 1 flexible, 2 direct, 4 stack, 8 pooled, 16 committed
    char name[32];
};
enum { VQ_FIND_NEXT = 1 };

static struct { uintptr_t base; size_t len; } res[16];
static int nres;
static void add_res(uintptr_t base, size_t len) { if (nres < 16) { res[nres].base = base; res[nres].len = len; ++nres; } }
static int in_res(uintptr_t a, size_t len) {
    for (int i = 0; i < nres; ++i)
        if (a >= res[i].base && a + len <= res[i].base + res[i].len) return 1;
    return 0;
}

static uintptr_t down16(uintptr_t a) { return a & ~(uintptr_t)(PAGE16 - 1); }
static uintptr_t up16(uintptr_t a) { return (a + PAGE16 - 1) & ~(uintptr_t)(PAGE16 - 1); }

// No mapping of any kind in [a, a+len)?
static int range_free(uintptr_t a, size_t len) {
    void *s = NULL, *e = NULL; int32_t prot = 0;
    if (k_qprot((void *)a, &s, &e, &prot) == 0) return 0;
    struct VQInfo info;
    memset(&info, 0, sizeof(info));
    if (k_vquery((void *)a, VQ_FIND_NEXT, &info, sizeof(info)) != 0) return 1;  // nothing at or above a
    return info.start >= a + len || info.end <= a;
}

static void describe(const char *what, uintptr_t a) {
    struct VQInfo info;
    memset(&info, 0, sizeof(info));
    int rc = k_vquery((void *)a, 0, &info, sizeof(info));
    void *s = NULL, *e = NULL; int32_t prot = -1;
    int qrc = k_qprot((void *)a, &s, &e, &prot);
    info.name[31] = 0;
    lf(rc, "%s %llx: vquery %llx-%llx prot %x type %d flags %x name '%s' | qprot rc %x %llx-%llx prot %x",
       what, U(a), U(info.start), U(info.end), (unsigned)info.prot, info.type, (unsigned)info.flags, info.name,
       (unsigned)qrc, U(s), U(e), (unsigned)prot);
}

static void reserve_back(uintptr_t a, size_t len) {
    void *p = (void *)a;
    int rc = k_reserve(&p, len, MAP_FIXED_, 0);
    if (rc != 0 || p != (void *)a) lf(rc, "reserve back %llx+%llx failed -> %llx", U(a), U(len), U(p));
}

// MAP_FIXED direct memory at `want`. Inside one of our reservations: first straight over the
// reservation, then (if refused) after unmapping that part of it. Outside: only where nothing
// is mapped, with MAP_NO_OVERWRITE.
static int over_res_ok = -1;  // -1 untested, 1 mapping over a reservation works, 0 needs munmap
static int map_fixed(const char *what, uintptr_t want, size_t len, int prot, off_t phys, size_t align) {
    void *p = (void *)want;
    int rc;
    if (in_res(want, len)) {
        rc = k_map_direct(&p, len, prot, MAP_FIXED_, phys, align);
        lf(rc, "%s map over reservation at %llx len %llx phys %llx align %llx -> %llx",
           what, U(want), U(len), U(phys), U(align), U(p));
        if (rc == 0 && p == (void *)want) { if (over_res_ok < 0) over_res_ok = 1; return 1; }
        if (rc == 0) k_munmap(p, len);
        if (over_res_ok < 0) over_res_ok = 0;
        uintptr_t lo = down16(want), hi = up16(want + len);
        int urc = k_munmap((void *)lo, hi - lo);
        p = (void *)want;
        rc = k_map_direct(&p, len, prot, MAP_FIXED_, phys, align);
        lf(rc, "%s map after munmap (rc %x) at %llx -> %llx", what, (unsigned)urc, U(want), U(p));
        if (rc == 0 && p == (void *)want) return 1;
        if (rc == 0) k_munmap(p, len);
        reserve_back(lo, hi - lo);
        return 0;
    }
    if (!range_free(want, len)) { lf(-1, "%s %llx+%llx is in use: skipped", what, U(want), U(len)); return 0; }
    rc = k_map_direct(&p, len, prot, MAP_FIXED_ | MAP_NO_OVERWRITE_, phys, align);
    lf(rc, "%s map fixed no-overwrite at %llx len %llx phys %llx -> %llx", what, U(want), U(len), U(phys), U(p));
    if (rc == 0 && p == (void *)want) return 1;
    if (rc == 0) k_munmap(p, len);
    return 0;
}

static void unmap_fixed(uintptr_t a, size_t len) {
    uintptr_t lo = down16(a), hi = up16(a + len);
    k_munmap((void *)lo, hi - lo);
    if (in_res(lo, hi - lo)) reserve_back(lo, hi - lo);
}

// ---- P1 -------------------------------------------------------------------------------------
static void p1_map(void) {
    // The plan asks for 0-0x10000000000; the scan goes on to the top of the user range.
    lf(0, "P1 virtual address map 0-0x800000000000 (sceKernelVirtualQuery, merged runs)");
    uintptr_t at = 0;
    struct VQInfo cur, run;
    int have = 0, lines = 0, entries = 0, rc = 0;
    memset(&run, 0, sizeof(run));
    for (int guard = 0; guard < 8192 && at < 0x800000000000ull; ++guard) {
        memset(&cur, 0, sizeof(cur));
        if ((rc = k_vquery((void *)at, VQ_FIND_NEXT, &cur, sizeof(cur))) != 0) {
            if (entries == 0 && at < 0x10000) {  // address 0 refused as a start: try from 64 KiB
                lf(rc, "P1 vquery from %llx refused, retrying from 0x10000", U(at));
                at = 0x10000;
                continue;
            }
            break;
        }
        ++entries;
        cur.name[31] = 0;
        if (have && cur.start == run.end && cur.prot == run.prot && cur.type == run.type &&
            cur.flags == run.flags && !strcmp(cur.name, run.name)) {
            run.end = cur.end;
        } else {
            if (have && lines < 300) {
                lf(0, "P1 %llx-%llx %u KiB prot %x type %d flags %x '%s'", U(run.start), U(run.end),
                   (unsigned)((run.end - run.start) / KB), (unsigned)run.prot, run.type, (unsigned)run.flags, run.name);
                ++lines;
            }
            run = cur; have = 1;
        }
        if (cur.end <= at) break;
        at = cur.end;
    }
    if (have && lines < 300)
        lf(0, "P1 %llx-%llx %u KiB prot %x type %d flags %x '%s'", U(run.start), U(run.end),
           (unsigned)((run.end - run.start) / KB), (unsigned)run.prot, run.type, (unsigned)run.flags, run.name);
    lf(rc, "P1 end: %d entries, stopped at %llx", entries, U(at));
    // Where this process's own pieces are.
    int local = 0;
    extern void ff_mem_probe(char *);
    describe("P1 eboot code", (uintptr_t)&ff_mem_probe);
    describe("P1 eboot data", (uintptr_t)&nres);
    describe("P1 stack", (uintptr_t)&local);
    describe("P1 libc strlen", (uintptr_t)&strlen);
    static const uint64_t anchors[] = {0x20000000ull, 0x200000000ull, 0x800000000ull, 0x1000000000ull,
                                       0x5fc1350000ull, 0x7000000000ull, 0x8000000000ull, 0xfc00000000ull};
    for (unsigned i = 0; i < sizeof(anchors) / sizeof(*anchors); ++i) describe("P1 anchor", anchors[i]);
}

// ---- P2 -------------------------------------------------------------------------------------
static uintptr_t gbase;   // GUEST_BASE reservation (0: none)
static size_t gsize;
static int id_7000, id_hid, id_1000, id_low;  // identity windows reserved

// allow_plain: if MAP_NO_OVERWRITE is refused and nothing is mapped there, plain MAP_FIXED.
static int reserve_fixed(const char *what, uintptr_t a, size_t len, int keep, int allow_plain) {
    int free_ = range_free(a, len);
    if (!free_) lf(-1, "%s %llx+%llx: something is mapped there already", what, U(a), U(len));
    void *p = (void *)a;
    int rc = k_reserve(&p, len, MAP_FIXED_ | MAP_NO_OVERWRITE_, 0);
    lf(rc, "%s reserve fixed+no-overwrite %llx len %llx (%llu MiB) -> %llx", what, U(a), U(len), U(len / MB), U(p));
    if (rc != 0 && allow_plain && free_) {
        p = (void *)a;
        rc = k_reserve(&p, len, MAP_FIXED_, 0);
        lf(rc, "%s reserve plain fixed %llx len %llx -> %llx", what, U(a), U(len), U(p));
    }
    int ok = rc == 0 && p == (void *)a;
    if (rc == 0 && !ok) k_munmap(p, len);
    if (ok && keep) add_res(a, len);
    if (ok && !keep) lf(k_munmap(p, len), "%s released", what);
    return ok;
}

static void p2_reserve(void) {
    lf(0, "P2 reservations");
    // Where the kernel puts a large reservation of its own choosing.
    void *p = NULL;
    int rc = k_reserve(&p, 512 * GB_, 0, 2 * MB);
    lf(rc, "P2 reserve 512 GiB anywhere -> %llx", U(p));
    if (rc == 0) k_munmap(p, 512 * GB_);
    p = (void *)0x8000000000ull;
    rc = k_reserve(&p, 64 * GB_, 0, 2 * MB);
    lf(rc, "P2 reserve 64 GiB with hint 0x8000000000 (not fixed) -> %llx", U(p));
    if (rc == 0) k_munmap(p, 64 * GB_);
    // An alternative GUEST_BASE low in the app area.
    reserve_fixed("P2 alt base", 0x1000000000ull, 512 * GB_, 0, 0);
    // GUEST_BASE = 0x8000000000. The SDK's app area is said to end at 0xfc00000000 (496 GiB above it).
    static const uint64_t sizes[] = {512 * GB_, 0x7c00000000ull, 256 * GB_, 64 * GB_};
    for (unsigned i = 0; i < 4 && !gbase; ++i)
        if (reserve_fixed("P2 GUEST_BASE", 0x8000000000ull, sizes[i], 1, i == 3)) { gbase = 0x8000000000ull; gsize = sizes[i]; }
    lf(gbase ? 0 : -1, "P2 GUEST_BASE %llx size %llu GiB", U(gbase), U(gsize / GB_));
    // Identity windows of the guest layout.
    id_7000 = reserve_fixed("P2 identity modules", 0x7000000000ull, 0x0B100000ull, 1, 1);
    id_hid = reserve_fixed("P2 identity HID", 0x5fc1350000ull, 256 * KB, 1, 1);
    id_1000 = reserve_fixed("P2 identity 0x1000000000", 0x1000000000ull, 1 * GB_, 1, 0);
    id_low = reserve_fixed("P2 identity low stacks", 0x20000000ull, 0x12000000ull, 1, 0);
    if (gbase) describe("P2 inside GUEST_BASE reservation", gbase + 0x7000000000ull);
}

// ---- P3-P7 ----------------------------------------------------------------------------------
static off_t phys0;        // 64 MiB of direct memory
static int have_phys;
static uintptr_t work;     // a 16 MiB RW mapping used by P4-P9 (guest 0x7000000000)
static uintptr_t mapped_a, mapped_b, mapped_c;
static uintptr_t scratch;  // reserved, unmapped space for P4-P7 (1 MiB slots)
#define SLOT(n) (scratch + (uintptr_t)(n) * MB)
#define SPHYS(n) (phys0 + (off_t)(48 * MB) + (off_t)(n) * (off_t)(256 * KB))  // 64 small pieces

static void p3_fixed(void) {
    lf(0, "P3 direct memory MAP_FIXED with readback");
    have_phys = k_alloc_direct(0, (off_t)k_direct_size(), 64 * MB, 2 * MB, 0, &phys0) == 0;
    lf(have_phys ? 0 : -1, "P3 allocate 64 MiB direct memory -> phys %llx", U(phys0));
    if (!have_phys) return;
    if (gbase && gsize > 0x7000000000ull + 16 * MB) {
        if (map_fixed("P3 A GB+0x7000000000", gbase + 0x7000000000ull, 16 * MB, PROT_RW, phys0, PAGE16)) {
            mapped_a = gbase + 0x7000000000ull;
            pattern_test("P3 A", mapped_a, 16 * MB, 0xa5a5000000000000ull);
            describe("P3 A", mapped_a);
        }
    } else {
        lf(-1, "P3 A skipped: GUEST_BASE reservation too small for GB+0x7000000000");
    }
    if (gbase) {
        if (map_fixed("P3 B GB+0x20000000", gbase + 0x20000000ull, 16 * MB, PROT_RW, phys0 + (off_t)(16 * MB), PAGE16)) {
            mapped_b = gbase + 0x20000000ull;
            pattern_test("P3 B", mapped_b, 16 * MB, 0xb4b4000000000000ull);
        }
    }
    if (map_fixed("P3 C identity 0x7000000000", 0x7000000000ull, 16 * MB, PROT_RW, phys0 + (off_t)(32 * MB), PAGE16)) {
        mapped_c = 0x7000000000ull;
        pattern_test("P3 C", mapped_c, 16 * MB, 0xc3c3000000000000ull);
        describe("P3 C", mapped_c);
    }
    work = mapped_a ? mapped_a : mapped_c ? mapped_c : mapped_b;
    if (gbase && gsize > 0x7200000000ull) scratch = gbase + 0x7100000000ull;
    else if (gbase && gsize > 0x200000000ull) scratch = gbase + 0x100000000ull;
    else if (id_7000) scratch = 0x7000000000ull + 0x4000000ull;  // inside the 177 MiB identity window
    lf(0, "P3 work mapping %llx, scratch %llx, map over reservation %s", U(work), U(scratch),
       over_res_ok > 0 ? "works" : over_res_ok == 0 ? "refused (munmap first)" : "untested");
}

static unsigned store_mask(uintptr_t base, const unsigned *offs, unsigned n, uint64_t v) {
    unsigned mask = 0;
    for (unsigned i = 0; i < n; ++i) if (try_st(base + offs[i], v)) mask |= 1u << i;
    return mask;
}

static int p4_ro4k = -1, p4_ro16k = -1, p4_fix4k = -1;

static void p4_alignment(void) {
    lf(0, "P4 alignment and protection granularity");
    if (scratch && have_phys) {
        // 4 KiB-aligned (not 16 KiB) virtual address, 16 KiB-aligned physical offset.
        static const size_t aligns[] = {PAGE16, 4096, 0};
        for (unsigned i = 0; i < 3; ++i) {
            uintptr_t a = SLOT(0) + 0x1000;
            lf(0, "P4 map 16 KiB at 4 KiB-aligned %llx, align arg %llx", U(a), U(aligns[i]));
            if (map_fixed("P4 va4k", a, PAGE16, PROT_RW, SPHYS(0), aligns[i])) {
                p4_fix4k = 1;
                pattern_test("P4 va4k", a, PAGE16, 0x4444000000000000ull);
                describe("P4 va4k", a);
                unmap_fixed(a, PAGE16 + 0x1000);
                break;
            }
            p4_fix4k = 0;
        }
        // 16 KiB-aligned address, 4 KiB-aligned (not 16 KiB) physical offset.
        uintptr_t b = SLOT(1);
        if (map_fixed("P4 phys4k", b, PAGE16, PROT_RW, SPHYS(1) + 0x1000, PAGE16)) {
            pattern_test("P4 phys4k", b, PAGE16, 0x4545000000000000ull);
            unmap_fixed(b, PAGE16);
        }
        // 4 KiB length at a 16 KiB-aligned address.
        uintptr_t c = SLOT(2);
        if (map_fixed("P4 len4k", c, 4096, PROT_RW, SPHYS(2), PAGE16)) {
            pattern_test("P4 len4k", c, 4096, 0x4646000000000000ull);
            uint64_t v = 0;
            lf(try_ld(c + 4096, &v), "P4 len4k: load 4 KiB past a 4 KiB mapping (faults: %llx)", U(c + 4096));
            describe("P4 len4k", c);
            unmap_fixed(c, PAGE16);
        }
    }
    if (!work) { lf(-1, "P4 protection tests skipped: no work mapping"); return; }
    uintptr_t s = work + MB;
    static const unsigned offs4[] = {0x0, 0x1000, 0x2000, 0x3000, 0x4000};
    int rc = k_mprotect((void *)(s + 0x1000), 0x1000, PROT_R);
    unsigned m = store_mask(s, offs4, 5, 0x77);
    lf(rc, "P4 mprotect R 4 KiB at +0x1000: stores faulting at +0,+1000,+2000,+3000,+4000 mask %x", m);
    if (m & 2) log_fault("P4 4 KiB RO store", s + 0x1000);
    describe("P4 after 4 KiB mprotect", s + 0x1000);
    p4_ro4k = rc != 0 ? -2 : (int)m;
    lf(k_mprotect((void *)s, PAGE16, PROT_RW), "P4 restore RW 16 KiB; store at +0x1000 faults: %d", try_st(s + 0x1000, 1));
    static const unsigned offs16[] = {0x7ff8, 0x8000, 0xbff8, 0xc000};
    rc = k_mprotect((void *)(s + 0x8000), PAGE16, PROT_R);
    m = store_mask(s, offs16, 4, 0x78);
    uint64_t v = 0;
    int rf = try_ld(s + 0x8000, &v);
    lf(rc, "P4 mprotect R 16 KiB at +0x8000: stores faulting at +7ff8,+8000,+bff8,+c000 mask %x, load faults %d", m, rf);
    p4_ro16k = rc != 0 ? -2 : (int)m;
    describe("P4 after 16 KiB mprotect", s + 0x8000);
    lf(k_mprotect((void *)(s + 0x8000), PAGE16, PROT_RW), "P4 restore RW; store faults: %d", try_st(s + 0x8000, 2));
    rc = k_mprotect((void *)(s + 0x10000), PAGE16, PROT_NONE_);
    rf = try_ld(s + 0x10000, &v);
    lf(rc, "P4 mprotect none 16 KiB: load faults %d", rf);
    if (rf) log_fault("P4 none load", s + 0x10000);
    lf(k_mprotect((void *)(s + 0x10000), PAGE16, PROT_RW), "P4 restore RW; load faults: %d", try_ld(s + 0x10000, &v));
}

static int p5_alias = -1, p5_alias_enabled = -1, p5_rwrx = -1;

// Writes "mov eax, 0x5a5a; ret" through `write` and calls it at `exec`.
static volatile uintptr_t probe_code;
static volatile int probe_faulted;
static struct Sigaction old_segv, old_bus;
static void probe_handler(int sig, void *info, void *context) {
    (void)sig; (void)info;
    uint64_t *regs = (uint64_t *)((char *)context + MCONTEXT);
    if (probe_code && regs[RIP] == probe_code) {
        regs[RIP] = *(const uint64_t *)regs[RSP];  // as if the ret had run
        regs[RSP] += 8;
        probe_faulted = 1;
        return;
    }
    k_sigaction(SIGSEGV_, &old_segv, NULL);  // some other fault: let it crash normally
    k_sigaction(SIGBUS_, &old_bus, NULL);
}
static int protect_rx;  // DIRECT_MPROTECT: make the page read/execute after writing
static int runs_code(void *exec, void *write) {
    static const unsigned char code[] = {0xB8, 0x5A, 0x5A, 0x00, 0x00, 0xC3};
    memcpy(write, code, sizeof(code));
    __builtin_ia32_mfence();
    if (protect_rx) {
        int rc = k_mprotect((void *)((uintptr_t)exec & ~4095ull), 4096, PROT_R | PROT_X);
        if (rc) { record_status("direct mprotect rx refused", rc); return 0; }
    }
    struct Sigaction action = {probe_handler, SA_SIGINFO_, {0}};
    probe_faulted = 0;
    probe_code = (uintptr_t)exec;
    k_sigaction(SIGSEGV_, &action, &old_segv);
    k_sigaction(SIGBUS_, &action, &old_bus);
    int (*volatile fn)(void) = (int (*)(void))exec;
    int value = fn();
    k_sigaction(SIGSEGV_, &old_segv, NULL);
    k_sigaction(SIGBUS_, &old_bus, NULL);
    probe_code = 0;
    return !probe_faulted && value == 0x5a5a;
}

static int alias_check(const char *what, uintptr_t a, uintptr_t b) {
    uint64_t v1 = 0, v2 = 0;
    int f = try_st(a + 64, 0x1111222233334444ull) + try_ld(b + 64, &v1);
    f += try_st(b + 128, 0x5555666677778888ull) + try_ld(a + 128, &v2);
    int ok = !f && v1 == 0x1111222233334444ull && v2 == 0x5555666677778888ull;
    lf(ok ? 0 : -1, "%s coherence %llx<->%llx: %s (faults %d, read %llx %llx)", what, U(a), U(b),
       ok ? "coherent" : "NOT coherent", f, U(v1), U(v2));
    return ok;
}

static void p5_alias_test(void) {
    lf(0, "P5 one physical page at two addresses");
    if (!scratch || !have_phys) { lf(-1, "P5 skipped: no scratch space or direct memory"); return; }
    uintptr_t a = SLOT(4), b = SLOT(5);
    if (!map_fixed("P5 first view", a, PAGE16, PROT_RW, SPHYS(4), PAGE16)) return;
    p5_alias = map_fixed("P5 second view (aliasing off)", b, PAGE16, PROT_RW, SPHYS(4), PAGE16);
    if (p5_alias) {
        alias_check("P5", a, b);
    } else {
        int rc = k_enable_alias();
        p5_alias_enabled = rc == 0;
        lf(rc, "P5 sceKernelEnableDmemAliasing");
        p5_alias = map_fixed("P5 second view (aliasing on)", b, PAGE16, PROT_RW, SPHYS(4), PAGE16);
        if (p5_alias) alias_check("P5", a, b);
    }
    if (p5_alias) {
        // Separate write and execute views (refused in v01.01 without aliasing).
        uintptr_t x = SLOT(6);
        p5_rwrx = 0;
        if (map_fixed("P5 RX view", x, PAGE16, PROT_R | PROT_X, SPHYS(4), PAGE16)) {
            int runs = runs_code((void *)x, (void *)a);
            p5_rwrx = runs;
            lf(runs ? 0 : -1, "P5 code written through RW view %s through RX view", runs ? "runs" : "faults");
            unmap_fixed(x, PAGE16);
        }
        unmap_fixed(b, PAGE16);
    }
    unmap_fixed(a, PAGE16);
}

static int p6_remap = -1, p6_replace = -1;

static void p6_remap_test(void) {
    lf(0, "P6 unmap and remap inside a fixed mapping");
    if (!work || !have_phys) { lf(-1, "P6 skipped"); return; }
    uintptr_t h = work + 2 * MB;
    for (uintptr_t p = h - PAGE16; p < h + 2 * PAGE16; p += 8) try_st(p, p ^ 0x6666ull);
    int rc = k_munmap((void *)h, PAGE16);
    uint64_t v = 0;
    int f = try_ld(h, &v);
    lf(rc, "P6 munmap 16 KiB at %llx; load there faults %d", U(h), f);
    if (f) log_fault("P6 hole load", h);
    describe("P6 hole", h);
    void *p = (void *)h;
    rc = k_map_direct(&p, PAGE16, PROT_RW, MAP_FIXED_, SPHYS(8), PAGE16);
    lf(rc, "P6 map other physical %llx into the hole -> %llx", U(SPHYS(8)), U(p));
    p6_remap = rc == 0 && p == (void *)h && pattern_test("P6 hole", h, PAGE16, 0x6767000000000000ull);
    uint64_t lo = 0, hi = 0;
    try_ld(h - 8, &lo);
    try_ld(h + PAGE16, &hi);
    lf(lo == ((h - 8) ^ 0x6666ull) && hi == ((h + PAGE16) ^ 0x6666ull) ? 0 : -1,
       "P6 neighbours intact: below %llx above %llx", U(lo), U(hi));
    // Replace a mapped page without unmapping first.
    uintptr_t r = work + 3 * MB;
    try_st(r, 0x1234567812345678ull);
    p = (void *)r;
    rc = k_map_direct(&p, PAGE16, PROT_RW, MAP_FIXED_, SPHYS(9), PAGE16);
    v = 0;
    try_ld(r, &v);
    p6_replace = rc == 0 && p == (void *)r;
    lf(rc, "P6 MAP_FIXED over a live mapping -> %llx; old value %s (read %llx)", U(p),
       v == 0x1234567812345678ull ? "still there" : "gone", U(v));
}

static int p7_si_addr = -1, p7_err_write = -1, p7_resume_prot = -1, p7_resume_map = -1;

static void p7_handler_test(void) {
    lf(0, "P7 fault handler: si_addr and resume");
    if (scratch) {
        uintptr_t u = SLOT(10) + 0x123;  // reserved, not mapped
        uint64_t v = 0;
        int f = try_ld(u, &v);
        lf(f, "P7 load from reserved unmapped %llx: faults %d value %llx", U(u), f, U(v));
        if (f) { log_fault("P7 load", u); p7_si_addr = F.addr == u; }
        uint64_t read_err = F.err;
        f = try_st(u + 8, 1);
        if (f) { log_fault("P7 store", u + 8); p7_err_write = (F.err & 2) && !(read_err & 2); }
    }
    uintptr_t outside = 0x6f00000040ull;  // below the identity window, outside every reservation
    uint64_t v = 0;
    if (in_res(outside, 8) || !range_free(down16(outside), PAGE16)) lf(0, "P7 %llx is in use: not probed", U(outside));
    else if (!try_ld(outside, &v)) lf(0, "P7 unmapped %llx is readable", U(outside));
    else log_fault("P7 load outside reservations", outside);
    if (work) {
        uintptr_t ro = work + 4 * MB;
        try_st(ro + 16, 0);
        int rc = k_mprotect((void *)ro, PAGE16, PROT_R);
        int f = try_st(ro + 16, 1);
        if (f) log_fault("P7 store to read-only", ro + 16);
        fix_page = ro; fix_rc = -1; fix_mode = 1;
        f = try_st(ro + 16, 0x7777777777777777ull);
        fix_mode = 0;
        try_ld(ro + 16, &v);
        p7_resume_prot = f == 1 && fix_rc == 0 && v == 0x7777777777777777ull;
        lf(rc, "P7 resume after mprotect in handler: %d handler calls, fix rc %x, value %llx -> %s",
           f, (unsigned)fix_rc, U(v), p7_resume_prot ? "resumed" : "did not resume");
    }
    if (scratch && have_phys) {
        uintptr_t hole = SLOT(11);
        fix_page = hole; fix_phys = SPHYS(11); fix_rc = -1; fix_unmap_rc = -1; fix_mode = 2;
        int f = try_st(hole + 0x40, 0x8888888888888888ull);
        fix_mode = 0;
        v = 0;
        int f2 = try_ld(hole + 0x40, &v);
        p7_resume_map = f == 1 && fix_rc == 0 && !f2 && v == 0x8888888888888888ull;
        lf(fix_rc, "P7 resume after mapping direct memory in handler: %d handler calls, munmap rc %x, value %llx -> %s",
           f, (unsigned)fix_unmap_rc, U(v), p7_resume_map ? "resumed" : "did not resume");
        if (fix_rc == 0) unmap_fixed(hole, PAGE16);
    }
}

// ---- P9 -------------------------------------------------------------------------------------
#define GUEST_WINDOW 0x7000000000ull
uintptr_t ff_page_table[1024];  // guest 16 KiB page -> host page, for a 16 MiB window
uint64_t ff_table_base, ff_table_pages;
uintptr_t ff_guest_base;

__attribute__((noinline)) uint64_t ff_guest_load(uint64_t g) {
    uint64_t i = (g - ff_table_base) >> 14;
    if (__builtin_expect(i >= ff_table_pages, 0)) return 0;
    return *(volatile uint64_t *)(ff_page_table[i] + (g & (PAGE16 - 1)));
}
__attribute__((noinline)) void ff_guest_store(uint64_t g, uint64_t v) {
    uint64_t i = (g - ff_table_base) >> 14;
    if (__builtin_expect(i >= ff_table_pages, 0)) return;
    *(volatile uint64_t *)(ff_page_table[i] + (g & (PAGE16 - 1))) = v;
}

#define N_ACCESS 100000000ull
static uint64_t sink;

static void p9_report(const char *what, unsigned ws_kib, uint64_t ticks, uint64_t us) {
    uint64_t freq = k_tsc_freq();
    uint64_t ns100 = freq ? (uint64_t)((double)ticks * 1e11 / (double)freq / (double)N_ACCESS) : 0;
    uint64_t us_ns100 = us * 100000ull / N_ACCESS;
    uint64_t t100 = ticks * 100 / N_ACCESS;
    lf(0, "P9 %s %u KiB: %llu.%02llu ns/access (%llu.%02llu tsc ticks/access; process time %llu.%02llu ns/access)",
       what, ws_kib, U(ns100 / 100), U(ns100 % 100), U(t100 / 100), U(t100 % 100), U(us_ns100 / 100), U(us_ns100 % 100));
}

static void p9_timing(void) {
    lf(0, "P9 timing: %llu accesses each, tsc frequency %llu Hz", U(N_ACCESS), U(k_tsc_freq()));
    if (!work) { lf(-1, "P9 skipped: no work mapping"); return; }
    ff_table_base = GUEST_WINDOW;
    ff_table_pages = 1024;
    for (unsigned i = 0; i < 1024; ++i) ff_page_table[i] = work + (uintptr_t)i * PAGE16;
    ff_guest_base = work - GUEST_WINDOW;
    static const unsigned sets_kib[] = {16, 1024};
    for (unsigned s = 0; s < 2; ++s) {
        const uint64_t mask = (uint64_t)sets_kib[s] * KB - 8;
        const uint64_t step = sets_kib[s] == 16 ? 72 : 4168;
        for (int variant = 0; variant < 5; ++variant) {
            uint64_t off = 0, sum = 0;
            const uintptr_t host = work;
            uintptr_t base = ff_guest_base;
            __asm__ volatile("" : "+r"(base));
            uint64_t t0 = k_tsc(), p0 = k_process_time();
            switch (variant) {
            case 0:  // direct pointer
                for (uint64_t i = 0; i < N_ACCESS; ++i) { off = (off + step) & mask; sum += *(volatile uint64_t *)(host + off); }
                break;
            case 1:  // guest address + GUEST_BASE, inline
                for (uint64_t i = 0; i < N_ACCESS; ++i) { off = (off + step) & mask; sum += *(volatile uint64_t *)(GUEST_WINDOW + off + base); }
                break;
            case 2:  // call with a page-table lookup
                for (uint64_t i = 0; i < N_ACCESS; ++i) { off = (off + step) & mask; sum += ff_guest_load(GUEST_WINDOW + off); }
                break;
            case 3:  // direct store
                for (uint64_t i = 0; i < N_ACCESS; ++i) { off = (off + step) & mask; *(volatile uint64_t *)(host + off) = i; }
                break;
            case 4:  // store call with a page-table lookup
                for (uint64_t i = 0; i < N_ACCESS; ++i) { off = (off + step) & mask; ff_guest_store(GUEST_WINDOW + off, i); }
                break;
            }
            uint64_t t1 = k_tsc(), p1 = k_process_time();
            sink += sum;
            static const char *const names9[] = {"load direct", "load base+guest", "load call+table", "store direct", "store call+table"};
            p9_report(names9[variant], sets_kib[s], t1 - t0, p1 - p0);
        }
    }
}

#if MEMPROBE_EXEC_TESTS
// ---- v01.01 executable-memory tests ----------------------------------------------------------
enum Source { SYS_FLEX, MMAP_RWX, MMAP_MPROTECT, NAMED_FLEX, DIRECT, JIT_SHM, DIRECT_ALIAS, DIRECT_MPROTECT, SOURCES };
static const char *const names[SOURCES] = {
    "system flexible", "mmap rwx", "mmap+mprotect", "named flexible", "direct", "jit shm",
    "direct rw+rx views", "direct rw then rx"};
static int last_error;

struct Mapping { void *exec, *write; size_t size; off_t phys; int fd, alias; };

static int map_exec(enum Source s, size_t size, struct Mapping *m) {
    memset(m, 0, sizeof(*m));
    m->size = size; m->fd = m->alias = -1;
    int32_t rc = 0;
    switch (s) {
    case SYS_FLEX:
    case NAMED_FLEX: {
        void *base = NULL;
        if ((rc = k_reserve(&base, size, 0, 2 * MB)) != 0) break;
        rc = s == SYS_FLEX ? k_map_sys_flex(&base, size, PROT_RWX, MAP_FIXED_, "ffrs code")
                           : k_map_flex(&base, size, PROT_RWX, MAP_FIXED_, "ffrs code");
        if (rc != 0) { k_munmap(base, size); break; }
        m->exec = m->write = base;
        return 1;
    }
    case MMAP_RWX:
    case MMAP_MPROTECT: {
        void *p = k_mmap(NULL, size, s == MMAP_RWX ? PROT_RWX : PROT_RW, MAP_PRIVATE_ | MAP_ANON_, -1, 0);
        if (p == (void *)-1) { rc = errno; break; }
        if (s == MMAP_MPROTECT && (rc = k_mprotect(p, size, PROT_RWX)) != 0) { k_munmap(p, size); break; }
        m->exec = m->write = p;
        return 1;
    }
    case DIRECT: {
        off_t phys = 0;
        if ((rc = k_alloc_direct(0, k_direct_size(), size, 2 * MB, 0, &phys)) != 0) break;
        void *p = NULL;
        if ((rc = k_map_direct(&p, size, PROT_RWX, 0, phys, 2 * MB)) != 0) { k_release_direct(phys, size); break; }
        m->exec = m->write = p; m->phys = phys;
        return 1;
    }
    case DIRECT_ALIAS:
    case DIRECT_MPROTECT: {
        // Direct memory refuses read/write/execute in one mapping (0x80020016). Try code
        // copied in through a read/write view and run from a read/execute view instead.
        off_t phys = 0;
        if ((rc = k_alloc_direct(0, k_direct_size(), size, 2 * MB, 0, &phys)) != 0) break;
        void *w = NULL, *x = NULL;
        if ((rc = k_map_direct(&w, size, PROT_RW, 0, phys, 2 * MB)) != 0) { k_release_direct(phys, size); break; }
        if (s == DIRECT_ALIAS) {
            if ((rc = k_map_direct(&x, size, PROT_R | PROT_X, 0, phys, 2 * MB)) != 0) {
                k_munmap(w, size); k_release_direct(phys, size); break;
            }
            m->exec = x; m->write = w;
        } else {
            m->exec = m->write = w;  // runs_code writes first, then this is made read/execute
        }
        m->phys = phys;
        return 1;
    }
    case JIT_SHM: {
        // Sony's layout: an executable view and a separate writable alias.
        if ((rc = k_jit_shm(NULL, size, PROT_RWX, &m->fd)) != 0) break;
        if ((rc = k_jit_alias(m->fd, PROT_RW, &m->alias)) != 0) { k_close(m->fd); break; }
        void *x = k_mmap(NULL, size, PROT_R | PROT_X, MAP_SHARED_, m->fd, 0);
        void *w = k_mmap(NULL, size, PROT_RW, MAP_SHARED_, m->alias, 0);
        if (x == (void *)-1 || w == (void *)-1) {
            rc = errno;
            if (x != (void *)-1) k_munmap(x, size);
            if (w != (void *)-1) k_munmap(w, size);
            k_close(m->alias); k_close(m->fd);
            break;
        }
        m->exec = x; m->write = w;
        return 1;
    }
    default: break;
    }
    last_error = rc ? rc : -1;
    return 0;
}

static void unmap_exec(enum Source s, struct Mapping *m) {
    k_munmap(m->exec, m->size);
    if (m->write != m->exec) k_munmap(m->write, m->size);
    if (s == DIRECT || s == DIRECT_ALIAS || s == DIRECT_MPROTECT) k_release_direct(m->phys, m->size);
    if (m->alias >= 0) k_close(m->alias);
    if (m->fd >= 0) k_close(m->fd);
}

static void log_pair(const char *a, const char *b, int value) {
    char line[96];
    size_t n = 0;
    for (; *a && n < 60; ++a) line[n++] = *a;
    line[n++] = ' ';
    for (; *b && n < 94; ++b) line[n++] = *b;
    line[n] = 0;
    record_status(line, value);
}

static void exec_tests(void) {
    int runs[SOURCES] = {0};
    for (int s = 0; s < SOURCES; ++s) {
        struct Mapping m;
        log_pair(names[s], "map 2 MiB", 0);
        if (!map_exec((enum Source)s, 2 * MB, &m)) { log_pair(names[s], "refused", last_error); continue; }
        log_pair(names[s], "calling code", 0);
        protect_rx = s == DIRECT_MPROTECT;
        runs[s] = runs_code(m.exec, m.write);
        protect_rx = 0;
        unmap_exec((enum Source)s, &m);
        log_pair(names[s], runs[s] ? "runs code" : "maps but faults", runs[s]);
    }
    // Capacity: the largest executable mapping each working source gives, with code run
    // at its first and last page.
    static const unsigned sizes_mib[] = {64, 256, 512, 1024, 1536, 2048, 3072, 4096};
    for (int s = 0; s < SOURCES; ++s) {
        if (!runs[s]) continue;
        unsigned largest = 0;
        for (unsigned i = 0; i < sizeof(sizes_mib) / sizeof(*sizes_mib); ++i) {
            struct Mapping m;
            size_t size = sizes_mib[i] * MB;
            if (!map_exec((enum Source)s, size, &m)) { log_pair(names[s], "capacity refused at MiB", (int)sizes_mib[i]); break; }
            protect_rx = s == DIRECT_MPROTECT;
            int ok = runs_code(m.exec, m.write) &&
                     runs_code((char *)m.exec + size - 4096, (char *)m.write + size - 4096);
            protect_rx = 0;
            unmap_exec((enum Source)s, &m);
            log_pair(names[s], ok ? "capacity ok MiB" : "capacity faults MiB", (int)sizes_mib[i]);
            if (!ok) break;
            largest = sizes_mib[i];
        }
        log_pair(names[s], "largest executable MiB", (int)largest);
    }
}
#endif

static void cleanup(void) {
    if (mapped_a) unmap_fixed(mapped_a, 16 * MB);
    if (mapped_b) unmap_fixed(mapped_b, 16 * MB);
    if (mapped_c) unmap_fixed(mapped_c, 16 * MB);
    if (have_phys) lf(k_release_direct(phys0, 64 * MB), "release 64 MiB direct memory");
    for (int i = 0; i < nres; ++i) k_munmap((void *)res[i].base, res[i].len);
    nres = 0;
}

void ff_mem_probe(char *text) {
    size_t flex = 0;
    lf(0, "memprobe 01.03: flexible available %d MiB, direct memory %llu MiB",
       k_avail_flex(&flex) == 0 ? (int)(flex / MB) : -1, U(k_direct_size() / MB));
    catch_faults(1);
    p1_map();
    p2_reserve();
    p3_fixed();
    p4_alignment();
    p5_alias_test();
    p6_remap_test();
    p7_handler_test();
    p9_timing();
    catch_faults(0);
    cleanup();
#if MEMPROBE_EXEC_TESTS
    exec_tests();
#endif
    lf(k_avail_flex(&flex) == 0 ? (int)(flex / MB) : -1, "memprobe flexible available after (MiB in value)");
    lf(0, "memprobe 01.03 summary: GUEST_BASE %llx %llu GiB | identity 7000:%d hid:%d 1000:%d low:%d | "
          "map over reservation %d | A %d B %d C %d",
       U(gbase), U(gsize / GB_), id_7000, id_hid, id_1000, id_low, over_res_ok, mapped_a != 0, mapped_b != 0, mapped_c != 0);
    lf(0, "memprobe 01.03 summary: va4k map %d, RO-4k store mask %d, RO-16k store mask %d | alias %d (enable %d) rw+rx %d | "
          "remap %d replace %d | si_addr %d err.write %d resume mprotect %d resume map %d",
       p4_fix4k, p4_ro4k, p4_ro16k, p5_alias, p5_alias_enabled, p5_rwrx, p6_remap, p6_replace,
       p7_si_addr, p7_err_write, p7_resume_prot, p7_resume_map);
    record_status("memprobe 01.03 done", 0);
    strcpy(text, "PASS: memprobe 01.03 done");
}
