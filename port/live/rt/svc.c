// The SVC entry of the lifted code. Adapted from TotK Recomp runtime/svc.c (MIT; itself from MacNativeGames
// games/totk/runtime/services.c @ b75be8c, MIT): thread and synchronization SVCs (kernel.c), IPC (ipc.c), memory
// (memory.c), shared memory, Break, OutputDebugString, GetInfo, GetSystemTick and ExitProcess. Anything else stops
// with a named fatal, the caller and the guest backtrace.
#include <stdio.h>
#include <string.h>

#include "rt.h"
#include "diag/diag.h"

#define R_OK 0u
#define CUR_PROCESS 0xFFFF8001u

static uint64_t g_svcs;
static uint64_t g_tick0;

uint64_t rt_svc_count(void) { return __atomic_load_n(&g_svcs, __ATOMIC_RELAXED); }

// The guest's 19.2 MHz system counter (CNTPCT_EL0, GetSystemTick) from the host's monotonic clock.
uint64_t rt_ticks(void) {
    uint64_t ns = plat_now_ns();
    if (!g_tick0) g_tick0 = ns;
    ns -= g_tick0;
    return ns / 1000000000ull * 19200000ull + ns % 1000000000ull * 192ull / 10000ull;
}

static __attribute__((noreturn)) void svc_fatal(Cpu *c, uint32_t imm, uint64_t pc, const char *why) {
    char at[200];
    rt_logf("FATAL: svc #%#x at %s: %s\n  x0 %#llx x1 %#llx x2 %#llx x3 %#llx x4 %#llx x5 %#llx\n", imm,
            ldr_describe(pc, at, sizeof at), why, (unsigned long long)c->x[0], (unsigned long long)c->x[1],
            (unsigned long long)c->x[2], (unsigned long long)c->x[3], (unsigned long long)c->x[4],
            (unsigned long long)c->x[5]);
    kern_backtrace(c);
    rt_fatal("svc #%#x: %s", imm, why);
}

static uint64_t user_exception_context(void) {
    static void *page;
    if (!__atomic_load_n(&page, __ATOMIC_ACQUIRE)) {
        void *p = mem_kernel_alloc(0x1000, 0x1000), *expected = NULL;
        if (!__atomic_compare_exchange_n(&page, &expected, p, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            mem_kernel_free(p, 0x1000);
    }
    return (uint64_t)(uintptr_t)page;
}

// GetInfo(w1 id, w2 handle, x3 sub id -> x1)
static void get_info(Cpu *c, uint64_t pc) {
    uint32_t id = (uint32_t)c->x[1];
    uint64_t v = 0;
    if (mem_info(id, &v)) {
        c->x[0] = R_OK;
        c->x[1] = v;
        return;
    }
    switch (id) {
    case 0: v = 7; break;                       // core mask: the three application cores
    case 1: v = 0xfffffffff0000000ull; break;   // priority mask
    case 8: v = 0; break;                       // debugger attached
    case 10: v = 0; break;                      // idle tick count
    case 11:                                    // random entropy
        if (!plat_random(&v, sizeof v)) rt_fatal("GetInfo 11: no random bytes");
        break;
    case 18: v = RT_PROGRAM_ID; break;
    case 20: v = user_exception_context(); break;
    case 23: v = 1; break;                      // IsApplication
    case 24: v = 0; break;                      // FreeThreadCount
    case 25: v = 0; break;                      // ThreadTickCount
    case 26: v = 0; break;                      // IsSvcPermitted
    case 27: v = 0; break;                      // IoRegionHint
    case 0xF0000002: v = 0; break;              // ThreadTickCount (debug)
    default: {
        char why[96];
        snprintf(why, sizeof why, "GetInfo id %u (handle %#x, sub id %#llx)", id, (uint32_t)c->x[2],
                 (unsigned long long)c->x[3]);
        svc_fatal(c, 0x29, pc, why);
    }
    }
    c->x[0] = R_OK;
    c->x[1] = v;
}

// QueryMemory also covers the guest main thread's stack (memory.c knows it from mem_main_stack).

// MapSharedMemory(w0 handle, x1 address, x2 size, w3 permission)
static uint32_t map_shared(uint32_t h, uint64_t a, uint64_t n, uint32_t perm) {
    RtShmem *s = kern_handle_get(h, KERN_SHMEM);
    if (!s) return KERN_R_BAD_HANDLE;
    if (n != s->size) return KERN_R_INVALID_SIZE;
    if (s->mapped) return KERN_R_INVALID_STATE_MEM;
    uint32_t r = mem_map_dynamic(a, n, ST_SHARED, perm & 3);
    if (r) return r;
    if (s->lock) plat_mutex_lock(s->lock);
    memcpy((void *)(uintptr_t)a, s->staging, n);
    __atomic_store_n(&s->mapped, a, __ATOMIC_RELEASE);
    if (s->lock) plat_mutex_unlock(s->lock);
    rt_log("shared memory %s mapped at %#llx size %#llx", s->name, (unsigned long long)a, (unsigned long long)n);
    return R_OK;
}

static uint32_t unmap_shared(uint32_t h, uint64_t a, uint64_t n) {
    RtShmem *s = kern_handle_get(h, KERN_SHMEM);
    if (!s) return KERN_R_BAD_HANDLE;
    if (s->mapped != a) return KERN_R_INVALID_STATE_MEM;
    if (s->lock) plat_mutex_lock(s->lock);
    memcpy(s->staging, (const void *)(uintptr_t)a, n);
    __atomic_store_n(&s->mapped, 0, __ATOMIC_RELEASE);
    if (s->lock) plat_mutex_unlock(s->lock);
    return mem_unmap_dynamic(a, n);
}

void rt_svc(Cpu *c, uint32_t imm, uint64_t pc) {
    __atomic_fetch_add(&g_svcs, 1, __ATOMIC_RELAXED);
    kern_cpu_sample();
    diag_svc(imm, pc);   // diag: the thread report's last SVC, the profiler's SVC census
    if (rt_trace & RT_TRACE_SVC) {
        char at[200];
        rt_log("svc %#x at %s x0=%#llx x1=%#llx x2=%#llx x3=%#llx", imm, ldr_describe(pc, at, sizeof at),
               (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2],
               (unsigned long long)c->x[3]);
    }
    if (kern_svc(c, imm)) return;
    if (ipc_svc(c, imm)) return;
    uint64_t *x = c->x;
    switch (imm) {
    case 0x01: {   // SetHeapSize(x1 size -> x1 address)
        uint64_t a = 0;
        uint32_t r = mem_set_heap_size(x[1], &a);
        x[0] = r;
        if (!r) x[1] = a;
        return;
    }
    case 0x02: x[0] = mem_set_permission(x[0], x[1], (uint32_t)x[2]); return;
    case 0x03: x[0] = mem_set_attribute(x[0], x[1], (uint32_t)x[2], (uint32_t)x[3]); return;
    case 0x04: x[0] = mem_map(x[0], x[1], x[2]); return;
    case 0x05: x[0] = mem_unmap(x[0], x[1], x[2]); return;
    case 0x06: {   // QueryMemory(x0 MemoryInfo*, x2 address -> w1 page info)
        RtMemoryInfo mi;
        uint32_t r = mem_query(x[2], &mi);
        if (!r && x[0]) memcpy((void *)(uintptr_t)x[0], &mi, sizeof mi);
        x[0] = r;
        x[1] = 0;
        return;
    }
    case 0x13: x[0] = map_shared((uint32_t)x[0], x[1], x[2], (uint32_t)x[3]); return;
    case 0x14: x[0] = unmap_shared((uint32_t)x[0], x[1], x[2]); return;
    case 0x2C: x[0] = mem_map_physical(x[0], x[1]); return;
    case 0x2D: x[0] = mem_unmap_physical(x[0], x[1]); return;
    case 0x26: {   // Break(x0 reason, x1 info, x2 info size); bit 31 of the reason: notification only
        uint32_t result = 0;
        if (x[1] && x[2] >= 4 && mem_guest_readable(x[1], 4)) memcpy(&result, (const void *)(uintptr_t)x[1], 4);
        char at[200];
        rt_log("guest Break reason %#llx result %#x at %s", (unsigned long long)x[0], result,
               ldr_describe(pc, at, sizeof at));
        if (x[0] & 0x80000000ull) {
            x[0] = R_OK;
            return;
        }
        svc_fatal(c, imm, pc, "Break (the game or the SDK aborted)");
    }
    case 0x27: {   // OutputDebugString(x0 text, x1 size)
        uint64_t n = x[1];
        if (n > 65536) n = 65536;
        if (n) {
            rt_log_raw("[guest] ", 8);
            rt_log_raw((const char *)(uintptr_t)x[0], n);
            if (((const char *)(uintptr_t)x[0])[n - 1] != '\n') rt_log_raw("\n", 1);
        }
        x[0] = R_OK;
        return;
    }
    case 0x29: get_info(c, pc); return;
    case 0x1E: x[0] = rt_ticks(); return;   // GetSystemTick
    case 0x07: {   // ExitProcess
        char at[200];
        rt_log("guest ExitProcess at %s; exiting", ldr_describe(pc, at, sizeof at));
        plat_exit(0);
    }
    }
    svc_fatal(c, imm, pc, "not implemented");
}

void rt_brk(Cpu *c, uint32_t imm, uint64_t pc) {
    char at[200];
    rt_logf("FATAL: guest BRK #%#x at %s\n", imm, ldr_describe(pc, at, sizeof at));
    kern_backtrace(c);
    rt_fatal("guest BRK #%#x", imm);
}

void rt_udf(Cpu *c, uint64_t pc) {
    char at[200];
    rt_logf("FATAL: guest UDF at %s\n", ldr_describe(pc, at, sizeof at));
    kern_backtrace(c);
    rt_fatal("guest UDF");
}

// Generated-code hooks with no work in this runtime.
volatile int g_fnprof;
void fnprof_hit(uint64_t addr, uint64_t lr, uint64_t x0) { (void)addr, (void)lr, (void)x0; }
void rt_fpcr_rmode(uint64_t fpcr, uint64_t lr) {
    static int once;
    if (!once++) {
        char d[200];
        rt_log("guest sets a directed FP rounding mode (FPCR %#llx) from %s", (unsigned long long)fpcr,
               ldr_describe(lr, d, sizeof d));
    }
}
void rt_spin_gate(Cpu *c, uint64_t head) { (void)c, (void)head; plat_pause(); }
