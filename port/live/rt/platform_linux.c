// Linux implementation of platform.h. The PS4 build replaces this file (direct memory, scePthread, sceKernel*). Parts are from TotK Recomp runtime/platform/linux.c (MIT, Copyright (c) 2026 Valiantsin Dzerakh).
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include "platform.h"

_Static_assert(sizeof(pthread_mutex_t) <= sizeof(PlatMutex), "PlatMutex");
_Static_assert(sizeof(pthread_cond_t) <= sizeof(PlatCond), "PlatCond");

// ---- memory
int plat_reserve(uint64_t a, uint64_t n) {
    void *p = mmap((void *)(uintptr_t)a, n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE,
                   -1, 0);
    if (p == MAP_FAILED) return 0;
    if (p != (void *)(uintptr_t)a) {   // an old kernel ignored MAP_FIXED_NOREPLACE
        munmap(p, n);
        return 0;
    }
    return 1;
}

int plat_commit(uint64_t a, uint64_t n) { return mprotect((void *)(uintptr_t)a, n, PROT_READ | PROT_WRITE) == 0; }

void plat_decommit(uint64_t a, uint64_t n) {
    // A fresh anonymous mapping over the range drops the pages at once and leaves it reserved.
    mmap((void *)(uintptr_t)a, n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
}

int plat_protect(uint64_t a, uint64_t n, int prot) {
    int p = prot == PLAT_PROT_RW ? PROT_READ | PROT_WRITE : prot == PLAT_PROT_READ ? PROT_READ : PROT_NONE;
    return mprotect((void *)(uintptr_t)a, n, p) == 0;
}

void plat_backed_stats(uint64_t *pages, uint64_t *ns) { *pages = *ns = 0; }
void *plat_high_take(uint64_t back, uint64_t n) {
    (void)back;
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
void plat_high_give(void *p, uint64_t back, uint64_t n) { (void)back, munmap(p, n); }

void *plat_alloc_pages(uint64_t n) {
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

// Guest memory under another mapping (platform.h): the anonymous pages are simply replaced by map's MAP_FIXED one;
// on the way back the bytes go to fresh anonymous pages, which mremap then moves over the range (no second copy).
int plat_guest_rebind(uint64_t a, uint64_t n, int (*map)(void *), void *ctx) {
    if (!n || ((a | n) & 0xFFF)) return 0;
    return map(ctx);
}

void plat_guest_unbind(uint64_t a, uint64_t n, void (*unmap)(void *), void *ctx) {
    void *tmp = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (tmp != MAP_FAILED) memcpy(tmp, (const void *)(uintptr_t)a, n);
    unmap(ctx);
    if (tmp != MAP_FAILED &&
        mremap(tmp, n, n, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)(uintptr_t)a) == (void *)(uintptr_t)a)
        return;
    // no room for the copy (bytes lost) or no move: zeroed read/write pages, as the range was committed
    if (tmp != MAP_FAILED) munmap(tmp, n);
    mmap((void *)(uintptr_t)a, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    fprintf(stderr, "platform: guest memory %#llx+%#llx lost its bytes when a mapping over it ended\n",
            (unsigned long long)a, (unsigned long long)n);
}

int plat_readable(uint64_t a, uint64_t n) {
    // process_vm_readv on ourselves reports EFAULT for unmapped or unreadable pages without a signal.
    // Every argument is passed as a long: syscall() reads all six as longs, and its 6th (flags) goes on the stack,
    // where a plain int 0 is stored as 4 bytes. The other 4 were stale stack bytes, so flags was often nonzero and the
    // kernel answered EINVAL for mapped memory (half of the game's shader programs looked unreadable).
    if (!n) return 1;
    uint64_t page = a & ~0xFFFull, end = (a + n + 0xFFF) & ~0xFFFull;
    char b;
    for (; page < end; page += 0x1000) {
        struct iovec local = {&b, 1}, remote = {(void *)(uintptr_t)page, 1};
        if (syscall(SYS_process_vm_readv, (long)getpid(), &local, 1L, &remote, 1L, 0L) != 1) return 0;
    }
    return 1;
}

// ---- threads
struct PlatThread { pthread_t t; void (*fn)(void *); void *arg; char name[16]; };

static void *thread_entry(void *p) {
    PlatThread *t = p;
    if (t->name[0]) pthread_setname_np(pthread_self(), t->name);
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
    if (stack_bytes) pthread_attr_setstacksize(&at, stack_bytes);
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
    char n[16];
    snprintf(n, sizeof n, "%s", name);
    pthread_setname_np(pthread_self(), n);
}

void plat_thread_background(void) {}
void plat_thread_urgent(PlatThread *t, int on) { (void)t, (void)on; }
uint64_t plat_heap_free(void) { return ~0ull; }

void plat_yield(void) { sched_yield(); }
void plat_pause(void) { __builtin_ia32_pause(); }
uint32_t plat_thread_id(void) { return (uint32_t)syscall(SYS_gettid); }

void plat_mutex_init(PlatMutex *m) { pthread_mutex_init((pthread_mutex_t *)m->s, NULL); }
void plat_mutex_lock(PlatMutex *m) { pthread_mutex_lock((pthread_mutex_t *)m->s); }
void plat_mutex_unlock(PlatMutex *m) { pthread_mutex_unlock((pthread_mutex_t *)m->s); }

void plat_cond_init(PlatCond *c) {
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init((pthread_cond_t *)c->s, &a);
    pthread_condattr_destroy(&a);
}
void plat_cond_wait(PlatCond *c, PlatMutex *m) { pthread_cond_wait((pthread_cond_t *)c->s, (pthread_mutex_t *)m->s); }
void plat_cond_wait_until(PlatCond *c, PlatMutex *m, uint64_t deadline_ns) {
    struct timespec ts = {(time_t)(deadline_ns / 1000000000ull), (long)(deadline_ns % 1000000000ull)};
    pthread_cond_timedwait((pthread_cond_t *)c->s, (pthread_mutex_t *)m->s, &ts);
}
void plat_cond_signal(PlatCond *c) { pthread_cond_signal((pthread_cond_t *)c->s); }
void plat_cond_broadcast(PlatCond *c) { pthread_cond_broadcast((pthread_cond_t *)c->s); }

// ---- time
uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

uint64_t plat_wall_s(void) { return (uint64_t)time(NULL); }

void plat_sleep_ns(uint64_t ns) {
    struct timespec ts = {(time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull)};
    while (nanosleep(&ts, &ts) && errno == EINTR) {}
}

// ---- files
struct PlatFile { int fd; };

PlatFile *plat_open(const char *path, int write) {
    int fd = open(path, write ? O_RDWR | O_CREAT : O_RDONLY, 0644);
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

int64_t plat_pread(PlatFile *f, void *buf, uint64_t n, uint64_t off) {
    uint64_t done = 0;
    while (done < n) {
        ssize_t r = pread(f->fd, (char *)buf + done, n - done, (off_t)(off + done));
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return -1;
        if (r == 0) break;
        done += (uint64_t)r;
    }
    return (int64_t)done;
}

int64_t plat_pwrite(PlatFile *f, const void *buf, uint64_t n, uint64_t off) {
    uint64_t done = 0;
    while (done < n) {
        ssize_t r = pwrite(f->fd, (const char *)buf + done, n - done, (off_t)(off + done));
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
            mkdir(p, 0755);
            *s = '/';
        }
    return mkdir(p, 0755) == 0 || errno == EEXIST;
}

int plat_exists(const char *path) {
    struct stat st;
    if (stat(path, &st)) return 0;
    return S_ISDIR(st.st_mode) ? 2 : 1;
}

int plat_truncate(PlatFile *f, uint64_t size) { return ftruncate(f->fd, (off_t)size) ? -1 : 0; }

int plat_remove(const char *path) { return remove(path) ? -1 : 0; }

int plat_rename(const char *from, const char *to) { return rename(from, to) ? -1 : 0; }

int plat_mkdir(const char *path) { return mkdir(path, 0755) ? -1 : 0; }

int plat_dir_list(const char *path, void (*fn)(void *ctx, const char *name, int is_dir, uint64_t size), void *ctx) {
    DIR *d = opendir(path);
    if (!d) return -1;
    for (struct dirent *e; (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char full[1280];
        struct stat st;
        snprintf(full, sizeof full, "%s/%s", path, e->d_name);
        if (stat(full, &st)) continue;
        fn(ctx, e->d_name, S_ISDIR(st.st_mode), S_ISDIR(st.st_mode) ? 0 : (uint64_t)st.st_size);
    }
    closedir(d);
    return 0;
}

// ---- misc
static int g_log_fd = -1;

void plat_log_write(const char *p, size_t n) {
    (void)!write(2, p, n);
    if (g_log_fd < 0) {
        const char *path = getenv("FF_LOG");
        g_log_fd = path ? open(path, O_WRONLY | O_CREAT | O_APPEND, 0644) : -3;
        if (g_log_fd < 0) g_log_fd = -3;
    }
    if (g_log_fd >= 0) (void)!write(g_log_fd, p, n);
}

int plat_random(void *p, size_t n) { return getrandom(p, n, 0) == (ssize_t)n; }
const char *plat_getenv(const char *name) { return getenv(name); }
void plat_exit(int code) { _exit(code); }

void plat_restart(void) {   // the same program with the same arguments and environment
    static char text[16384];
    char *argv[256];
    int fd = open("/proc/self/cmdline", O_RDONLY), n = 0;
    ssize_t len = fd >= 0 ? read(fd, text, sizeof text - 1) : 0;
    if (fd >= 0) close(fd);
    for (char *p = text; p < text + len && n < 255; p += strlen(p) + 1) argv[n++] = p;
    argv[n] = NULL;
    if (n) execv("/proc/self/exe", argv);
}
void plat_fault_nowait(void) {}
uint32_t plat_cpu_count(void) { return (uint32_t)sysconf(_SC_NPROCESSORS_ONLN); }

static void (*g_crash)(uint64_t, uint64_t, int);

static void crash_handler(int sig, siginfo_t *si, void *uc) {
    ucontext_t *u = uc;
    uint64_t pc = (uint64_t)u->uc_mcontext.gregs[REG_RIP];
    if (g_crash) g_crash((uint64_t)(uintptr_t)si->si_addr, pc, sig);
    _exit(71);
}

void plat_install_crash_handler(void (*report)(uint64_t, uint64_t, int)) {
    g_crash = report;
    // An alternate signal stack per thread is not set up: guest threads have 256 MiB stacks, and a fault from a stack
    // overflow is reported by the kernel as SIGSEGV without our handler running.
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
}
