// nvdrv with no GPU behind it: device files, nvmap handles, GPU virtual address allocation and a channel whose
// submissions complete at once (syncpoints advance as they are submitted). Enough for the SDK's graphics bring-up to
// reach nvnBootstrapLoader; rendering itself is the NVN layer's job (boot.c hooks nvnBootstrapLoader).
// Ioctl layouts follow the public Linux nvgpu/nvmap/nvhost UAPI headers (as served by Horizon's nvdrv); the GPU
// characteristics are the Tegra X1 (GM20B) values those headers describe. Recorded command order:
// build/live-linux/ipc_ref/services.md (nvdrv).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipc.h"

enum { DEV_NONE, DEV_CTRL, DEV_CTRL_GPU, DEV_AS_GPU, DEV_NVMAP, DEV_GPU, DEV_OTHER };
#define MAX_FD 64
#define MAX_NVMAP 4096
#define NV_OK 0u
#define NV_BAD_PARAMETER 0x4u
#define NV_NOT_SUPPORTED 0x2u
#define NUM_SYNCPT 192

typedef struct { uint32_t size, align, heap, kind, flags; uint64_t addr; int used; } NvMap;

static PlatMutex g_nv_lock;
static int g_nv_ready;
static int g_fd_dev[MAX_FD];
static char g_fd_name[MAX_FD][32];
static NvMap g_map[MAX_NVMAP];
static uint32_t g_next_map = 1;
static uint32_t g_syncpt[NUM_SYNCPT], g_next_syncpt = 20;
static uint64_t g_va_small = 0x4000000ull, g_va_big = 0x400000000ull;   // GPU VA bump allocators (no reuse)
static uint32_t g_nv_events[MAX_FD][8];

static void nv_init(void) {
    if (!g_nv_ready) {
        plat_mutex_init(&g_nv_lock);
        g_nv_ready = 1;
    }
}

static int dev_of(const char *p) {
    if (!strcmp(p, "/dev/nvhost-ctrl")) return DEV_CTRL;
    if (!strcmp(p, "/dev/nvhost-ctrl-gpu")) return DEV_CTRL_GPU;
    if (!strcmp(p, "/dev/nvhost-as-gpu")) return DEV_AS_GPU;
    if (!strcmp(p, "/dev/nvmap")) return DEV_NVMAP;
    if (!strcmp(p, "/dev/nvhost-gpu")) return DEV_GPU;
    return DEV_OTHER;
}

static uint64_t va_alloc(uint64_t size, uint64_t page) {
    if (page < 0x1000) page = 0x1000;
    uint64_t *bump = page >= 0x10000 ? &g_va_big : &g_va_small;
    uint64_t a = (*bump + page - 1) & ~(page - 1);
    *bump = a + ((size + page - 1) & ~(page - 1));
    return a;
}

static NvMap *map_get(uint32_t h) { return h && h < MAX_NVMAP && g_map[h].used ? &g_map[h] : NULL; }

// ---- per-device ioctls; p is the argument block (in and out), inline the extra in/out buffer (Ioctl2/3)
static uint32_t ioctl_nvmap(uint32_t nr, uint8_t *p) {
    uint32_t *w = (uint32_t *)p;
    switch (nr) {
    case 0x01: {   // Create {u32 size; u32 handle}
        uint32_t h = g_next_map++;
        if (h >= MAX_NVMAP) rt_fatal("nvdrv: more than %d nvmap handles", MAX_NVMAP);
        g_map[h] = (NvMap){w[0], 0x1000, 0, 0, 0, 0, 1};
        w[1] = h;
        return NV_OK;
    }
    case 0x03: w[1] = w[0]; return map_get(w[0]) ? NV_OK : NV_BAD_PARAMETER;   // FromId {u32 id; u32 handle}
    case 0x04: {   // Alloc {u32 handle, heap_mask, flags, align; u8 kind; pad[7]; u64 address}
        NvMap *m = map_get(w[0]);
        if (!m) return NV_BAD_PARAMETER;
        m->heap = w[1], m->flags = w[2], m->align = w[3] ? w[3] : 0x1000, m->kind = p[16];
        memcpy(&m->addr, p + 24, 8);
        return NV_OK;
    }
    case 0x05: {   // Free {u32 handle; u32 pad; u64 address; u32 size; u32 flags}
        NvMap *m = map_get(w[0]);
        if (!m) return NV_BAD_PARAMETER;
        memcpy(p + 8, &m->addr, 8);
        w[4] = m->size;
        w[5] = 0;
        m->used = 0;
        return NV_OK;
    }
    case 0x09: {   // Param {u32 handle, param, result}: 1 size, 2 alignment, 3 base, 4 heap, 5 kind, 6 compressed
        NvMap *m = map_get(w[0]);
        if (!m) return NV_BAD_PARAMETER;
        switch (w[1]) {
        case 1: w[2] = m->size; break;
        case 2: w[2] = m->align; break;
        case 3: w[2] = (uint32_t)m->addr; break;
        case 4: w[2] = m->heap ? m->heap : 0x40000000; break;
        case 5: w[2] = m->kind; break;
        default: w[2] = 0;
        }
        return NV_OK;
    }
    case 0x0e: w[0] = w[1]; return map_get(w[1]) ? NV_OK : NV_BAD_PARAMETER;   // GetId {u32 id; u32 handle}
    }
    return ~0u;
}

static uint32_t ioctl_as(uint32_t nr, uint8_t *p) {
    uint32_t *w = (uint32_t *)p;
    switch (nr) {
    case 0x01: case 0x03: case 0x05: case 0x09: case 0x14: return NV_OK;   // BindChannel, FreeSpace, Unmap, Init, Remap
    case 0x02: {   // AllocSpace {u32 pages, page_size, flags, pad; u64 offset}
        uint64_t off;
        memcpy(&off, p + 16, 8);
        if (!(w[2] & 1)) off = va_alloc((uint64_t)w[0] * w[1], w[1]);
        memcpy(p + 16, &off, 8);
        return NV_OK;
    }
    case 0x06: {   // MapBufferEx {u32 flags; s32 kind; u32 handle; u32 page_size; s64 buffer_offset; u64 size; s64 offset}
        uint64_t size, off;
        memcpy(&size, p + 24, 8);
        memcpy(&off, p + 32, 8);
        NvMap *m = map_get(w[2]);
        if (!size && m) size = m->size;
        if (!(w[0] & 0x101)) off = va_alloc(size, w[3] ? w[3] : 0x10000);
        memcpy(p + 32, &off, 8);
        return NV_OK;
    }
    case 0x08: {   // GetVaRegions {u64 buf; u32 buf_size; u32 pad; {u64 offset; u32 page_size; u32 pad; u64 pages}[2]}
        uint32_t sz = 0x30;
        memcpy(p + 8, &sz, 4);
        uint64_t r0[3] = {0x4000000ull, 0x1000, 0x3fbfffull}, r1[3] = {0x400000000ull, 0x10000, 0x1bffffull};
        memcpy(p + 16, r0, 24);
        memcpy(p + 40, r1, 24);
        return NV_OK;
    }
    }
    return ~0u;
}

static void gpu_characteristics(uint8_t *c) {   // struct nvgpu_gpu_characteristics, 0xa0 bytes
    memset(c, 0, 0xa0);
    uint32_t *w = (uint32_t *)c;
    w[0] = 0x120, w[1] = 0xb, w[2] = 0xa1, w[3] = 1;   // arch, impl, rev, num_gpc
    uint64_t l2 = 0x40000, vram = 0;
    memcpy(c + 16, &l2, 8);
    memcpy(c + 24, &vram, 8);
    w[8] = 2, w[9] = 0x20, w[10] = 0x20000, w[11] = 0x20000;   // tpc per gpc, bus type, big page, compression page
    w[12] = 0x1b, w[13] = 0x30000, w[14] = 1;                  // pde coverage bits, big page sizes, gpc mask
    w[15] = 0x503, w[16] = 0x503, w[17] = 0x80;                 // sm version, spa version, warp count
    w[18] = 0x28;                                              // gpu va bit count
    uint64_t flags = 0x55;
    memcpy(c + 0x50, &flags, 8);
    w[22] = 0x902d, w[23] = 0xb197, w[24] = 0xb1c0, w[25] = 0xb06f, w[26] = 0xa140, w[27] = 0xb0b5;   // classes
    w[28] = 1, w[29] = 0, w[30] = 2, w[31] = 1, w[32] = 0, w[33] = 1;   // fbps, fbp mask, ltc/fbp, lts/ltc, tex, gpcs
    w[34] = 0x21d70, w[35] = 0;                                         // rop l2 masks
    memcpy(c + 0x90, "gm20b", 6);
}

static uint32_t ioctl_ctrl_gpu(uint32_t nr, uint8_t *p, uint8_t *out2, uint64_t out2_size) {
    uint32_t *w = (uint32_t *)p;
    switch (nr) {
    case 0x01: w[0] = 1; return NV_OK;   // ZcullGetCtxSize
    case 0x02: {                         // ZcullGetInfo
        uint32_t z[10] = {0x20, 0x20, 0x400, 0x800, 0x20, 0x20, 0xc0, 0x20, 0x40, 0x10};
        memcpy(p, z, sizeof z);
        return NV_OK;
    }
    case 0x03: case 0x04: return NV_OK;  // ZbcSetTable, ZbcQueryTable
    case 0x05: {                         // GetCharacteristics {u64 buf_size; u64 buf_addr; characteristics}
        uint64_t sz = 0xa0;
        memcpy(p, &sz, 8);
        gpu_characteristics(p + 16);
        if (out2 && out2_size >= 0xa0) gpu_characteristics(out2);
        return NV_OK;
    }
    case 0x06: {                         // GetTpcMasks {u32 mask_buf_size; pad[3]; u64 mask_buf_addr; u64 tpc_mask}
        uint64_t m = 3;
        memcpy(p + 16, &m, 8);
        if (out2 && out2_size >= 4) memcpy(out2, &m, 4);
        return NV_OK;
    }
    case 0x13: w[0] = 0; w[1] = 0; return NV_OK;   // FlushL2 / unknown 8-byte query
    case 0x14: w[0] = 7, w[1] = 1; return NV_OK;   // GetActiveSlotMask {slot, mask}
    case 0x1c: {                                   // GetGpuTime {u64 ns}
        uint64_t t = plat_now_ns();
        memcpy(p, &t, 8);
        return NV_OK;
    }
    }
    return ~0u;
}

static uint32_t ioctl_gpu(uint32_t nr, uint8_t *p) {
    uint32_t *w = (uint32_t *)p;
    switch (nr) {
    case 0x01: case 0x03: case 0x09: case 0x0b: case 0x0c: case 0x0d: case 0x12: case 0x14: case 0x1d: return NV_OK;
    case 0x1a: {   // AllocGpfifoEx2 {u32 entries, flags, unk[4]; fence {u32 id, value}}
        uint32_t id = g_next_syncpt++;
        w[6] = id, w[7] = g_syncpt[id];
        return NV_OK;
    }
    case 0x08: case 0x1b: {   // SubmitGpfifo {u64 gpfifo; u32 entries; u32 flags; fence {id, value}}: done at once
        uint32_t id = 20, flags = w[3];
        uint32_t v = __atomic_add_fetch(&g_syncpt[id], (flags & 2) ? 2 : 1, __ATOMIC_ACQ_REL);   // 2: wait + incr
        w[4] = id, w[5] = v;
        return NV_OK;
    }
    }
    return ~0u;
}

static uint32_t ioctl_ctrl(uint32_t nr, uint8_t *p) {
    uint32_t *w = (uint32_t *)p;
    switch (nr) {
    case 0x14: w[1] = w[0] < NUM_SYNCPT ? g_syncpt[w[0]] : 0; return NV_OK;     // SyncptRead {id, value}
    case 0x15: if (w[0] < NUM_SYNCPT) g_syncpt[w[0]]++; return NV_OK;           // SyncptIncr
    case 0x16: case 0x19: return NV_OK;                                         // SyncptWait(Ex): done
    case 0x1a: w[1] = w[0] < NUM_SYNCPT ? g_syncpt[w[0]] : 0; return NV_OK;     // SyncptReadMax
    case 0x1b: return 0x30006;                                                  // GetConfig: not found
    case 0x1c: case 0x1f: case 0x20: case 0x21: return NV_OK;                   // Event signal/register/...
    case 0x1d: case 0x1e: w[3] = w[1]; return NV_OK;                            // EventWait(Async): reached
    }
    return ~0u;
}

// Not-modelled ioctls (the video decoder's nvhost-nvdec and nvhost-vic during movies: ~40 a second): the first
// NV_QUIET_FIRST of each device and code are logged, the rest counted and summed up in one line at most every 10 s.
#define NV_QUIET_KEYS 64
#define NV_QUIET_FIRST 3
static struct { char dev[32]; uint32_t code; uint64_t total, unlogged; } g_quiet[NV_QUIET_KEYS];
static int g_nquiet;
static uint64_t g_quiet_ns;

static void log_not_modeled(uint32_t fd, uint32_t code, uint32_t nr, uint32_t size) {
    plat_mutex_lock(&g_nv_lock);
    int k = 0;
    while (k < g_nquiet && (g_quiet[k].code != code || strcmp(g_quiet[k].dev, g_fd_name[fd]))) k++;
    if (k == g_nquiet && g_nquiet < NV_QUIET_KEYS) {
        snprintf(g_quiet[k].dev, sizeof g_quiet[k].dev, "%s", g_fd_name[fd]);
        g_quiet[k].code = code;
        g_nquiet++;
    }
    int log = k == NV_QUIET_KEYS || (rt_trace & RT_TRACE_IPC) || ++g_quiet[k].total <= NV_QUIET_FIRST;
    if (log)
        rt_log("nvdrv: %s ioctl %#x (nr %#x, %u bytes) not modeled: accepted with its input as output%s",
               g_fd_name[fd], code, nr, size,
               k < NV_QUIET_KEYS && g_quiet[k].total == NV_QUIET_FIRST ? " (more of these are counted, not logged)" : "");
    else g_quiet[k].unlogged++;
    uint64_t now = plat_now_ns();
    if (!g_quiet_ns) g_quiet_ns = now;
    if (now - g_quiet_ns >= 10000000000ull) {
        char line[2048];
        int len = 0, any = 0;
        for (int i = 0; i < g_nquiet; i++) {
            if (!g_quiet[i].unlogged) continue;
            if (len < (int)sizeof line - 80)
                len += snprintf(line + len, sizeof line - (size_t)len, "%s %s %#x x%llu", any ? "," : "", g_quiet[i].dev,
                                g_quiet[i].code, (unsigned long long)g_quiet[i].unlogged);
            g_quiet[i].unlogged = 0;
            any = 1;
        }
        if (any) rt_log("nvdrv: not-modelled ioctls in the last %.0f s, not logged one by one:%s", (now - g_quiet_ns) / 1e9, line);
        g_quiet_ns = now;
    }
    plat_mutex_unlock(&g_nv_lock);
}

static uint32_t nv_ioctl(uint32_t fd, uint32_t code, const IpcRequest *rq, int variant) {
    uint32_t dir = code >> 30, size = (code >> 16) & 0x3fff, nr = code & 0xff;
    IpcBuffer in = ipc_in_buf(rq, 0), out = ipc_out_buf(rq, 0);
    IpcBuffer out2 = variant == 3 ? ipc_out_buf(rq, 1) : (IpcBuffer){0, 0, 0};
    uint8_t p[0x400] = {0};
    if (size > sizeof p) rt_fatal("nvdrv: ioctl %#x argument of %u bytes", code, size);
    if ((dir & 1) && in.size) memcpy(p, ipc_guest(in.addr, in.size < size ? in.size : size), in.size < size ? in.size : size);
    uint8_t *o2 = out2.size ? ipc_guest(out2.addr, out2.size) : NULL;
    if (fd >= MAX_FD || !g_fd_dev[fd]) return NV_BAD_PARAMETER;
    uint32_t r;
    plat_mutex_lock(&g_nv_lock);
    switch (g_fd_dev[fd]) {
    case DEV_NVMAP: r = ioctl_nvmap(nr, p); break;
    case DEV_AS_GPU: r = ioctl_as(nr, p); break;
    case DEV_CTRL_GPU: r = ioctl_ctrl_gpu(nr, p, o2, out2.size); break;
    case DEV_GPU: r = ioctl_gpu(nr, p); break;
    case DEV_CTRL: r = ioctl_ctrl(nr, p); break;
    default: r = ~0u;
    }
    plat_mutex_unlock(&g_nv_lock);
    if (r == ~0u) {
        log_not_modeled(fd, code, nr, size);
        r = NV_OK;
    }
    if ((dir & 2) && out.size) memcpy(ipc_guest(out.addr, out.size < size ? out.size : size), p, out.size < size ? out.size : size);
    if (rt_trace & RT_TRACE_IPC) rt_log("nvdrv: %s ioctl %#x -> %#x", g_fd_name[fd], code, r);
    return r;
}

static void nvdrv_service(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    nv_init();
    switch (rq->cmd) {
    case 0: {   // Open(A path) -> fd, error
        IpcBuffer b = ipc_in_buf(rq, 0);
        char path[32] = {0};
        memcpy(path, ipc_guest(b.addr, b.size), b.size < 31 ? b.size : 31);
        plat_mutex_lock(&g_nv_lock);
        uint32_t fd = 3;
        while (fd < MAX_FD && g_fd_dev[fd]) fd++;
        if (fd == MAX_FD) rt_fatal("nvdrv: out of fds");
        g_fd_dev[fd] = dev_of(path);
        snprintf(g_fd_name[fd], sizeof g_fd_name[fd], "%s", path);
        plat_mutex_unlock(&g_nv_lock);
        rt_log("nvdrv: open %s -> fd %u%s", path, fd, g_fd_dev[fd] == DEV_OTHER ? " (not modeled)" : "");
        uint32_t out[2] = {fd, 0};
        ipc_out(rs, out, 8);
        return;
    }
    case 1: case 11: case 12:   // Ioctl, Ioctl2 (extra input), Ioctl3 (extra output)
        ipc_out_u32(rs, nv_ioctl(ipc_u32(rq, 0), ipc_u32(rq, 4), rq, rq->cmd == 12 ? 3 : rq->cmd == 11 ? 2 : 1));
        return;
    case 2: {   // Close(fd)
        uint32_t fd = ipc_u32(rq, 0);
        if (fd < MAX_FD) g_fd_dev[fd] = DEV_NONE;
        ipc_out_u32(rs, 0);
        return;
    }
    case 3: case 8: case 13: ipc_out_u32(rs, 0); return;   // Initialize, SetAruid, SetGraphicsFirmwareMemoryMarginEnabled
    case 4: {   // QueryEvent(fd, event id) -> error, copy event (signaled: the GPU is always done)
        uint32_t fd = ipc_u32(rq, 0) % MAX_FD, id = ipc_u32(rq, 4) & 7;
        if (!g_nv_events[fd][id]) {
            g_nv_events[fd][id] = kern_event_new();
            kern_event_signal(g_nv_events[fd][id]);
        }
        ipc_out_u32(rs, 0);
        ipc_out_copy(rs, kern_event_readable(g_nv_events[fd][id]));
        return;
    }
    default: ipc_unimplemented(o, rq, rs);
    }
}

IpcObject *nvdrv_open(void) { return ipc_object_new("nvdrv", nvdrv_service, NULL, NULL); }
