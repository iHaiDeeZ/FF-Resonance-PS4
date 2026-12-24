// Guest memory: the Horizon memory SVCs over a fixed identity-mapped layout (rt.h). Adapted from TotK Recomp
// runtime/memory.c (MIT): SetHeapSize, module data permissions, stacks moved by copy (MapMemory), the alias region's
// page map (MapPhysicalMemory), QueryMemory and the kernel-region allocator. Dropped: write watch, frozen regions, lazy
// heap commit, re-exec on address collisions. Added: maps the SDK places itself (shared memory) anywhere in the free
// part of the ASLR region.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"

#define PAGE 0x1000ull
#define ALIAS_PAGES (RT_ALIAS_SIZE / PAGE)
#define MAX_STACK_MAPS 4096
#define MAX_DYN 1024
#define ATTR_PERMISSION_LOCKED 0x80u   // module page table: bit 7 = the SDK locked the permission (RELRO)
#define R_OK 0u

typedef struct { uint64_t dst, src, size; } StackMap;
typedef struct { uint64_t base, size; uint32_t state, perm; } DynMap;

static PlatMutex lock;
static uint64_t heap_size, alias_bytes;
static uint8_t *alias_pages;
static StackMap stack_maps[MAX_STACK_MAPS];
static unsigned nstack_maps;
static DynMap dyn[MAX_DYN];
static unsigned ndyn;
static uint8_t *module_perm[16];
static uint64_t main_stack_base, main_stack_size;

static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }
static int overlaps(uint64_t a, uint64_t n, uint64_t b, uint64_t m) { return a < b + m && b < a + n; }
static int inside(uint64_t a, uint64_t n, uint64_t b, uint64_t m) { return a >= b && n <= m && a - b <= m - n; }

static void commit(uint64_t a, uint64_t n, const char *what) {
    if (!plat_commit(a, n)) rt_fatal("memory: commit %s %#llx+%#llx failed", what, (unsigned long long)a,
                                     (unsigned long long)n);
}

static void reserve(uint64_t a, uint64_t n, const char *what) {
    if (!plat_reserve(a, n)) rt_fatal("memory: cannot reserve the %s at %#llx+%#llx", what, (unsigned long long)a,
                                      (unsigned long long)n);
}

void mem_init(void) {
    static int done;
    if (done) return;
    done = 1;
    plat_mutex_init(&lock);
    reserve(RT_STACK_BASE, RT_STACK_SIZE, "stack region");
    reserve(RT_HEAP_BASE, RT_HEAP_SIZE, "heap region");
    reserve(RT_ALIAS_BASE, RT_ALIAS_SIZE, "alias region");
    reserve(RT_KERNEL_BASE, RT_KERNEL_SIZE, "kernel region");
    reserve(RT_HOSTFN_BASE, RT_HOSTFN_SIZE, "host-function window");
    alias_pages = calloc(ALIAS_PAGES, 1);
    if (!alias_pages) rt_fatal("memory: alias page map");
}

// The guest main thread's stack (kernel.c): the top of the stack region.
void mem_main_stack(uint64_t size, uint64_t *base) {
    main_stack_size = size;
    main_stack_base = RT_STACK_BASE + RT_STACK_SIZE - size;
    commit(main_stack_base, size, "main thread stack");
    *base = main_stack_base;
}

static uint64_t image_bytes(void) {
    uint64_t n = 0;
    for (int i = 0; i < ldr_count(); i++) n += ldr_module(i)->size;
    return align_up(n, PAGE);
}

// ---- 0x01 SetHeapSize
uint32_t mem_set_heap_size(uint64_t size, uint64_t *addr) {
    plat_mutex_lock(&lock);
    if (size > RT_HEAP_SIZE || size % 0x200000 || size + image_bytes() + alias_bytes > RT_POOL) {
        plat_mutex_unlock(&lock);
        rt_log("SetHeapSize(%#llx) refused (pool %#llx, alias %#llx in use)", (unsigned long long)size,
               (unsigned long long)RT_POOL, (unsigned long long)alias_bytes);
        return KERN_R_OUT_OF_RESOURCE;
    }
    if (size > heap_size) commit(RT_HEAP_BASE + heap_size, size - heap_size, "heap");
    else if (size < heap_size) plat_decommit(RT_HEAP_BASE + size, heap_size - size);
    heap_size = size;
    plat_mutex_unlock(&lock);
    if (rt_trace & RT_TRACE_MEM) rt_log("SetHeapSize %#llx", (unsigned long long)size);
    if (addr) *addr = RT_HEAP_BASE;
    return R_OK;
}

#ifndef FF_PS4
// vk_diag_replay.inc's timing loop: plat_readable asks the kernel here, which a live run's heap addresses never do.
// 1: the ranges it refuses are noted (the first frames), 2: everything else is readable (the capture's memory stays).
int mem_diag_memo;
static int diag_readable(uint64_t a, uint64_t n) {
    static struct { uint64_t a, n; } bad[4096];   // (by hash, 0: free)
    uint64_t i = (a * 0x9E3779B97F4A7C15ull ^ n) >> 52;
    if (mem_diag_memo == 1) {
        int r = plat_readable(a, n);
        for (int k = 0; !r && a && k < 4096; k++, i = (i + 1) & 4095) {
            if (bad[i].a == a && bad[i].n == n) break;
            if (!bad[i].a) { bad[i].a = a, bad[i].n = n; break; }
        }
        return r;
    }
    if (!a) return 0;
    for (; bad[i].a; i = (i + 1) & 4095) if (bad[i].a == a && bad[i].n == n) return 0;
    return 1;
}
#endif
int mem_guest_readable(uint64_t a, uint64_t n) {
    if (a + n < a) return 0;
#ifndef FF_PS4
    if (mem_diag_memo) return diag_readable(a, n);
#endif
    uint64_t hs = __atomic_load_n(&heap_size, __ATOMIC_ACQUIRE);
    if (inside(a, n, RT_HEAP_BASE, hs)) return 1;
    for (int i = 0; i < ldr_count(); i++)
        if (inside(a, n, ldr_module(i)->base, ldr_module(i)->size)) return 1;
    return plat_readable(a, n);
}

// ---- guest memory under another mapping (rt.h; the GPU's placed maps of NVN pools, vk_backend.c)
// The platform does the work (plat_guest_rebind / plat_guest_unbind); the memory lock keeps heap and alias changes
// (commits, decommits of the same pages) out of the way meanwhile.
int mem_guest_rebind(uint64_t a, uint64_t n, int (*map)(void *), void *ctx) {
    if (!n || a + n < a) return 0;
    plat_mutex_lock(&lock);
    int ok = plat_guest_rebind(a, n, map, ctx);
    plat_mutex_unlock(&lock);
    if (rt_trace & RT_TRACE_MEM) rt_log("guest memory %#llx+%#llx under a GPU map: %d", (unsigned long long)a,
                                        (unsigned long long)n, ok);
    return ok;
}

void mem_guest_unbind(uint64_t a, uint64_t n, void (*unmap)(void *), void *ctx) {
    plat_mutex_lock(&lock);
    plat_guest_unbind(a, n, unmap, ctx);
    plat_mutex_unlock(&lock);
    if (rt_trace & RT_TRACE_MEM) rt_log("guest memory %#llx+%#llx back from a GPU map", (unsigned long long)a,
                                        (unsigned long long)n);
}

// ---- module data permissions (0x02, 0x03)
static int module_index(uint64_t a) {
    for (int i = 0; i < ldr_count(); i++)
        if (a - ldr_module(i)->base < ldr_module(i)->size) return i;
    return -1;
}

static uint8_t *perm_table(int i) {
    if (!module_perm[i]) {
        const RtLoaded *m = ldr_module(i);
        size_t n = (m->size - m->data_off) / PAGE;
        module_perm[i] = malloc(n);
        if (!module_perm[i]) rt_fatal("memory: module permission table");
        memset(module_perm[i], PERM_RW, n);
    }
    return module_perm[i];
}

static unsigned module_page_perm(int i, uint64_t off) {
    const RtLoaded *m = ldr_module(i);
    if (off < m->data_off) return off < align_up(m->text_end, PAGE) ? PERM_RX : PERM_R;
    return module_perm[i] ? module_perm[i][(off - m->data_off) / PAGE] : PERM_RW;
}

static int module_data(uint64_t a, uint64_t n) {
    int i = module_index(a);
    if (i < 0) return -1;
    const RtLoaded *m = ldr_module(i);
    uint64_t off = a - m->base;
    return off >= m->data_off && n <= m->size - off ? i : -1;
}

uint32_t mem_set_permission(uint64_t a, uint64_t n, uint32_t perm) {
    if (a & (PAGE - 1)) return KERN_R_INVALID_ADDRESS;
    if (!n || (n & (PAGE - 1))) return KERN_R_INVALID_SIZE;
    if (perm != PERM_NONE && perm != PERM_R && perm != PERM_RW) return 0xd801u;
    int i = module_data(a, n);
    if (i < 0) {
        rt_log("SetMemoryPermission %#llx+%#llx perm %u outside module data: refused", (unsigned long long)a,
               (unsigned long long)n, perm);
        return KERN_R_INVALID_STATE_MEM;
    }
    const RtLoaded *m = ldr_module(i);
    plat_mutex_lock(&lock);
    uint8_t *t = perm_table(i) + (a - m->base - m->data_off) / PAGE;
    for (uint64_t p = 0; p < n / PAGE; p++)
        if (t[p] & ATTR_PERMISSION_LOCKED) {
            plat_mutex_unlock(&lock);
            return KERN_R_INVALID_STATE_MEM;
        }
    memset(t, (int)perm, n / PAGE);
    // A read-only range stays writable on the host: the page protection of the PS4 is 16 KiB, and nothing gains from
    // trapping a guest write there. QueryMemory reports what the game asked for.
    plat_mutex_unlock(&lock);
    if (rt_trace & RT_TRACE_MEM)
        rt_log("%s data permission +%#llx size %#llx perm %u", m->name, (unsigned long long)(a - m->base),
               (unsigned long long)n, perm);
    return R_OK;
}

uint32_t mem_set_attribute(uint64_t a, uint64_t n, uint32_t mask, uint32_t at) {
    if (a & (PAGE - 1)) return KERN_R_INVALID_ADDRESS;
    if (!n || (n & (PAGE - 1))) return KERN_R_INVALID_SIZE;
    // Uncached (MemoryAttribute bit 3): the SDK sets it on nvdec/NvRm buffers when a movie starts. The host has no
    // uncached mappings and does not model those engines' caches, so the attribute changes nothing; set or cleared, it is
    // accepted on mapped memory. Without this the first movie aborts the game (SetMemoryAttributeImpl, result 0xd401).
    if (mask == 0x8 && (at & ~0x8u) == 0)
        return mem_guest_readable(a, n) ? R_OK : KERN_R_INVALID_STATE_MEM;
    int i = module_data(a, n);
    if (i < 0 || mask != 0x10 || at != 0x10) {
        rt_log("SetMemoryAttribute %#llx+%#llx mask %#x attr %#x: not a module RELRO lock", (unsigned long long)a,
               (unsigned long long)n, mask, at);
        return i < 0 ? KERN_R_INVALID_STATE_MEM : 0xd801u;
    }
    const RtLoaded *m = ldr_module(i);
    plat_mutex_lock(&lock);
    uint8_t *t = perm_table(i) + (a - m->base - m->data_off) / PAGE;
    for (uint64_t p = 0; p < n / PAGE; p++) t[p] |= ATTR_PERMISSION_LOCKED;
    plat_mutex_unlock(&lock);
    return R_OK;
}

// ---- 0x04/0x05 MapMemory, UnmapMemory: thread stacks move from heap or alias into the stack region by copy; the
// source is inaccessible while moved and gets the contents back on unmap (TotK memory.c stack_move).
static int alias_all_mapped(uint64_t a, uint64_t n) {
    uint64_t first = (a - RT_ALIAS_BASE) / PAGE;
    for (uint64_t i = 0; i < n / PAGE; i++)
        if (!alias_pages[first + i]) return 0;
    return 1;
}

static uint32_t stack_move(int unmap, uint64_t dst, uint64_t src, uint64_t n) {
    if (!n || ((dst | src | n) & (PAGE - 1))) return KERN_R_INVALID_ADDRESS;
    if (!inside(dst, n, RT_STACK_BASE, RT_STACK_SIZE) || overlaps(dst, n, main_stack_base, main_stack_size))
        return KERN_R_INVALID_REGION;
    int in_heap = inside(src, n, RT_HEAP_BASE, heap_size), in_alias = inside(src, n, RT_ALIAS_BASE, RT_ALIAS_SIZE);
    int in_data = 0;   // a module's .data/.bss (CodeData: the SDK maps its own worker thread stacks from there)
    for (int i = 0; i < ldr_count(); i++) {
        const RtLoaded *m = ldr_module(i);
        in_data |= inside(src, n, m->base + m->data_off, m->size - m->data_off);
    }
    if (!in_heap && !in_alias && !in_data) return KERN_R_INVALID_REGION;
    plat_mutex_lock(&lock);
    uint32_t r = R_OK;
    if (in_alias && !alias_all_mapped(src, n)) {
        r = KERN_R_INVALID_REGION;
        goto out;
    }
    unsigned found = nstack_maps;
    for (unsigned i = 0; i < nstack_maps; i++)
        if (stack_maps[i].dst == dst && stack_maps[i].src == src && stack_maps[i].size == n) found = i;
    if (unmap) {
        if (found == nstack_maps) {
            r = KERN_R_INVALID_STATE_MEM;
            goto out;
        }
        plat_protect(src, n, PLAT_PROT_RW);
        memcpy((void *)(uintptr_t)src, (const void *)(uintptr_t)dst, n);
        plat_decommit(dst, n);
        stack_maps[found] = stack_maps[--nstack_maps];
    } else {
        if (nstack_maps == MAX_STACK_MAPS) {
            r = KERN_R_OUT_OF_RESOURCE;
            goto out;
        }
        for (unsigned i = 0; i < nstack_maps; i++)
            if (overlaps(dst, n, stack_maps[i].dst, stack_maps[i].size) ||
                overlaps(src, n, stack_maps[i].src, stack_maps[i].size)) {
                r = KERN_R_INVALID_STATE_MEM;
                goto out;
            }
        commit(dst, n, "moved stack");
        memcpy((void *)(uintptr_t)dst, (const void *)(uintptr_t)src, n);
        plat_protect(src, n, PLAT_PROT_NONE);
        stack_maps[nstack_maps++] = (StackMap){dst, src, n};
    }
out:
    plat_mutex_unlock(&lock);
    if (rt_trace & RT_TRACE_MEM)
        rt_log("%sMapMemory %#llx <- %#llx size %#llx -> %#x", unmap ? "Un" : "", (unsigned long long)dst,
               (unsigned long long)src, (unsigned long long)n, r);
    return r;
}

uint32_t mem_map(uint64_t dst, uint64_t src, uint64_t n) { return stack_move(0, dst, src, n); }
uint32_t mem_unmap(uint64_t dst, uint64_t src, uint64_t n) { return stack_move(1, dst, src, n); }

// ---- 0x2C/0x2D MapPhysicalMemory, UnmapPhysicalMemory: only the still-unmapped pages of the range change.
static void alias_runs(uint64_t first, uint64_t count, uint8_t want, int do_commit) {
    uint64_t i = 0;
    while (i < count) {
        if (alias_pages[first + i] != want) { i++; continue; }
        uint64_t j = i;
        while (j < count && alias_pages[first + j] == want) j++;
        uint64_t a = RT_ALIAS_BASE + (first + i) * PAGE, n = (j - i) * PAGE;
        if (do_commit) commit(a, n, "physical memory");
        else plat_decommit(a, n);
        memset(alias_pages + first + i, !want, j - i);
        i = j;
    }
}

static uint32_t alias_map(int unmap, uint64_t a, uint64_t n) {
    if (!n || ((a | n) & (PAGE - 1))) return KERN_R_INVALID_ADDRESS;
    if (!inside(a, n, RT_ALIAS_BASE, RT_ALIAS_SIZE)) return KERN_R_INVALID_REGION;
    uint64_t first = (a - RT_ALIAS_BASE) / PAGE, count = n / PAGE;
    plat_mutex_lock(&lock);
    uint32_t r = R_OK;
    if (unmap) {
        for (unsigned i = 0; i < nstack_maps; i++)
            if (overlaps(a, n, stack_maps[i].src, stack_maps[i].size)) {
                r = KERN_R_INVALID_REGION;
                goto out;
            }
        uint64_t released = 0;
        for (uint64_t i = 0; i < count; i++) released += alias_pages[first + i];
        alias_runs(first, count, 1, 0);
        alias_bytes -= released * PAGE;
    } else {
        uint64_t fresh = 0;
        for (uint64_t i = 0; i < count; i++) fresh += !alias_pages[first + i];
        if (fresh * PAGE + alias_bytes + heap_size + image_bytes() > RT_POOL) {
            r = KERN_R_LIMIT_REACHED;
            goto out;
        }
        alias_runs(first, count, 0, 1);
        alias_bytes += fresh * PAGE;
    }
out:
    plat_mutex_unlock(&lock);
    if (r || (rt_trace & RT_TRACE_MEM))
        rt_log("%sMapPhysicalMemory %#llx+%#llx -> %#x (alias %#llx used, heap %#llx)", unmap ? "Un" : "",
               (unsigned long long)a, (unsigned long long)n, r, (unsigned long long)alias_bytes,
               (unsigned long long)heap_size);
    return r;
}

uint32_t mem_map_physical(uint64_t a, uint64_t n) { return alias_map(0, a, n); }
uint32_t mem_unmap_physical(uint64_t a, uint64_t n) { return alias_map(1, a, n); }

// ---- maps placed by the SDK in the free part of the ASLR region
static int fixed_overlap(uint64_t a, uint64_t n) {
    if (overlaps(a, n, RT_STACK_BASE, RT_STACK_SIZE) || overlaps(a, n, RT_HEAP_BASE, RT_HEAP_SIZE) ||
        overlaps(a, n, RT_ALIAS_BASE, RT_ALIAS_SIZE) || overlaps(a, n, RT_KERNEL_BASE, RT_KERNEL_SIZE) ||
        overlaps(a, n, RT_HOSTFN_BASE, RT_HOSTFN_SIZE))
        return 1;
    for (int i = 0; i < ldr_count(); i++)
        if (overlaps(a, n, ldr_module(i)->base, ldr_module(i)->size)) return 1;
    for (unsigned i = 0; i < ndyn; i++)
        if (overlaps(a, n, dyn[i].base, dyn[i].size)) return 1;
    return 0;
}

uint32_t mem_map_dynamic(uint64_t a, uint64_t n, uint32_t state, uint32_t perm) {
    if (!n || ((a | n) & (PAGE - 1))) return KERN_R_INVALID_ADDRESS;
    if (!inside(a, n, RT_ASLR_BASE, RT_ASLR_END - RT_ASLR_BASE)) return KERN_R_INVALID_REGION;
    plat_mutex_lock(&lock);
    uint32_t r = R_OK;
    if (fixed_overlap(a, n) || ndyn == MAX_DYN) r = KERN_R_INVALID_STATE_MEM;
    else if (!plat_reserve(a, n) || !plat_commit(a, n)) r = KERN_R_OUT_OF_RESOURCE;
    else {
        unsigned i = ndyn++;
        while (i > 0 && dyn[i - 1].base > a) { dyn[i] = dyn[i - 1]; i--; }
        dyn[i] = (DynMap){a, n, state, perm};
    }
    plat_mutex_unlock(&lock);
    if (r || (rt_trace & RT_TRACE_MEM))
        rt_log("map %#llx+%#llx state %#x perm %u -> %#x", (unsigned long long)a, (unsigned long long)n, state, perm, r);
    return r;
}

uint32_t mem_unmap_dynamic(uint64_t a, uint64_t n) {
    plat_mutex_lock(&lock);
    uint32_t r = KERN_R_INVALID_STATE_MEM;
    for (unsigned i = 0; i < ndyn; i++)
        if (dyn[i].base == a && dyn[i].size == n) {
            plat_decommit(a, n);
            memmove(dyn + i, dyn + i + 1, (ndyn - i - 1) * sizeof *dyn);
            ndyn--;
            r = R_OK;
            break;
        }
    plat_mutex_unlock(&lock);
    return r;
}

// ---- 0x06 QueryMemory
static uint64_t run_end(const uint8_t *p, uint64_t i, uint64_t n, uint8_t v) {
    while (i < n && p[i] == v) i++;
    return i;
}
static uint64_t run_start(const uint8_t *p, uint64_t i, uint8_t v) {
    while (i > 0 && p[i - 1] == v) i--;
    return i;
}

// The free gap around a: bounded by every occupied range (fixed regions, modules, maps), the ASLR bounds, and, inside
// the stack region, the moved stacks and the main stack.
static void free_gap(uint64_t a, uint64_t *base, uint64_t *size) {
    uint64_t lo = RT_ASLR_BASE, hi = RT_ASLR_END;
    RtRange known[16 + MAX_DYN + 2 * MAX_STACK_MAPS / 64];
    int n = 0;
    int in_stack = a - RT_STACK_BASE < RT_STACK_SIZE;
    int in_heap = a - RT_HEAP_BASE < RT_HEAP_SIZE;
    if (in_stack) lo = RT_STACK_BASE, hi = RT_STACK_BASE + RT_STACK_SIZE;
    else if (in_heap) lo = RT_HEAP_BASE + heap_size, hi = RT_HEAP_BASE + RT_HEAP_SIZE;
    else {
        known[n++] = (RtRange){RT_STACK_BASE, RT_STACK_SIZE};
        known[n++] = (RtRange){RT_HEAP_BASE, RT_HEAP_SIZE};
        known[n++] = (RtRange){RT_ALIAS_BASE, RT_ALIAS_SIZE};
        known[n++] = (RtRange){RT_KERNEL_BASE, RT_KERNEL_SIZE};
        known[n++] = (RtRange){RT_HOSTFN_BASE, RT_HOSTFN_SIZE};
        for (int i = 0; i < ldr_count(); i++) known[n++] = (RtRange){ldr_module(i)->base, ldr_module(i)->size};
        for (unsigned i = 0; i < ndyn; i++) known[n++] = (RtRange){dyn[i].base, dyn[i].size};
    }
    for (int i = 0; i < n; i++) {
        uint64_t e = known[i].base + known[i].size;
        if (e <= a && e > lo) lo = e;
        if (known[i].base > a && known[i].base < hi) hi = known[i].base;
    }
    if (in_stack) {
        if (main_stack_size && main_stack_base > a && main_stack_base < hi) hi = main_stack_base;
        for (unsigned i = 0; i < nstack_maps; i++) {
            uint64_t b = stack_maps[i].dst, e = b + stack_maps[i].size;
            if (e <= a && e > lo) lo = e;
            if (b > a && b < hi) hi = b;
        }
    }
    *base = lo;
    *size = hi - lo;
}

uint32_t mem_query(uint64_t a, RtMemoryInfo *out) {
    RtMemoryInfo r = {.base = a & ~(PAGE - 1), .size = PAGE};
    plat_mutex_lock(&lock);
    int mi;
    if (a >= RT_ADDRESS_LIMIT) {
        r = (RtMemoryInfo){.base = RT_ADDRESS_LIMIT, .size = 0 - RT_ADDRESS_LIMIT, .state = ST_INACCESSIBLE};
    } else if (a < RT_ASLR_BASE) {
        r = (RtMemoryInfo){.base = 0, .size = RT_ASLR_BASE, .state = ST_INACCESSIBLE};
    } else if (a >= RT_ASLR_END) {
        r = (RtMemoryInfo){.base = RT_ASLR_END, .size = RT_ADDRESS_LIMIT - RT_ASLR_END, .state = ST_INACCESSIBLE};
    } else if ((mi = module_index(a)) >= 0) {
        const RtLoaded *m = ldr_module(mi);
        uint64_t off = (a - m->base) & ~(PAGE - 1), lo = off, hi = off + PAGE;
        unsigned perm = module_page_perm(mi, off);
        int data = off >= m->data_off;
        uint64_t limit = data ? m->data_off : 0, end = data ? m->size : m->data_off;
        while (lo > limit && module_page_perm(mi, lo - PAGE) == perm) lo -= PAGE;
        while (hi < end && module_page_perm(mi, hi) == perm) hi += PAGE;
        r = (RtMemoryInfo){.base = m->base + lo, .size = hi - lo, .state = data ? ST_CODEDATA : ST_CODE,
                           .perm = perm & 7, .attr = perm & ATTR_PERMISSION_LOCKED ? 0x10 : 0};
    } else if (a - RT_HEAP_BASE < heap_size) {
        r = (RtMemoryInfo){.base = RT_HEAP_BASE, .size = heap_size, .state = ST_NORMAL, .perm = PERM_RW};
    } else if (a - RT_ALIAS_BASE < RT_ALIAS_SIZE) {
        uint64_t p = (a - RT_ALIAS_BASE) / PAGE;
        uint8_t v = alias_pages[p];
        uint64_t s = run_start(alias_pages, p, v), e = run_end(alias_pages, p, ALIAS_PAGES, v);
        r = (RtMemoryInfo){.base = RT_ALIAS_BASE + s * PAGE, .size = (e - s) * PAGE,
                           .state = v ? ST_NORMAL : ST_FREE, .perm = v ? PERM_RW : PERM_NONE};
    } else if (a - RT_KERNEL_BASE < RT_KERNEL_SIZE) {
        r = (RtMemoryInfo){.base = RT_KERNEL_BASE, .size = RT_KERNEL_SIZE, .state = ST_THREADLOCAL, .perm = PERM_RW};
    } else if (a - RT_HOSTFN_BASE < RT_HOSTFN_SIZE) {
        r = (RtMemoryInfo){.base = RT_HOSTFN_BASE, .size = RT_HOSTFN_SIZE, .state = ST_INACCESSIBLE};
    } else if (main_stack_size && a - main_stack_base < main_stack_size) {
        r = (RtMemoryInfo){.base = main_stack_base, .size = main_stack_size, .state = ST_STACK, .perm = PERM_RW};
    } else {
        int found = 0;
        for (unsigned i = 0; i < ndyn && !found; i++)
            if (a - dyn[i].base < dyn[i].size) {
                r = (RtMemoryInfo){.base = dyn[i].base, .size = dyn[i].size, .state = dyn[i].state, .perm = dyn[i].perm};
                found = 1;
            }
        for (unsigned i = 0; i < nstack_maps && !found; i++) {
            const StackMap *m = &stack_maps[i];
            if (a - m->dst < m->size) {
                r = (RtMemoryInfo){.base = m->dst, .size = m->size, .state = ST_STACK, .perm = PERM_RW};
                found = 1;
            }
        }
        if (!found) {
            free_gap(a, &r.base, &r.size);
            r.state = ST_FREE;
            r.perm = PERM_NONE;
        }
    }
    // A moved stack's source: Normal without access, locked (MNG services.c); a free run around it is clipped.
    for (unsigned i = 0; i < nstack_maps; i++) {
        const StackMap *m = &stack_maps[i];
        if (a - m->src < m->size) {
            r = (RtMemoryInfo){.base = m->src, .size = m->size, .state = ST_NORMAL, .perm = PERM_NONE, .attr = 4};
            break;
        }
        if (r.state == ST_NORMAL && overlaps(r.base, r.size, m->src, m->size)) {
            uint64_t lo = r.base, hi = r.base + r.size, b = m->src, e = b + m->size;
            if (e <= a && e > lo) lo = e;
            if (b > a && b < hi) hi = b;
            r.base = lo;
            r.size = hi - lo;
        }
    }
    plat_mutex_unlock(&lock);
    if (out) *out = r;
    return R_OK;
}

// ---- GetInfo memory ids
int mem_info(uint32_t id, uint64_t *out) {
    uint64_t v;
    switch (id) {
    case 2: v = RT_ALIAS_BASE; break;
    case 3: v = RT_ALIAS_SIZE; break;
    case 4: v = RT_HEAP_BASE; break;
    case 5: v = RT_HEAP_SIZE; break;
    case 6: case 21: v = RT_POOL; break;
    case 7: case 22:
        plat_mutex_lock(&lock);
        v = image_bytes() + heap_size + alias_bytes;
        plat_mutex_unlock(&lock);
        break;
    case 12: v = RT_ASLR_BASE; break;
    case 13: v = RT_ASLR_END - RT_ASLR_BASE; break;
    case 14: v = RT_STACK_BASE; break;
    case 15: v = RT_STACK_SIZE; break;
    case 16: v = 32ull << 20; break;   // system resource budget
    case 17: v = 1ull << 20; break;    // system resource in use
    case 28: v = 0; break;             // AliasRegionExtraSize
    default: return 0;
    }
    *out = v;
    return 1;
}

// ---- kernel region: power-of-two blocks, a free list per size, bump allocation with commit in 64 KiB steps.
#define KCLASSES 29
#define KMIN_SHIFT 6
#define KCOMMIT 0x10000ull
typedef struct KFree { struct KFree *next; } KFree;
static KFree *kfree_list[KCLASSES];
static uint64_t kbump, kcommitted;
static PlatMutex klock;
static int klock_ready;

static int kclass(uint64_t size) {
    int s = KMIN_SHIFT;
    while ((1ull << s) < size) s++;
    return s - KMIN_SHIFT;
}

void *mem_kernel_alloc(uint64_t size, uint64_t align) {
    if (!klock_ready) {
        plat_mutex_init(&klock);
        klock_ready = 1;
    }
    if (align > KCOMMIT || (align & (align - 1))) rt_fatal("mem_kernel_alloc: alignment %#llx", (unsigned long long)align);
    uint64_t want = size > align ? size : align;
    int k = kclass(want ? want : 1);
    if (k >= KCLASSES) rt_fatal("mem_kernel_alloc: %#llx bytes", (unsigned long long)size);
    uint64_t bytes = 1ull << (k + KMIN_SHIFT), al = bytes < KCOMMIT ? bytes : KCOMMIT;
    plat_mutex_lock(&klock);
    KFree *f = kfree_list[k];
    void *p;
    if (f) {
        kfree_list[k] = f->next;
        p = f;
    } else {
        uint64_t a = align_up(kbump ? kbump : RT_KERNEL_BASE, al);
        if (a + bytes > RT_KERNEL_BASE + RT_KERNEL_SIZE) rt_fatal("kernel region exhausted");
        uint64_t need = align_up(a + bytes, KCOMMIT);
        if (!kcommitted) kcommitted = RT_KERNEL_BASE;
        if (need > kcommitted) {
            commit(kcommitted, need - kcommitted, "kernel region");
            kcommitted = need;
        }
        kbump = a + bytes;
        p = (void *)(uintptr_t)a;
    }
    plat_mutex_unlock(&klock);
    memset(p, 0, size ? size : 1);
    return p;
}

void mem_kernel_free(void *p, uint64_t size) {
    if (!p) return;
    if ((uint64_t)(uintptr_t)p - RT_KERNEL_BASE >= RT_KERNEL_SIZE) rt_fatal("mem_kernel_free(%p): not in the kernel region", p);
    int k = kclass(size ? size : 1);
    plat_mutex_lock(&klock);
    KFree *f = p;
    f->next = kfree_list[k];
    kfree_list[k] = f;
    plat_mutex_unlock(&klock);
}
