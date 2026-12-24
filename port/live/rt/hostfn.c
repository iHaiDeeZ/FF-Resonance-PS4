// Adapted from TotK Recomp runtime/hostfn.c (MIT; itself from LAS Recomp runtime/hle.h and dispatch.c, MIT): host
// functions at synthetic guest addresses and the host -> guest call (rt_call). The by-name override tables are gone:
// this runtime meets the SDK at SVCs and IPC, and hooks single functions by address (boot.c).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"

#define MAX_HOSTFN 1024

typedef struct { const char *name; GuestFn fn; } Slot;
static Slot slots[MAX_HOSTFN];
static int nslots, sealed;

static uint64_t slot_addr(int i) { return RT_HOSTFN_BASE + 16ull * (uint64_t)i; }

uint64_t hostfn_register(const char *name, GuestFn fn) {
    if (sealed) rt_fatal("hostfn_register(%s) after hostfn_seal", name);
    for (int i = 0; i < nslots; i++)
        if (slots[i].fn == fn && !strcmp(slots[i].name, name)) return slot_addr(i);
    if (nslots == MAX_HOSTFN) rt_fatal("hostfn_register: more than %d host functions", MAX_HOSTFN);
    uint64_t a = slot_addr(nslots);
    slots[nslots++] = (Slot){name, fn};
    rt_register_host(a, fn);
    return a;
}

const char *hostfn_name(uint64_t addr) {
    if (addr == RT_RET_HOST) return "<return to host>";
    uint64_t i = (addr - RT_HOSTFN_BASE) >> 4;
    if ((addr & 15) || i >= (uint64_t)nslots) return NULL;
    return slots[i].name;
}

static void return_sentinel(Cpu *c) {
    rt_fatal("guest code jumped to the host return address %#llx (x0 %#llx)", (unsigned long long)RT_RET_HOST,
             (unsigned long long)c->x[0]);
}

int rt_linked_modules(RtModule *out, int max);

void hostfn_seal(void) {
    static RtModule mods[16];
    if (sealed) return;
    rt_register_host(RT_RET_HOST, return_sentinel);
    sealed = 1;
    rt_dispatch_init(mods, rt_linked_modules(mods, 16));
}

uint64_t rt_call(Cpu *c, uint64_t fn, int n, ...) {
    if (n < 0 || n > 8) rt_fatal("rt_call: %d arguments", n);
    if (!sealed) hostfn_seal();
    va_list ap;
    va_start(ap, n);
    for (int i = 0; i < n; i++) c->x[i] = va_arg(ap, uint64_t);
    va_end(ap);
    uint64_t lr = c->x[30], pc = c->pc;
    c->x[30] = RT_RET_HOST;
    c->pc = fn;
    rt_fpcr_sync(c);
    rt_dispatch(c);
    c->x[30] = lr;
    c->pc = pc;
    return c->x[0];
}
