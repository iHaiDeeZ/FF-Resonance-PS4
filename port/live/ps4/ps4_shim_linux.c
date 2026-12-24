// Linux stand-ins for the libkernel calls port/live/rt/platform_ps4.c and port/live/elf_loader.c make, for
// check_platform_linux.sh: the PS4 platform layer's own code (lazy direct memory, 16 KiB pages with 4 KiB quarters,
// bookings, the fault path, scePthread objects, the log and env files) runs the real game on Linux.
// Modelled on what memprobe 01.03 measured on the console (docs/live-runtime-plan.md): direct memory is a sparse
// memfd ("physical" offsets are file offsets); mapping and protection want 16 KiB alignment (0x80020016 otherwise);
// MAP_FIXED direct memory replaces what is there (a reservation); reservations are PROT_NONE mappings. The signal
// frame is translated: platform_ps4.c reads FreeBSD's siginfo (si_addr at +24) and mcontext (at +0x40, err/rip/rsp at
// 19/20/23), and calls this file's host_sigaction instead of sigaction (FF_PS4_HOST_CHECK).
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define EINVAL_PS4 ((int32_t)0x80020016)
#define PS4_PAGE 0x4000ull
static int g_memfd = -1;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
#define DIRECT_SIZE (4608ull << 20)
static uint8_t g_taken[DIRECT_SIZE / PS4_PAGE];   // per page
static uint64_t g_ntaken;

// FF_SHIM_DIRECT_MIB=<n>: only that much of it is free, as on the console, where images take the rest. FF_SHIM_GIVE_MIB=<n>:
// what each release of the "driver's" quarantine gives back (vk_backend.c tex_trim after a guest page fault found none).
// FF_SHIM_HOLE_KIB=<n>: from the first refusal on no free block is larger than this (fragmented, as after minutes of play).
static uint64_t g_limit;
static int g_was_full;
static uint64_t hole_max(void) {
    const char *e = getenv("FF_SHIM_HOLE_KIB");
    uint64_t n = e && *e ? strtoull(e, NULL, 0) << 10 : 0;
    return g_was_full && n ? n : ~0ull;
}
static uint64_t env_mib(const char *name) { const char *e = getenv(name); return e && *e ? strtoull(e, NULL, 0) << 20 : 0; }
static uint64_t direct_limit(void) {   // holding g_lock
    if (!g_limit) g_limit = env_mib("FF_SHIM_DIRECT_MIB");
    if (!g_limit || g_limit > DIRECT_SIZE) g_limit = DIRECT_SIZE;
    return g_limit;
}
uint64_t ac_ps4_release_quarantine(uint64_t *waiting) {
    static uint64_t given;
    uint64_t give = env_mib("FF_SHIM_GIVE_MIB");
    pthread_mutex_lock(&g_lock);
    if (direct_limit() + give > DIRECT_SIZE) give = 0;
    g_limit += give, given += give;
    pthread_mutex_unlock(&g_lock);
    if (give) fprintf(stderr, "[shim] %llu MiB of direct memory given back so far\n", (unsigned long long)(given >> 20));
    *waiting = 0;
    return give;
}

// FF_SHIM_DISK=<ms>,<MiB/s>: file reads take what the console's hard disk takes: one head, a seek of <ms> when a read
// does not start where the last one ended (a short way ahead: the time to pass over it), then the data at that rate.
// FF_SHIM_DISK=9,108 is near the 01.18 console log (3,080 RomFS reads, 699 MiB in 25.8 s). Reads wait in turn. Files
// of 64 MiB and more (the RomFS's containers) only.
#include <sys/stat.h>
ssize_t shim_pread(int fd, void *buf, size_t n, off_t off) {
    static double seek_ms = -1, rate;
    static pthread_mutex_t head = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t at_file;
    static off_t at;
    if (seek_ms < 0) {
        const char *e = getenv("FF_SHIM_DISK");
        double a = 0, b = 0;
        if (e && sscanf(e, "%lf,%lf", &a, &b) == 2 && b > 0) rate = b * 1048576.0;
        seek_ms = a;
    }
    struct stat st;
    if (rate <= 0 || n < 1 || fstat(fd, &st) || st.st_size < (64 << 20)) return pread(fd, buf, n, off);
    pthread_mutex_lock(&head);
    double ms = n / rate * 1e3, over = off > at ? (double)(off - at) / rate * 1e3 : seek_ms;
    if (at_file != st.st_ino || off != at) ms += at_file == st.st_ino && over < seek_ms ? over : seek_ms;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    ssize_t r = pread(fd, buf, n, off);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double left = ms - ((t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6);
    if (left > 0) nanosleep(&(struct timespec){(time_t)(left / 1e3), (long)((left - 1e3 * (long)(left / 1e3)) * 1e6)}, NULL);
    at_file = st.st_ino, at = off + (r > 0 ? r : 0);
    pthread_mutex_unlock(&head);
    return r;
}

static int prot_of(int p) { return (p & 1 ? PROT_READ : 0) | (p & 2 ? PROT_WRITE : 0) | (p & 4 ? PROT_EXEC : 0); }

int32_t sceKernelAllocateDirectMemory(off_t lo, off_t hi, size_t size, size_t align, int32_t type, off_t *phys) {
    (void)type;
    pthread_mutex_lock(&g_lock);
    if (g_memfd < 0) {
        g_memfd = memfd_create("ps4-direct", 0);
        if (g_memfd < 0 || ftruncate(g_memfd, (off_t)DIRECT_SIZE)) abort();
    }
    if (align < PS4_PAGE) align = PS4_PAGE;
    int32_t rc = (int32_t)0x8002000c;   // ENOMEM / EINVAL
    uint64_t n = size / PS4_PAGE, end = ((uint64_t)hi < DIRECT_SIZE ? (uint64_t)hi : DIRECT_SIZE) / PS4_PAGE, step = align / PS4_PAGE;
    if (n && !(size & (PS4_PAGE - 1)) && g_ntaken * PS4_PAGE + size > direct_limit()) g_was_full = 1;
    else if (n && !(size & (PS4_PAGE - 1)) && size <= hole_max())
        for (uint64_t a = ((uint64_t)lo / PS4_PAGE + step - 1) / step * step, k; a + n <= end; a = (a + k + step) / step * step) {
            for (k = n; k && !g_taken[a + k - 1]; k--) {}
            if (k) { k--; continue; }   // page a + k is taken: on from the one after it
            memset(g_taken + a, 1, n);
            g_ntaken += n;
            *phys = (off_t)(a * PS4_PAGE), rc = 0;
            break;
        }
    pthread_mutex_unlock(&g_lock);
    return rc;
}
size_t sceKernelGetDirectMemorySize(void) { return DIRECT_SIZE; }
int32_t sceKernelAvailableDirectMemorySize(off_t lo, off_t hi, size_t align, off_t *start, size_t *size) {
    (void)lo, (void)hi, (void)align;   // the largest free block (FF_SHIM_DIRECT_MIB: and no more than what it leaves)
    pthread_mutex_lock(&g_lock);
    uint64_t best = 0, at = 0;
    for (uint64_t a = 0, n = DIRECT_SIZE / PS4_PAGE; a < n;) {
        const uint8_t *e = memchr(g_taken + a, g_taken[a] ^ 1, n - a);
        uint64_t z = e ? (uint64_t)(e - g_taken) : n;
        if (!g_taken[a] && z - a > best) best = z - a, at = a;
        a = z;
    }
    uint64_t left = direct_limit() > g_ntaken * PS4_PAGE ? direct_limit() - g_ntaken * PS4_PAGE : 0;
    *start = (off_t)(at * PS4_PAGE);
    *size = best * PS4_PAGE < left ? best * PS4_PAGE : left;
    if (*size > hole_max()) *size = hole_max();
    pthread_mutex_unlock(&g_lock);
    return 0;
}
int32_t sceKernelMapDirectMemory(void **addr, size_t size, int32_t prot, int32_t flags, off_t phys, size_t align) {
    (void)align;
    if ((prot & 4) && (prot & 2)) return EINVAL_PS4;
    if (((uintptr_t)*addr | size | (uint64_t)phys) & (PS4_PAGE - 1)) return EINVAL_PS4;
    int fixed = (flags & 0x10) != 0;
    void *p = mmap(fixed ? *addr : NULL, size, prot_of(prot), MAP_SHARED | (fixed ? MAP_FIXED : 0), g_memfd, phys);
    if (p == MAP_FAILED) return (int32_t)0x8002000c;
    *addr = p;
    return 0;
}
int32_t sceKernelReleaseDirectMemory(off_t phys, size_t size) {
    fallocate(g_memfd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, phys, (off_t)size);
    pthread_mutex_lock(&g_lock);
    for (uint64_t a = (uint64_t)phys / PS4_PAGE, n = size / PS4_PAGE; n--; a++) g_ntaken -= g_taken[a], g_taken[a] = 0;
    pthread_mutex_unlock(&g_lock);
    return 0;
}
int32_t sceKernelReserveVirtualRange(void **addr, size_t len, int32_t flags, size_t align) {
    (void)align;
    if (((uintptr_t)*addr | len) & (PS4_PAGE - 1)) return EINVAL_PS4;
    int fixed = (flags & 0x10) != 0, keep = (flags & 0x80) != 0;
    void *p = mmap(*addr, len, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | (fixed ? (keep ? MAP_FIXED_NOREPLACE : MAP_FIXED) : 0),
                   -1, 0);
    if (p == MAP_FAILED) return (int32_t)0x8002000c;
    *addr = p;
    return 0;
}
int32_t sceKernelMunmap(void *p, size_t size) { return munmap(p, size) ? EINVAL_PS4 : 0; }
int32_t sceKernelMprotect(const void *p, size_t size, int prot) {
    if (((uintptr_t)p | size) & (PS4_PAGE - 1)) return EINVAL_PS4;
    return mprotect((void *)p, size, prot_of(prot)) ? EINVAL_PS4 : 0;
}
// /proc/self/maps: the mapping holding a (PROT_NONE reservations count, as on the console: prot 0).
// /proc/self/maps read with open / read into a stack buffer: platform_ps4.c calls it from its fault handler too.
int32_t sceKernelQueryMemoryProtection(void *a, void **start, void **end, int32_t *prot) {
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return EINVAL_PS4;
    char buf[8192];
    size_t have = 0;
    int32_t rc = (int32_t)0x8002000d;
    for (;;) {
        ssize_t r = read(fd, buf + have, sizeof buf - 1 - have);
        if (r <= 0 && have == 0) break;
        have += r > 0 ? (size_t)r : 0;
        buf[have] = 0;
        char *line = buf, *nl;
        while ((nl = strchr(line, '\n'))) {   // lo-hi perms ...
            char *q = line;
            unsigned long lo = strtoul(q, &q, 16), hi = *q == '-' ? strtoul(q + 1, &q, 16) : 0;
            if (*q == ' ' && (uintptr_t)a >= lo && (uintptr_t)a < hi) {
                *start = (void *)lo, *end = (void *)hi;
                *prot = (q[1] == 'r') | (q[2] == 'w') << 1 | (q[3] == 'x') << 2;
                rc = 0;
                goto done;
            }
            line = nl + 1;
        }
        size_t rest = have - (size_t)(line - buf);   // a line cut by the buffer: keep it for the next read
        memmove(buf, line, rest);
        have = rest;
        if (r <= 0) break;
    }
done:
    close(fd);
    return rc;
}
uint64_t sceKernelReadTsc(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
uint64_t sceKernelGetTscFrequency(void) { return 1000000000ull; }
int32_t sceKernelUsleep(uint32_t us) { return usleep(us); }

// FreeBSD dirent records (u32 fileno, u16 reclen, u8 type, u8 namlen, name) from readdir, all at the first call.
int32_t sceKernelGetdents(int fd, char *buf, int size) {
    static __thread int done_fd = -1;
    if (done_fd == fd) { done_fd = -1; return 0; }
    DIR *d = fdopendir(dup(fd));
    if (!d) return -1;
    int n = 0;
    for (struct dirent *e; (e = readdir(d));) {
        size_t len = strlen(e->d_name), rec = (8 + len + 1 + 7) & ~7ul;
        if (n + (int)rec > size) break;
        uint32_t ino = (uint32_t)e->d_ino;
        uint16_t r16 = (uint16_t)rec;
        memcpy(buf + n, &ino, 4);
        memcpy(buf + n + 4, &r16, 2);
        buf[n + 6] = (char)e->d_type;
        buf[n + 7] = (char)len;
        memcpy(buf + n + 8, e->d_name, len + 1);
        n += (int)rec;
    }
    closedir(d);
    done_fd = fd;
    return n;
}

// scePthread mutexes and condition variables: the caller's slot holds a pointer to the object.
int32_t scePthreadMutexInit(void **m, const void *attr, const char *name) {
    (void)attr, (void)name;
    pthread_mutex_t *p = malloc(sizeof *p);
    pthread_mutex_init(p, NULL);
    *m = p;
    return 0;
}
int32_t scePthreadMutexDestroy(void **m) { pthread_mutex_destroy(*m); free(*m); return 0; }
int32_t scePthreadMutexLock(void **m) { return pthread_mutex_lock(*m); }
int32_t scePthreadMutexUnlock(void **m) { return pthread_mutex_unlock(*m); }
int32_t scePthreadCondInit(void **c, const void *attr, const char *name) {
    (void)attr, (void)name;
    pthread_cond_t *p = malloc(sizeof *p);
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(p, &a);
    *c = p;
    return 0;
}
int32_t scePthreadCondDestroy(void **c) { pthread_cond_destroy(*c); free(*c); return 0; }
int32_t scePthreadCondWait(void **c, void **m) { return pthread_cond_wait(*c, *m); }
int32_t scePthreadCondTimedwait(void **c, void **m, uint32_t us) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    uint64_t ns = (uint64_t)t.tv_nsec + (uint64_t)us * 1000u;
    t.tv_sec += (time_t)(ns / 1000000000u);
    t.tv_nsec = (long)(ns % 1000000000u);
    return pthread_cond_timedwait(*c, *m, &t);
}
int32_t scePthreadCondSignal(void **c) { return pthread_cond_signal(*c); }
int32_t scePthreadCondBroadcast(void **c) { return pthread_cond_broadcast(*c); }
void *scePthreadSelf(void) { return NULL; }
int32_t scePthreadSetprio(void *thread, int prio) { (void)thread, (void)prio; return 0; }
int pthread_getthreadid_np(void) { return (int)syscall(SYS_gettid); }
int pthread_set_name_np(pthread_t t, const char *name) {
    char n[16];
    snprintf(n, sizeof n, "%s", name);
    return pthread_setname_np(t, n);
}

// sigaction with FreeBSD's struct and frame: the Linux handler builds the FreeBSD view and calls the FreeBSD-style one.
struct KSigaction { void (*handler)(int, void *, void *); int flags; uint32_t mask[4]; };
static struct KSigaction g_bsd[65];

// FF_SHIM_PC_AS_ADDR=1 reports faults as shadPS4 on Windows does: si_addr = rip, mc_err 0 (platform_ps4.c then
// decodes the data address from the instruction, rt/x86_fault_addr.h).
static int g_pc_as_addr = -1;

static void trampoline(int sig, siginfo_t *si, void *uc) {
    ucontext_t *u = uc;
    greg_t *g = u->uc_mcontext.gregs;
    unsigned char info[64] = {0}, ctx[0x40 + 8 * 32] = {0};
    uint64_t addr = (uint64_t)(uintptr_t)si->si_addr, *regs = (uint64_t *)(ctx + 0x40);
    if (g_pc_as_addr < 0) {
        const char *e = getenv("FF_SHIM_PC_AS_ADDR");
        g_pc_as_addr = e && *e == '1';
    }
    if (g_pc_as_addr && (sig == SIGSEGV || sig == SIGBUS)) addr = (uint64_t)g[REG_RIP];
    memcpy(info + 24, &addr, 8);
    // FreeBSD amd64 mcontext slots: rdi 1, rsi 2, rdx 3, rcx 4, r8 5, r9 6, rax 7, rbx 8, rbp 9, r10..r15 10..15
    regs[1] = (uint64_t)g[REG_RDI], regs[2] = (uint64_t)g[REG_RSI], regs[3] = (uint64_t)g[REG_RDX];
    regs[4] = (uint64_t)g[REG_RCX], regs[5] = (uint64_t)g[REG_R8], regs[6] = (uint64_t)g[REG_R9];
    regs[7] = (uint64_t)g[REG_RAX], regs[8] = (uint64_t)g[REG_RBX], regs[9] = (uint64_t)g[REG_RBP];
    regs[10] = (uint64_t)g[REG_R10], regs[11] = (uint64_t)g[REG_R11], regs[12] = (uint64_t)g[REG_R12];
    regs[13] = (uint64_t)g[REG_R13], regs[14] = (uint64_t)g[REG_R14], regs[15] = (uint64_t)g[REG_R15];
    regs[19] = g_pc_as_addr ? 0 : (uint64_t)g[REG_ERR];
    regs[20] = (uint64_t)g[REG_RIP];
    regs[23] = (uint64_t)g[REG_RSP];
    g_bsd[sig].handler(sig, info, ctx);
}

int host_sigaction(int sig, const struct KSigaction *a, struct KSigaction *old) {
    // FreeBSD signal numbers 4 (ILL), 8 (FPE), 11 (SEGV) are Linux's too; FreeBSD's SIGBUS is 10 (Linux: SIGUSR1).
    int lsig = sig == 10 ? SIGBUS : sig;
    if (old) *old = g_bsd[lsig];
    if (!a) return 0;
    g_bsd[lsig] = *a;
    struct sigaction s;
    memset(&s, 0, sizeof s);
    s.sa_sigaction = trampoline;
    s.sa_flags = SA_SIGINFO | SA_NODEFER;
    return sigaction(lsig, &s, NULL);
}
