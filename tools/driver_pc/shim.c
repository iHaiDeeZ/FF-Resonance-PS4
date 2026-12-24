// The PS4 build of the driver (Mesa's RADV: the static libraries the package links) as a Linux shared library, to make on
// the PC what the console would make: pipelines and their shader cache entries. The machine code is the console's own;
// this file is what it stands on: the PS4's memory calls over a file in memory, a GPU library that takes submissions and
// runs nothing, and the C library calls whose constants or structures are FreeBSD's. build.sh links it.
//
// The two GPU address windows are put where the console has put them in every FFRL log (radv-ps4.log, boot-trace.log):
// the upper half of the 32-bit window (0x86) is inside every shader binary and in the shader cache's identity.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <malloc.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))
#define GPU_WINDOW 0x8150200000ull     // 16 GiB
#define GPU_WINDOW32 0x8550200000ull   // 8 GiB, the driver takes the 4 GiB aligned half: 0x8600000000
#define DIRECT_SIZE (4608ull << 20)

// ---------- memory
static int mem_fd = -1;
static uint64_t mem_next;
static pthread_mutex_t mem_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { uint64_t at, size; } mem_free[4096];
static unsigned mem_nfree;

size_t sceKernelGetDirectMemorySize(void) { return DIRECT_SIZE; }
int sceKernelAllocateDirectMemory(off_t lo, off_t hi, size_t size, size_t align, int type, off_t *phys) {
    (void)lo, (void)hi, (void)type;
    pthread_mutex_lock(&mem_lock);
    if (mem_fd < 0) {
        mem_fd = memfd_create("ps4 direct memory", MFD_CLOEXEC);
        if (mem_fd < 0 || ftruncate(mem_fd, DIRECT_SIZE)) abort();
    }
    if (align < 0x4000) align = 0x4000;
    for (unsigned i = 0; i < mem_nfree; i++)
        if (mem_free[i].size == size && !(mem_free[i].at % align)) {
            *phys = (off_t)mem_free[i].at;
            mem_free[i] = mem_free[--mem_nfree];
            pthread_mutex_unlock(&mem_lock);
            return 0;
        }
    uint64_t at = (mem_next + align - 1) & ~(uint64_t)(align - 1);
    int ok = at + size <= DIRECT_SIZE;
    if (ok) *phys = (off_t)at, mem_next = at + size;
    pthread_mutex_unlock(&mem_lock);
    return ok ? 0 : (int)0x80020023;
}
int sceKernelReleaseDirectMemory(off_t phys, size_t size) {
    pthread_mutex_lock(&mem_lock);
    fallocate(mem_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, phys, (off_t)size);
    if (mem_nfree < 4096) mem_free[mem_nfree].at = (uint64_t)phys, mem_free[mem_nfree++].size = size;
    pthread_mutex_unlock(&mem_lock);
    return 0;
}
int sceKernelMapDirectMemory(void **addr, size_t size, int prot, int flags, off_t phys, size_t align) {
    (void)align;
    int p = (prot & 0x11 ? PROT_READ : 0) | (prot & 0x22 ? PROT_READ | PROT_WRITE : 0);
    void *r = mmap(*addr, size, p, MAP_SHARED | (flags & 0x10 ? MAP_FIXED : 0), mem_fd, phys);
    if (r == MAP_FAILED) return (int)0x80020016;
    *addr = r;
    return 0;
}
int sceKernelReserveVirtualRange(void **addr, size_t size, int flags, size_t align) {
    (void)align;
    if (size == 4ull << 30 && getenv("PS4DRV_WINDOW_TAKEN")) return (int)0x8002000c;   // (a test of the driver's other way)
    uint64_t want = size == 16ull << 30 ? GPU_WINDOW : size == 8ull << 30 ? GPU_WINDOW32 : (uint64_t)(uintptr_t)*addr;
    void *r = mmap((void *)(uintptr_t)want, size, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | (flags & 0x10 ? MAP_FIXED : MAP_FIXED_NOREPLACE), -1, 0);
    if (r == MAP_FAILED) return (int)0x8002000c;
    *addr = r;
    return 0;
}
int sceKernelMunmap(void *p, size_t size) { return munmap(p, size) ? (int)0x80020016 : 0; }
int sceKernelEnableDmemAliasing(void) { return 0; }
int sceKernelVirtualQuery(const void *a, int flags, void *info, size_t size) { (void)a, (void)flags, (void)info, (void)size; return (int)0x8002000d; }

// ---------- system
int sceKernelUsleep(unsigned us) { return usleep(us); }
const char *sceKernelGetFsSandboxRandomWord(void) { return "system"; }
int sceKernelLoadStartModule(const char *path, size_t n, const void *arg, unsigned flags, void *opt, int *res) {
    (void)path, (void)n, (void)arg, (void)flags, (void)opt, (void)res;
    return 1;
}
static int gnm_submit(uint32_t n, void **dcb, uint32_t *dsz, void **ccb, uint32_t *csz) { (void)n, (void)dcb, (void)dsz, (void)ccb, (void)csz; return 0; }
static int gnm_done(void) { return 0; }
int sceKernelDlsym(int module, const char *name, void **p) {
    (void)module;
    *p = !strcmp(name, "sceGnmSubmitCommandBuffers") ? (void *)gnm_submit : !strcmp(name, "sceGnmSubmitDone") ? (void *)gnm_done : NULL;
    return *p ? 0 : (int)0x80020002;
}
int sceKernelGetModuleList(int *h, size_t n, size_t *count) { (void)h, (void)n; *count = 0; return 0; }
int sceKernelDebugOutText(int ch, const char *s) { (void)ch, (void)s; return 0; }
int sceKernelCreateEqueue(void **eq, const char *name) { (void)eq, (void)name; return -1; }
int sceKernelWaitEqueue(void *eq, void *ev, int n, int *out, unsigned *us) { (void)eq, (void)ev, (void)n, (void)out, (void)us; return -1; }
void ps4_boost_thread(void) {}
void ps4_boot_trace(const char *s) { (void)s; }

// ---------- the C library where OpenOrbis' headers follow FreeBSD (build.sh renames the driver's references)
static int flags_of(int f) {
    return (f & 3) | (f & 0x4 ? O_NONBLOCK : 0) | (f & 0x8 ? O_APPEND : 0) | (f & 0x200 ? O_CREAT : 0) | (f & 0x400 ? O_TRUNC : 0) |
           (f & 0x800 ? O_EXCL : 0) | (f & 0x20000 ? O_DIRECTORY : 0) | (f & 0x100000 ? O_CLOEXEC : 0);
}
int drv_open(const char *path, int f, ...) {
    va_list a;
    va_start(a, f);
    int mode = f & 0x200 ? va_arg(a, int) : 0;
    va_end(a);
    if (!strncmp(path, "/data/", 6)) return errno = ENOENT, -1;   // (the driver's own log)
    return open(path, flags_of(f), mode);
}
typedef struct { uint32_t dev, ino; uint16_t mode, nlink; uint32_t uid, gid, rdev; struct timespec a, m, c; int64_t size, blocks; uint32_t blksize, flags, gen; } BsdStat;
static int st_of(int r, const struct stat *s, BsdStat *o) {
    if (r) return r;
    memset(o, 0, sizeof *o);
    o->dev = (uint32_t)s->st_dev, o->ino = (uint32_t)s->st_ino, o->mode = (uint16_t)s->st_mode, o->nlink = (uint16_t)s->st_nlink;
    o->uid = s->st_uid, o->gid = s->st_gid, o->a = s->st_atim, o->m = s->st_mtim, o->c = s->st_ctim;
    o->size = s->st_size, o->blocks = s->st_blocks, o->blksize = (uint32_t)s->st_blksize;
    return 0;
}
int drv_stat(const char *p, BsdStat *o) { struct stat s; return st_of(stat(p, &s), &s, o); }
int drv_fstat(int fd, BsdStat *o) { struct stat s; return st_of(fstat(fd, &s), &s, o); }
int drv_fstatat(int d, const char *p, BsdStat *o, int f) { struct stat s; (void)f; return st_of(fstatat(d, p, &s, 0), &s, o); }
int drv_mkdir(const char *p, mode_t m) { return strncmp(p, "/data/", 6) ? mkdir(p, m) : -1; }
DIR *drv_opendir(const char *p) { (void)p; return NULL; }
void *drv_newlocale(int mask, const char *name, locale_t base) { (void)mask; return newlocale(LC_ALL_MASK, name, base); }
int drv_sysctl(const int *mib, unsigned n, void *old, size_t *len, const void *new, size_t nlen) { (void)mib, (void)n, (void)old, (void)len, (void)new, (void)nlen; return -1; }
int drv_pthread_set_name_np(pthread_t t, const char *name) {
    char s[16];
    snprintf(s, sizeof s, "%s", name);
    return pthread_setname_np(t, s);
}

// ---------- the driver's heap: how much is live, and (PS4DRV_HEAP=<file>) from where
#define DEPTH 6
typedef struct { void *p; uint32_t size, site; } Live;
static size_t heap_live, heap_peak, heap_calls;
static int heap_track = -1;
static Live *lives;
static size_t nlives, clives;
static struct Site { void *pc[DEPTH]; size_t bytes, count; } sites[65536];
static pthread_mutex_t heap_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t site_of(void *const *fp) {
    void *pc[DEPTH] = {0};
    for (int i = 0; i < DEPTH; i++) pc[i] = fp[i];
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < DEPTH; i++) h = (h ^ (uintptr_t)pc[i]) * 1099511628211ull;
    for (uint32_t i = h >> 48;; i = (i + 1) & 65535) {
        if (!sites[i].pc[0]) memcpy(sites[i].pc, pc, sizeof pc);
        if (!memcmp(sites[i].pc, pc, sizeof pc)) return i;
    }
}
static size_t slot(void *p) {
    size_t i = ((uintptr_t)p >> 4) * 0x9E3779B97F4A7C15ull >> 20 & (clives - 1);
    while (lives[i].p && lives[i].p != p) i = (i + 1) & (clives - 1);
    return i;
}
static void *add(void *p, void *const *pc) {
    if (!p) return p;
    size_t n = malloc_usable_size(p), now = __atomic_add_fetch(&heap_live, n, __ATOMIC_RELAXED);
    __atomic_add_fetch(&heap_calls, 1, __ATOMIC_RELAXED);
    if (now > heap_peak) heap_peak = now;
    if (heap_track < 0) heap_track = getenv("PS4DRV_HEAP") != NULL;
    if (heap_track) {
        pthread_mutex_lock(&heap_lock);
        if (!lives) lives = calloc(clives = 1u << 23, sizeof *lives);
        size_t i = slot(p);
        uint32_t s = site_of(pc);
        if (!lives[i].p) nlives++;
        lives[i] = (Live){p, (uint32_t)n, s};
        sites[s].bytes += n, sites[s].count++;
        pthread_mutex_unlock(&heap_lock);
    }
    return p;
}
static void sub(void *p) {
    if (!p) return;
    __atomic_sub_fetch(&heap_live, malloc_usable_size(p), __ATOMIC_RELAXED);
    if (heap_track > 0) {
        pthread_mutex_lock(&heap_lock);
        size_t i = lives ? slot(p) : 0;
        if (lives && lives[i].p) {
            sites[lives[i].site].bytes -= lives[i].size, sites[lives[i].site].count--;
            lives[i].p = NULL, nlives--;
            for (size_t j = (i + 1) & (clives - 1); lives[j].p; j = (j + 1) & (clives - 1)) {   // (open addressing: the run is put back)
                Live l = lives[j];
                lives[j].p = NULL;
                lives[slot(l.p)] = l;
            }
        }
        pthread_mutex_unlock(&heap_lock);
    }
}
#define CALLERS void *pc[DEPTH] = {__builtin_return_address(0)}; if (heap_track) callers(pc)
static __attribute__((noinline)) void callers(void **pc) {
    extern int backtrace(void **, int);
    void *b[DEPTH + 3];
    int n = backtrace(b, DEPTH + 3);
    for (int i = 0; i < DEPTH; i++) pc[i] = i + 2 < n ? b[i + 2] : NULL;
}
void *drv_malloc(size_t n) { CALLERS; return add(malloc(n), pc); }
void *drv_calloc(size_t n, size_t s) { CALLERS; return add(calloc(n, s), pc); }
void *drv_realloc(void *p, size_t n) { CALLERS; sub(p); return add(realloc(p, n), pc); }
int drv_posix_memalign(void **p, size_t a, size_t n) { CALLERS; int r = posix_memalign(p, a, n); if (!r) add(*p, pc); return r; }
void drv_free(void *p) { sub(p); free(p); }
char *drv_strdup(const char *s) { CALLERS; return add(strdup(s), pc); }
char *drv_strndup(const char *s, size_t n) { CALLERS; return add(strndup(s, n), pc); }
EXPORT void ps4drv_heap(size_t *live, size_t *peak, size_t *calls) { *live = heap_live, *peak = heap_peak, *calls = heap_calls; }
void disk_cache_ps4_stats(uint32_t *packaged, uint32_t *found, uint32_t *missed) __attribute__((weak));
EXPORT void ps4drv_shader_cache(uint32_t *packaged, uint32_t *found, uint32_t *missed) {
    *packaged = *found = *missed = 0;
    if (disk_cache_ps4_stats) disk_cache_ps4_stats(packaged, found, missed);
}
static int by_bytes(const void *a, const void *b) { size_t x = ((const struct Site *)a)->bytes, y = ((const struct Site *)b)->bytes; return x < y ? 1 : x > y ? -1 : 0; }
EXPORT void ps4drv_heap_report(void) {
    const char *path = getenv("PS4DRV_HEAP");
    FILE *f = path ? fopen(path, "w") : NULL;
    if (!f) return;
    pthread_mutex_lock(&heap_lock);
    struct Site *s = malloc(sizeof sites);
    memcpy(s, sites, sizeof sites);
    pthread_mutex_unlock(&heap_lock);
    qsort(s, 65536, sizeof *s, by_bytes);
    Dl_info di;
    dladdr((void *)ps4drv_heap_report, &di);
    fprintf(f, "live %zu peak %zu calls %zu\n", heap_live, heap_peak, heap_calls);
    for (int i = 0; i < 80 && s[i].bytes; i++) {
        fprintf(f, "%zu %zu", s[i].bytes, s[i].count);
        for (int j = 0; j < DEPTH; j++) fprintf(f, " %#lx", (long)((uintptr_t)s[i].pc[j] - (uintptr_t)di.dli_fbase));
        fputc('\n', f);
    }
    fclose(f), free(s);
}

// ---------- Jaguar's SSE4a (extrq, insertq with immediates: all the driver has), which Intel processors lack
static struct sigaction old_ill;
static void ill(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *u = ctx;
    const uint8_t *i = (const uint8_t *)u->uc_mcontext.gregs[REG_RIP];
    int pfx = i[0], rex = 0, n = 1;
    if ((i[n] & 0xf0) == 0x40) rex = i[n++];
    if ((pfx == 0x66 || pfx == 0xf2) && i[n] == 0x0f && i[n + 1] == 0x78 && i[n + 2] >> 6 == 3) {
        int reg = (i[n + 2] >> 3 & 7) | (rex & 4 ? 8 : 0), rm = (i[n + 2] & 7) | (rex & 1 ? 8 : 0), len = i[n + 3] & 63, at = i[n + 4] & 63;
        uint64_t mask = len ? (1ull << len) - 1 : ~0ull, *x = (uint64_t *)u->uc_mcontext.fpregs->_xmm;
        if (pfx == 0x66) x[rm * 2] = x[rm * 2] >> at & mask;
        else x[reg * 2] = (x[reg * 2] & ~(mask << at)) | (x[rm * 2] & mask) << at;
        u->uc_mcontext.gregs[REG_RIP] += n + 5;
        return;
    }
    if (old_ill.sa_flags & SA_SIGINFO) old_ill.sa_sigaction(sig, si, ctx);
    else signal(SIGILL, SIG_DFL);
}
static __attribute__((constructor)) void up(void) {
    struct sigaction a = {.sa_sigaction = ill, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER};
    sigaction(SIGILL, &a, &old_ill);
}

typedef void (*Fn)(void);
Fn vk_icdGetInstanceProcAddr(void *instance, const char *name);
EXPORT Fn vkGetInstanceProcAddr(void *instance, const char *name) { return vk_icdGetInstanceProcAddr(instance, name); }
