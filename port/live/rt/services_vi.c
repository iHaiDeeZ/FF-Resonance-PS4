// vi:u / vi:s / vi:m: displays, layers and the relay binder (IHOSBinderDriver) with one Android BufferQueue per layer,
// the native window the game's NVN window renders into. A vsync thread (60 Hz) signals the display's vsync event,
// puts the newest queued frame of each layer on screen (host_present, services_host.h) and gives the frame it
// replaces back to the game, signalling the layer's buffer event: double buffering paced like the real compositor.
//
// Wire formats: Horizon's public vi command ids (switchbrew "Display services") and Android's IGraphicBufferProducer
// parcels (AOSP libgui IGraphicBufferProducer.cpp, BufferQueueProducer.cpp; Nintendo's transaction codes 1..17). The
// replies follow the recorded startup (build/resume-bulk/init_layout.h platform_ipc P166-P921 and the parcel bytes
// in gpu_effects; services.md "vi:m"): OpenDisplay("Default") -> 1, OpenLayer -> a 0x3c-byte native window parcel
// for binder 1 ("dispdrv"), Connect -> 1280x720, Query(FORMAT) -> 1, DequeueBuffer -> the least recently used free
// slot with an empty NvMultiFence, QueueBuffer -> the buffer size. port/live/rt/test_ipc_conformance.c replays them.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff_cfg.h"
#include "ipc.h"
#include "services_host.h"

#define VI_NOT_FOUND RT_RESULT(114, 7)
#define VI_INVALID RT_RESULT(114, 4)
// docked (GetOperationMode = console, as recorded) 1920x1080; render_mode=handheld 1280x720; times screen_percentage
static int display_wh(int i) {
    int wh[2];
    ff_display_size(&wh[0], &wh[1]);
    return wh[i];
}
#define DISPLAY_W display_wh(0)
#define DISPLAY_H display_wh(1)
#define QUEUE_W 1280      // the size a fresh BufferQueue reports until the game registers its buffers (recorded)
#define QUEUE_H 720
#define VSYNC_NS 16666667ull
#define MAX_SLOTS 64
#define MAX_LAYERS 16
#define GRAPHIC_BUFFER_BYTES 0x16c

// Android status_t values a producer reply ends with
enum { NO_ERROR = 0, BAD_VALUE = -22, NO_INIT = -19, WOULD_BLOCK = -11, INVALID_OPERATION = -38 };
// Nintendo's IGraphicBufferProducer transaction codes
enum { REQUEST_BUFFER = 1, SET_BUFFER_COUNT, DEQUEUE_BUFFER, DETACH_BUFFER, DETACH_NEXT_BUFFER, ATTACH_BUFFER,
       QUEUE_BUFFER, CANCEL_BUFFER, QUERY, CONNECT, DISCONNECT, SET_SIDEBAND_STREAM, ALLOCATE_BUFFERS,
       SET_PREALLOCATED_BUFFER, RESERVED15, GET_BUFFER_INFO16, GET_BUFFER_HISTORY };
enum { SLOT_FREE, SLOT_DEQUEUED, SLOT_QUEUED, SLOT_ON_SCREEN };

typedef struct {
    uint32_t id, value;
} NvFence;
typedef struct {
    uint32_t count;
    NvFence f[4];
} NvMultiFence;

typedef struct {
    int state, has_buffer;
    uint64_t freed_at;                      // LRU stamp: dequeue takes the free slot released longest ago
    uint8_t gb[GRAPHIC_BUFFER_BYTES];       // the GraphicBuffer of SetPreallocatedBuffer, flattened
    NvMultiFence fence;                     // of the last QueueBuffer
} Slot;

typedef struct BufferQueue {
    uint32_t binder_id;
    uint64_t layer_id;
    PlatMutex lock;
    PlatCond cond;
    Slot slot[MAX_SLOTS];
    int connected, api;
    uint32_t width, height;                 // default size: QUEUE_WxQUEUE_H, then the registered buffers' size
    int queue[MAX_SLOTS], nqueue;           // queued slots, oldest first
    int on_screen;                          // slot shown now, -1 for none
    uint64_t stamp, frames, presented, dropped;
    uint32_t ev_buffer;                     // writable: a buffer came back (GetNativeHandle)
    int32_t refs[2];
} BufferQueue;

static PlatMutex g_vi_lock;
static int g_vi_ready;
static BufferQueue *g_queue[MAX_LAYERS];
static int g_nqueue;
static uint64_t g_next_layer = 3;          // appletOE hands out managed layers 1 and 2 (services.c am_self)
static uint32_t g_ev_vsync;                // display 1
static PlatThread *g_vsync_thread;
static uint64_t g_vsyncs;

void vi_init(void) {   // services_init; also safe to call from any thread
    if (__atomic_load_n(&g_vi_ready, __ATOMIC_ACQUIRE)) return;
    static int spin;   // the first callers may race (several guest threads): one initialises the lock
    while (__atomic_exchange_n(&spin, 1, __ATOMIC_ACQUIRE)) plat_pause();
    if (!g_vi_ready) {
        plat_mutex_init(&g_vi_lock);
        __atomic_store_n(&g_vi_ready, 1, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&spin, 0, __ATOMIC_RELEASE);
}

static uint32_t vsync_event(void) {
    plat_mutex_lock(&g_vi_lock);
    if (!g_ev_vsync) g_ev_vsync = kern_event_new();
    uint32_t e = g_ev_vsync;
    plat_mutex_unlock(&g_vi_lock);
    return e;
}

// ---------------------------------------------------------------- the compositor: one tick per vsync
static void slot_release(BufferQueue *q, int s) {
    q->slot[s].state = SLOT_FREE;
    q->slot[s].freed_at = ++q->stamp;
}

// Under q->lock: the newest queued frame goes on screen; older queued ones and the frame it replaces come back.
static int compose(BufferQueue *q, HostFrame *out) {
    if (!q->nqueue) return 0;
    int s = q->queue[q->nqueue - 1];
    for (int i = 0; i < q->nqueue - 1; i++) {
        slot_release(q, q->queue[i]);
        q->dropped++;
    }
    q->nqueue = 0;
    if (q->on_screen >= 0 && q->on_screen != s && q->slot[q->on_screen].state == SLOT_ON_SCREEN)
        slot_release(q, q->on_screen);
    q->slot[s].state = SLOT_ON_SCREEN;
    q->on_screen = s;
    q->presented++;
    const Slot *sl = &q->slot[s];
    uint32_t w[16];
    memcpy(w, sl->gb, sizeof w);
    *out = (HostFrame){.slot = (uint32_t)s, .width = w[1], .height = w[2], .stride = w[3], .format = w[4],
                       .nvmap_handle = w[11], .fence_count = sl->fence.count > 4 ? 4 : sl->fence.count,
                       .frame = q->presented, .graphic_buffer = sl->gb};
    memcpy(out->fences, sl->fence.f, sizeof out->fences);
    return 1;
}

static void vsync_thread(void *arg) {
    (void)arg;
    plat_thread_name("vi vsync");
    uint64_t next = plat_now_ns() + VSYNC_NS;
    for (;;) {
        uint64_t now = plat_now_ns();
        if (next > now) plat_sleep_ns(next - now);
        else if (now - next > 100000000ull) next = now;   // stalled (debugger, suspend): resynchronise
        next += VSYNC_NS;
        __atomic_add_fetch(&g_vsyncs, 1, __ATOMIC_RELAXED);
        plat_mutex_lock(&g_vi_lock);
        int n = g_nqueue;
        BufferQueue *qs[MAX_LAYERS];
        memcpy(qs, g_queue, sizeof qs);
        uint32_t ev = g_ev_vsync;
        plat_mutex_unlock(&g_vi_lock);
        for (int i = 0; i < n; i++) {
            BufferQueue *q = qs[i];
            HostFrame f;
            uint8_t gb[GRAPHIC_BUFFER_BYTES];
            plat_mutex_lock(&q->lock);
            int shown = compose(q, &f);
            if (shown) {
                memcpy(gb, f.graphic_buffer, sizeof gb);
                f.graphic_buffer = gb;
                plat_cond_broadcast(&q->cond);
            }
            plat_mutex_unlock(&q->lock);
            if (shown) {
                kern_event_signal(q->ev_buffer);
                host_present(&f);
                if ((rt_trace & RT_TRACE_IPC) || f.frame <= 3 || f.frame % 600 == 0)
                    rt_log("vi: layer %llu frame %llu on screen: slot %u %ux%u nvmap %#x",
                           (unsigned long long)q->layer_id, (unsigned long long)f.frame, f.slot, f.width, f.height,
                           f.nvmap_handle);
            }
        }
        if (ev) kern_event_signal(ev);
    }
}

static void vsync_start(void) {
    plat_mutex_lock(&g_vi_lock);
    if (!g_vsync_thread) {
        g_vsync_thread = plat_thread_start(vsync_thread, NULL, "vi vsync", 256 << 10);
        if (!g_vsync_thread) rt_fatal("vi: cannot start the vsync thread");
    }
    plat_mutex_unlock(&g_vi_lock);
}

uint64_t vi_vsync_count(void) { return __atomic_load_n(&g_vsyncs, __ATOMIC_RELAXED); }

// ---------------------------------------------------------------- layers and their queues
static BufferQueue *queue_for_layer(uint64_t layer, int create) {
    vi_init();
    plat_mutex_lock(&g_vi_lock);
    BufferQueue *q = NULL;
    for (int i = 0; i < g_nqueue; i++)
        if (g_queue[i]->layer_id == layer) q = g_queue[i];
    if (!q && create) {
        if (g_nqueue == MAX_LAYERS) rt_fatal("vi: more than %d layers", MAX_LAYERS);
        q = calloc(1, sizeof *q);
        if (!q) rt_fatal("vi: queue allocation");
        q->binder_id = (uint32_t)g_nqueue + 1;   // the recorded first (and only) native window is binder 1
        q->layer_id = layer;
        q->width = QUEUE_W;
        q->height = QUEUE_H;
        q->on_screen = -1;
        plat_mutex_init(&q->lock);
        plat_cond_init(&q->cond);
        q->ev_buffer = kern_event_new();
        g_queue[g_nqueue++] = q;
        rt_log("vi: layer %llu -> binder %u", (unsigned long long)layer, q->binder_id);
    }
    plat_mutex_unlock(&g_vi_lock);
    if (q && create) vsync_start();
    return q;
}

static BufferQueue *queue_for_binder(int32_t id) {
    vi_init();
    plat_mutex_lock(&g_vi_lock);
    BufferQueue *q = NULL;
    for (int i = 0; i < g_nqueue; i++)
        if ((int32_t)g_queue[i]->binder_id == id) q = g_queue[i];
    plat_mutex_unlock(&g_vi_lock);
    return q;
}

static uint64_t new_layer_id(void) {
    vi_init();
    plat_mutex_lock(&g_vi_lock);
    uint64_t id = g_next_layer++;
    plat_mutex_unlock(&g_vi_lock);
    return id;
}

// The native window parcel OpenLayer / CreateStrayLayer write (recorded bytes, P176): a flattened binder for the
// layer's producer, served by "dispdrv".
static uint64_t write_native_window(const IpcRequest *rq, uint32_t binder) {
    uint32_t p[15] = {0x28, 0x10, 4, 0x38,                       // data 0x28 at 0x10, one object offset at 0x38
                      2, 0, binder, 0, 0, 0, 0, 0, 0, 0, 0};     // type 2, binder id, "dispdrv", object offset 0
    memcpy(&p[10], "dispdrv", 8);
    IpcBuffer b = ipc_out_buf(rq, 0);
    if (b.size < sizeof p) rt_fatal("vi: native window buffer of %#llx bytes", (unsigned long long)b.size);
    memset(ipc_guest(b.addr, b.size), 0, b.size);
    memcpy(ipc_guest(b.addr, sizeof p), p, sizeof p);
    return sizeof p;
}

// ---------------------------------------------------------------- parcels
typedef struct {
    const uint8_t *p;
    uint32_t n, at;
    int bad;
} PIn;
typedef struct {
    uint8_t d[0x800];
    uint32_t n;
} POut;

static uint32_t pin_u32(PIn *r) {
    uint32_t v = 0;
    if (r->at + 4 > r->n) r->bad = 1;
    else memcpy(&v, r->p + r->at, 4);
    r->at += 4;
    return v;
}
static const uint8_t *pin_bytes(PIn *r, uint32_t n) {
    if (r->at + n > r->n) {
        r->bad = 1;
        r->at = r->n;
        return NULL;
    }
    const uint8_t *p = r->p + r->at;
    r->at += (n + 3) & ~3u;
    return p;
}
static void pout(POut *o, const void *p, uint32_t n) {
    if (o->n + n > sizeof o->d) rt_fatal("vi: parcel reply over %u bytes", (unsigned)sizeof o->d);
    memcpy(o->d + o->n, p, n);
    o->n += (n + 3) & ~3u;
}
static void pout_u32(POut *o, uint32_t v) { pout(o, &v, 4); }
static void pout_fence(POut *o, const NvMultiFence *f) {   // flattened: present, size 0x24, no fds, the fence
    pout_u32(o, 1);
    pout_u32(o, sizeof *f);
    pout_u32(o, 0);
    pout(o, f, sizeof *f);
}
static void pout_size(POut *o, const BufferQueue *q) {   // QueueBufferOutput: width, height, transform hint, pending
    uint32_t v[4] = {q->width, q->height, 0, 0};
    pout(o, v, sizeof v);
}

static const NvMultiFence NO_FENCE = {0, {{0xffffffff, 0}, {0xffffffff, 0}, {0xffffffff, 0}, {0xffffffff, 0}}};

static const char *code_name(uint32_t c) {
    static const char *n[] = {"?", "RequestBuffer", "SetBufferCount", "DequeueBuffer", "DetachBuffer",
                              "DetachNextBuffer", "AttachBuffer", "QueueBuffer", "CancelBuffer", "Query", "Connect",
                              "Disconnect", "SetSidebandStream", "AllocateBuffers", "SetPreallocatedBuffer",
                              "Reserved15", "GetBufferInfo", "GetBufferHistory"};
    return c < sizeof n / sizeof *n ? n[c] : "?";
}

static int slot_ok(int32_t s) { return s >= 0 && s < MAX_SLOTS; }

// Picks the free slot holding a buffer that was released longest ago (never used counts as oldest), -1 if none.
static int pick_free(BufferQueue *q) {
    int best = -1;
    for (int i = 0; i < MAX_SLOTS; i++) {
        Slot *s = &q->slot[i];
        if (s->state != SLOT_FREE || !s->has_buffer) continue;
        if (best < 0 || s->freed_at < q->slot[best].freed_at) best = i;
    }
    return best;
}

static void transact(BufferQueue *q, uint32_t code, PIn *in, POut *out) {
    int32_t status = NO_ERROR;
    // interface token: strict-mode policy, then String16 "android.gui.IGraphicBufferProducer"
    pin_u32(in);
    uint32_t len = pin_u32(in);
    pin_bytes(in, (len + 1) * 2);
    if (in->bad) rt_fatal("vi: binder %u %s: no interface token", q->binder_id, code_name(code));
    plat_mutex_lock(&q->lock);
    switch (code) {
    case REQUEST_BUFFER: {
        int32_t s = (int32_t)pin_u32(in);
        if (!slot_ok(s) || !q->slot[s].has_buffer) {
            pout_u32(out, 0);
            status = BAD_VALUE;
            break;
        }
        pout_u32(out, 1);
        pout_u32(out, GRAPHIC_BUFFER_BYTES);
        pout_u32(out, 0);
        pout(out, q->slot[s].gb, GRAPHIC_BUFFER_BYTES);
        break;
    }
    case SET_BUFFER_COUNT: pin_u32(in); break;
    case DEQUEUE_BUFFER: {
        uint32_t async = pin_u32(in), w = pin_u32(in), h = pin_u32(in), fmt = pin_u32(in), usage = pin_u32(in);
        (void)fmt;
        (void)usage;
        if (!q->connected) {
            status = NO_INIT;
            break;
        }
        // `async` (the SDK sends 1) only widens the buffer count in Android; dequeue still waits for a free slot
        (void)async;
        int s;
        while ((s = pick_free(q)) < 0) {
            int any = 0;
            for (int i = 0; i < MAX_SLOTS; i++) any |= q->slot[i].has_buffer;
            if (!any || !q->connected) break;
            plat_cond_wait(&q->cond, &q->lock);   // the vsync thread gives one back
        }
        if (s < 0) {
            status = q->connected ? WOULD_BLOCK : NO_INIT;
            break;
        }
        q->slot[s].state = SLOT_DEQUEUED;
        if (w && h) {
            uint32_t bw, bh;
            memcpy(&bw, q->slot[s].gb + 4, 4);
            memcpy(&bh, q->slot[s].gb + 8, 4);
            if (bw != w || bh != h)
                rt_log("vi: DequeueBuffer %ux%u, slot %d holds %ux%u (kept)", w, h, s, bw, bh);
        }
        pout_u32(out, (uint32_t)s);
        pout_fence(out, &NO_FENCE);
        break;
    }
    case QUEUE_BUFFER: {
        int32_t s = (int32_t)pin_u32(in);
        uint32_t size_lo = pin_u32(in);
        pin_u32(in);
        const uint8_t *qbi = pin_bytes(in, size_lo);
        if (!slot_ok(s) || q->slot[s].state != SLOT_DEQUEUED || !qbi || size_lo < 84) {
            rt_log("vi: QueueBuffer of slot %d (state %d, input %u bytes) refused", s,
                   slot_ok(s) ? q->slot[s].state : -1, size_lo);
            status = BAD_VALUE;
            pout_size(out, q);
            break;
        }
        // QueueBufferInput: timestamp, auto-timestamp, crop, scaling mode, transform, sticky transform, swap
        // interval..., then the NvMultiFence at 0x30
        memcpy(&q->slot[s].fence, qbi + 0x30, sizeof q->slot[s].fence);
        q->slot[s].state = SLOT_QUEUED;
        q->queue[q->nqueue++] = s;
        q->frames++;
        pout_size(out, q);
        break;
    }
    case CANCEL_BUFFER: {
        int32_t s = (int32_t)pin_u32(in);
        if (slot_ok(s) && q->slot[s].state == SLOT_DEQUEUED) {
            slot_release(q, s);
            plat_cond_broadcast(&q->cond);
            plat_mutex_unlock(&q->lock);
            kern_event_signal(q->ev_buffer);
            plat_mutex_lock(&q->lock);
        } else status = BAD_VALUE;
        break;
    }
    case QUERY: {
        uint32_t what = pin_u32(in), v = 0;
        switch (what) {
        case 0: case 6: v = q->width; break;    // NATIVE_WINDOW_WIDTH, DEFAULT_WIDTH
        case 1: case 7: v = q->height; break;   // HEIGHT, DEFAULT_HEIGHT
        case 2: v = 1; break;                   // FORMAT: RGBA_8888 (recorded)
        case 3: v = 1; break;                   // MIN_UNDEQUEUED_BUFFERS
        case 4: v = 1; break;                   // QUEUES_TO_WINDOW_COMPOSER
        case 5: v = 0; break;                   // CONCRETE_TYPE
        case 8: case 9: case 10: case 11: v = 0; break;   // TRANSFORM_HINT, CONSUMER_RUNNING_BEHIND, USAGE, STICKY
        default: status = BAD_VALUE;
        }
        pout_u32(out, v);
        break;
    }
    case CONNECT: {
        // IProducerListener (a flattened binder, or 0), api, producerControlledByApp
        uint32_t words[16], n = 0;
        while (in->at + 4 <= in->n && n < 16) words[n++] = pin_u32(in);
        int api = n >= 2 ? (int)words[n - 2] : 0;
        if (q->connected) {
            status = BAD_VALUE;
        } else {
            q->connected = 1;
            q->api = api;
        }
        pout_size(out, q);
        break;
    }
    case DISCONNECT: {
        pin_u32(in);
        if (!q->connected) {
            status = BAD_VALUE;
            break;
        }
        q->connected = 0;
        q->api = 0;
        for (int i = 0; i < q->nqueue; i++) slot_release(q, q->queue[i]);
        q->nqueue = 0;
        for (int i = 0; i < MAX_SLOTS; i++)
            if (q->slot[i].state == SLOT_DEQUEUED) slot_release(q, i);
        plat_cond_broadcast(&q->cond);
        break;
    }
    case SET_PREALLOCATED_BUFFER: {
        int32_t s = (int32_t)pin_u32(in);
        uint32_t present = pin_u32(in);
        if (!slot_ok(s)) {
            status = BAD_VALUE;
            break;
        }
        Slot *sl = &q->slot[s];
        if (!present) {   // the slot's buffer goes away (before Disconnect, recorded P636/P637)
            if (q->on_screen == s) q->on_screen = -1;
            for (int i = 0; i < q->nqueue; i++)
                if (q->queue[i] == s) {
                    memmove(&q->queue[i], &q->queue[i + 1], (size_t)(q->nqueue - i - 1) * sizeof *q->queue);
                    q->nqueue--;
                    break;
                }
            memset(sl, 0, sizeof *sl);
            int any = 0;
            for (int i = 0; i < MAX_SLOTS; i++) any |= q->slot[i].has_buffer;
            if (!any) q->stamp = 0;   // a new set of buffers starts with slot 0 again
            break;
        }
        uint32_t size = pin_u32(in);
        pin_u32(in);   // fd count
        const uint8_t *gb = pin_bytes(in, size);
        if (!gb || size != GRAPHIC_BUFFER_BYTES) {
            rt_log("vi: SetPreallocatedBuffer(%d) with a %u-byte buffer", s, size);
            status = BAD_VALUE;
            break;
        }
        memset(sl, 0, sizeof *sl);
        memcpy(sl->gb, gb, GRAPHIC_BUFFER_BYTES);
        sl->has_buffer = 1;
        sl->state = SLOT_FREE;
        uint32_t w, h, handle;
        memcpy(&w, gb + 4, 4);
        memcpy(&h, gb + 8, 4);
        memcpy(&handle, gb + 44, 4);
        q->width = w;
        q->height = h;
        rt_log("vi: binder %u slot %d: %ux%u buffer, nvmap %#x", q->binder_id, s, w, h, handle);
        plat_cond_broadcast(&q->cond);
        plat_mutex_unlock(&q->lock);
        kern_event_signal(q->ev_buffer);
        plat_mutex_lock(&q->lock);
        break;
    }
    case GET_BUFFER_HISTORY: {   // (count) -> no history kept: 16 zero bytes, as recorded (P207)
        pin_u32(in);
        uint32_t z[3] = {0, 0, 0};
        pout(out, z, sizeof z);
        break;
    }
    case SET_SIDEBAND_STREAM: case ALLOCATE_BUFFERS: break;
    default:
        plat_mutex_unlock(&q->lock);
        ipc_backtrace();
        rt_fatal("vi: binder %u transaction %u (%s) is not implemented", q->binder_id, code, code_name(code));
    }
    plat_mutex_unlock(&q->lock);
    pout_u32(out, (uint32_t)status);
    if ((rt_trace & RT_TRACE_IPC) || status)
        rt_log("vi: binder %u %s -> status %d (%u reply bytes)", q->binder_id, code_name(code), status, out->n);
}

// ---------------------------------------------------------------- IHOSBinderDriver
static void vi_binder(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: case 3: {   // TransactParcel(id, code, flags; A/X parcel in, B/C parcel out)
        int32_t id = (int32_t)ipc_u32(rq, 0);
        uint32_t code = ipc_u32(rq, 4);
        BufferQueue *q = queue_for_binder(id);
        if (!q) {
            rt_log("vi: TransactParcel on unknown binder %d", id);
            rs->result = VI_NOT_FOUND;
            return;
        }
        IpcBuffer bi = ipc_in_buf(rq, 0), bo = ipc_out_buf(rq, 0);
        if (bi.size < 16 || !bo.size) rt_fatal("vi: TransactParcel buffers in %#llx out %#llx",
                                               (unsigned long long)bi.size, (unsigned long long)bo.size);
        const uint8_t *p = ipc_guest(bi.addr, bi.size);
        uint32_t h[4];
        memcpy(h, p, 16);
        if (h[1] > bi.size || h[0] > bi.size - h[1]) rt_fatal("vi: parcel data %#x+%#x beyond %#llx", h[1], h[0],
                                                              (unsigned long long)bi.size);
        PIn in = {p + h[1], h[0], 0, 0};
        POut out;   // 2 KiB on the calling thread's host stack
        out.n = 0;
        transact(q, code, &in, &out);
        uint32_t oh[4] = {out.n, 0x10, 0, 0x10 + out.n};
        if (16 + out.n > bo.size) rt_fatal("vi: parcel reply of %u bytes, buffer %#llx", 16 + out.n,
                                           (unsigned long long)bo.size);
        uint8_t *d = ipc_guest(bo.addr, 16 + out.n);
        memcpy(d, oh, 16);
        memcpy(d + 16, out.d, out.n);
        return;
    }
    case 1: {   // AdjustRefcount(id, delta, type 0 weak / 1 strong)
        int32_t id = (int32_t)ipc_u32(rq, 0), delta = (int32_t)ipc_u32(rq, 4), type = (int32_t)ipc_u32(rq, 8);
        BufferQueue *q = queue_for_binder(id);
        if (!q) {
            rs->result = VI_NOT_FOUND;
            return;
        }
        __atomic_add_fetch(&q->refs[type & 1], delta, __ATOMIC_RELAXED);
        return;
    }
    case 2: {   // GetNativeHandle(id, type 0xf): the event a released buffer signals
        BufferQueue *q = queue_for_binder((int32_t)ipc_u32(rq, 0));
        if (!q) {
            rs->result = VI_NOT_FOUND;
            return;
        }
        ipc_out_copy(rs, kern_event_readable(q->ev_buffer));
        return;
    }
    default: ipc_unimplemented(o, rq, rs);
    }
}

// ---------------------------------------------------------------- display services
static uint64_t display_id(const char *name) {
    static const char *names[] = {"Default", "External", "Edid", "Internal", "Null"};
    for (unsigned i = 0; i < sizeof names / sizeof *names; i++)
        if (!strncmp(name, names[i], 0x40)) return i + 1;
    return 0;
}

static void vi_system(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 1200: ipc_out_u64(rs, 0); return;     // GetZOrderCountMin
    case 1202: ipc_out_u64(rs, 255); return;   // GetZOrderCountMax
    case 1203: {                               // GetDisplayLogicalResolution(display) -> s32 w, h
        int32_t wh[2] = {DISPLAY_W, DISPLAY_H};
        ipc_out(rs, wh, 8);
        return;
    }
    case 2204: ipc_out_u64(rs, 0); return;     // GetLayerZ
    case 2312: {                               // CreateStrayLayer(flags, display) -> layer, native window size
        uint64_t layer = new_layer_id();
        uint64_t r[2] = {layer, write_native_window(rq, queue_for_layer(layer, 1)->binder_id)};
        ipc_out(rs, r, 16);
        return;
    }
    case 3200: {                               // GetDisplayMode -> width, height, refresh rate, unknown
        struct { uint32_t w, h; float hz; uint32_t unk; } m = {DISPLAY_W, DISPLAY_H, 60.0f, 0};
        IPC_OUT(rs, m);
        return;
    }
    case 3202: case 3204: case 3206: case 3208: ipc_out_u64(rs, 0); return;   // underscan, content, RGB range, CMU
    case 3210: case 3214: case 3216: { float v = 1.0f; IPC_OUT(rs, v); return; }   // contrast, gamma, luma
    }
    // SetDisplayMagnification, SetLayerPosition/Size/Z/Visibility/Alpha, SetDisplayMode, SetDisplay* settings
    static const uint32_t ok[] = {1204, 2201, 2203, 2205, 2207, 2209, 3201, 3203, 3205, 3207, 3209, 3211, 3215, 3217};
    for (unsigned i = 0; i < sizeof ok / sizeof *ok; i++)
        if (ok[i] == rq->cmd) return;
    ipc_unimplemented(o, rq, rs);
}

static void vi_manager(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 1102: {   // GetDisplayResolution
        uint64_t wh[2] = {DISPLAY_W, DISPLAY_H};
        ipc_out(rs, wh, 16);
        return;
    }
    case 2010: {   // CreateManagedLayer(flags, display, aruid) -> layer
        uint64_t layer = new_layer_id();
        queue_for_layer(layer, 1);
        ipc_out_u64(rs, layer);
        return;
    }
    case 2011: case 2013: case 6000: case 6001: case 6002: case 6003: case 6004: case 7000: case 8000: return;
    default: ipc_unimplemented(o, rq, rs);
    }
}

static void vi_display(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 100: case 103:   // GetRelayService, GetIndirectDisplayTransactionService
        ipc_out_object(rs, ipc_object_new("vi:m>IApplicationDisplayService>IHOSBinderDriver", vi_binder, NULL, NULL));
        return;
    case 101:
        ipc_out_object(rs, ipc_object_new("vi:m>IApplicationDisplayService>ISystemDisplayService", vi_system, NULL,
                                          NULL));
        return;
    case 102:
        ipc_out_object(rs, ipc_object_new("vi:m>IApplicationDisplayService>IManagerDisplayService", vi_manager, NULL,
                                          NULL));
        return;
    case 1000: {   // ListDisplays -> DisplayInfo[] (name, has limited layers, max layers, width, height)
        IpcBuffer b = ipc_out_buf(rq, 0);
        uint64_t n = 0;
        if (b.size >= 0x60) {
            uint8_t info[0x60] = {0};
            memcpy(info, "Default", 7);
            info[0x40] = 1;
            uint64_t v[3] = {1, DISPLAY_W, DISPLAY_H};
            memcpy(info + 0x48, v, 24);
            memcpy(ipc_guest(b.addr, 0x60), info, 0x60);
            n = 1;
        }
        ipc_out_u64(rs, n);
        return;
    }
    case 1010: {   // OpenDisplay(name[0x40]) -> display id ("Default" -> 1, recorded)
        char name[0x41] = {0};
        memcpy(name, ipc_arg(rq, 0, 0x40), 0x40);
        uint64_t id = display_id(name);
        if (!id) {
            rt_log("vi: OpenDisplay(\"%s\"): no such display", name);
            rs->result = VI_NOT_FOUND;
            return;
        }
        ipc_out_u64(rs, id);
        return;
    }
    case 1011: ipc_out_u64(rs, 1); return;   // OpenDefaultDisplay
    case 1020: case 1101: return;            // CloseDisplay, SetDisplayEnabled
    case 1102: {                             // GetDisplayResolution(display) -> u64 width, height
        uint64_t wh[2] = {DISPLAY_W, DISPLAY_H};
        ipc_out(rs, wh, 16);
        return;
    }
    case 2020: {   // OpenLayer(display name, layer id, aruid; pid; B native window) -> native window size
        uint64_t layer = ipc_u64(rq, 0x40);
        BufferQueue *q = queue_for_layer(layer, 1);
        ipc_out_u64(rs, write_native_window(rq, q->binder_id));
        return;
    }
    case 2021: return;                       // CloseLayer
    case 2030: {                             // CreateStrayLayer(flags, display; B) -> layer, native window size
        uint64_t layer = new_layer_id();
        uint64_t r[2] = {layer, write_native_window(rq, queue_for_layer(layer, 1)->binder_id)};
        ipc_out(rs, r, 16);
        return;
    }
    case 2031: return;                       // DestroyStrayLayer
    case 2101: return;                       // SetLayerScalingMode(mode, layer)
    case 2102: {                             // ConvertScalingMode(NintendoScaleMode) -> ConvertedScaleMode
        static const uint64_t map[5] = {3, 0, 1, 2, 4};
        uint32_t m = ipc_u32(rq, 0);
        if (m >= 5) {
            rs->result = VI_INVALID;
            return;
        }
        ipc_out_u64(rs, map[m]);
        return;
    }
    case 2460: {                             // GetIndirectLayerImageRequiredMemoryInfo(w, h) -> size, alignment
        uint64_t w = ipc_u64(rq, 0), h = ipc_u64(rq, 8);
        uint64_t r[2] = {(w * h * 4 + 0xfff) & ~0xfffull, 0x1000};
        ipc_out(rs, r, 16);
        return;
    }
    case 5202: case 5203:                    // GetDisplayVsyncEvent(ForDebug)(display)
        vsync_start();
        ipc_out_copy(rs, kern_event_readable(vsync_event()));
        return;
    default: ipc_unimplemented(o, rq, rs);
    }
}

// vi:u (IApplicationRootService 0), vi:s (ISystemRootService 1), vi:m (IManagerRootService 2), and the
// ...WithProxyNameExchange variants (1, 3): all give an IApplicationDisplayService.
static void vi_root(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    if (rq->cmd <= 3) {
        ipc_out_object(rs, ipc_object_new("vi:m>IApplicationDisplayService", vi_display, NULL, NULL));
        return;
    }
    ipc_unimplemented(o, rq, rs);
}

IpcObject *vi_open(const char *name) {
    if (strcmp(name, "vi:u") && strcmp(name, "vi:s") && strcmp(name, "vi:m")) return NULL;
    vi_init();
    vsync_event();
    return ipc_object_new(name, vi_root, NULL, NULL);
}
