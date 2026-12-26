// The operating-system layer of the FF Resonance live runtime. Every OS call of the runtime goes through these
// functions, so a PS4 build replaces platform_linux.c with one file and touches nothing else. Modelled on TotK Recomp
// runtime/platform/platform.h (MIT), cut down to what this runtime uses.
#pragma once
#include <stddef.h>
#include <stdint.h>

// ---- guest address space. Guest addresses are host addresses (identity mapping, TotK cpu.h LD/ST macros).
// Reserve [a, a+n) at exactly a, no access, no backing. 0 on failure (range taken).
int plat_reserve(uint64_t a, uint64_t n);
// Make [a, a+n) of a reserved range readable and writable, zero-filled on first touch. 0 on failure.
int plat_commit(uint64_t a, uint64_t n);
// Give the pages back and make the range inaccessible again (still reserved).
void plat_decommit(uint64_t a, uint64_t n);
enum { PLAT_PROT_NONE = 0, PLAT_PROT_READ = 1, PLAT_PROT_RW = 3 };
int plat_protect(uint64_t a, uint64_t n, int prot);
void *plat_alloc_pages(uint64_t n);   // anywhere, RW, zeroed; NULL on failure
// n bytes (a multiple of 2 MiB) RW at the upper end of the PS4's direct memory, ending `back` bytes below it: there or
// nowhere (NULL), so that what is given back joins the free memory below. fs.c's RomFS cache.
void *plat_high_take(uint64_t back, uint64_t n);
void plat_high_give(void *p, uint64_t back, uint64_t n);
int plat_readable(uint64_t a, uint64_t n);   // [a, a+n) can be read without a fault
// Guest memory handed to another mapping at the same address and back (memory.c mem_guest_rebind: the GPU's placed
// maps of NVN pools, vk_backend.c). [a, a+n) committed read/write, a and n multiples of the platform's page (16 KiB on
// the PS4). rebind calls map(ctx), which maps over the range with MAP_FIXED; on success the runtime gives its own
// backing of the range back and treats it as backed (no lazy faults) until unbind: 1, else 0 and nothing changed.
// unbind keeps the bytes: it copies them out, calls unmap(ctx), and puts its own memory holding them back in place.
int plat_guest_rebind(uint64_t a, uint64_t n, int (*map)(void *), void *ctx);
void plat_guest_unbind(uint64_t a, uint64_t n, void (*unmap)(void *), void *ctx);

// ---- threads
typedef struct PlatThread PlatThread;
// A host thread with its own stack of stack_bytes (reserved; backed on use). NULL on failure.
PlatThread *plat_thread_start(void (*fn)(void *), void *arg, const char *name, uint64_t stack_bytes);
void plat_thread_join(PlatThread *t);
void plat_thread_name(const char *name);   // names the calling thread for debuggers (truncated by the OS)
void plat_yield(void);
void plat_pause(void);   // spin-wait hint
uint32_t plat_thread_id(void);
// The calling thread gives way to the game's threads from now on (pipeline builders, file writers).
void plat_thread_background(void);
// ... and does not while t works on something another thread waits for (on 1; 0: background again)
void plat_thread_urgent(PlatThread *t, int on);
uint64_t plat_heap_free(void);   // bytes left in the C heap (all ones: no fixed size)

// Mutex and condition variable. Opaque storage large enough for pthreads and for the PS4's scePthread objects.
typedef struct { _Alignas(16) unsigned char s[64]; } PlatMutex;
typedef struct { _Alignas(16) unsigned char s[64]; } PlatCond;
void plat_mutex_init(PlatMutex *m);    // recursive: no
void plat_mutex_lock(PlatMutex *m);
void plat_mutex_unlock(PlatMutex *m);
void plat_cond_init(PlatCond *c);      // waits on the monotonic clock
// 1 when guest memory at a was never touched: it reads as zero, and a read would back it for good. *len: how much of
// [a, a+n) from a on is alike. 0 for everything else (gfx/tex_deswizzle.c has the default).
int plat_run(uint64_t a, uint64_t n, uint64_t *len);
// Guest pages of 16 KiB backed so far, and the time that took, over all threads (0 where the system does it itself).
void plat_backed_stats(uint64_t *pages, uint64_t *ns);
// The calling thread's page faults never wait for memory (the replay thread frees it, its helpers are waited for by it).
void plat_fault_nowait(void);
void plat_cond_wait(PlatCond *c, PlatMutex *m);
void plat_cond_wait_until(PlatCond *c, PlatMutex *m, uint64_t deadline_ns);   // monotonic plat_now_ns deadline
void plat_cond_signal(PlatCond *c);
void plat_cond_broadcast(PlatCond *c);

// Non-local exit from a guest thread (ExitThread): a jump buffer saved at the thread start.
typedef struct { _Alignas(16) uint64_t s[40]; } PlatJmp;
#define plat_jmp_save(j) __builtin_setjmp((void **)(j)->s)
__attribute__((noreturn)) static inline void plat_jmp_go(PlatJmp *j) { __builtin_longjmp((void **)j->s, 1); }

// ---- time
uint64_t plat_now_ns(void);              // monotonic
uint64_t plat_wall_s(void);              // POSIX time, seconds
void plat_sleep_ns(uint64_t ns);

// ---- files (read-only data: module images, RomFS sources; read/write: saves)
typedef struct PlatFile PlatFile;
PlatFile *plat_open(const char *path, int write);   // NULL if it cannot be opened
int64_t plat_file_size(PlatFile *f);
int64_t plat_pread(PlatFile *f, void *buf, uint64_t n, uint64_t off);    // bytes read, -1 on error
int64_t plat_pwrite(PlatFile *f, const void *buf, uint64_t n, uint64_t off);
void plat_close(PlatFile *f);
int plat_mkdir_p(const char *path);
int plat_exists(const char *path);       // 1 file, 2 directory, 0 none
int plat_truncate(PlatFile *f, uint64_t size);   // 0 on success
int plat_remove(const char *path);       // file or empty directory; 0 on success
int plat_rename(const char *from, const char *to);
int plat_mkdir(const char *path);        // 0 on success, -1 (exists or error)
// Lists a directory (no "." or ".."): calls fn for each entry; is_dir 1 for directories. -1 if it cannot be read.
int plat_dir_list(const char *path, void (*fn)(void *ctx, const char *name, int is_dir, uint64_t size), void *ctx);

// ---- misc
void plat_log_write(const char *p, size_t n);   // the run log (stderr and the log file)
int plat_random(void *p, size_t n);
const char *plat_getenv(const char *name);
__attribute__((noreturn)) void plat_exit(int code);
void plat_restart(void);                 // ends this process and starts the program again; returns only if refused
uint32_t plat_cpu_count(void);
// Fatal faults (SIGSEGV etc.) call this with the faulting address and the host pc, then exit.
void plat_install_crash_handler(void (*report)(uint64_t addr, uint64_t host_pc, int sig));
