// Conformance replay of the recorded startup IPC of hid, vi (with the relay binder's parcels), audren and audout
// through this runtime's handlers, then live checks of what the recording cannot show (the HID sampling, audout's
// real-time buffer release, the vsync clock, an audio renderer advancing a voice).
//
//     python3 port/live/rt/make_ipc_vectors.py build/resume-bulk/init_layout.h build/live-linux/ipc_ref/conformance.bin
//     FF_IPC_SELFTEST=build/live-linux/ipc_ref/conformance.bin build/live-linux/ffrs_live
//
// services_init runs ipc_selftest when FF_IPC_SELFTEST is set (after the memory map and the modules are up, before
// any guest code), and the process exits with 0 when everything matched. Each recorded request is sent as recorded,
// with its session handles mapped to the ones this run handed out and its buffers moved to scratch memory filled from
// the recorded guest-memory effects (gpu_effects: parcels, names, ids); the reply message must match word for word
// (handle values aside), and every output buffer the recording captured byte for byte.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipc.h"

typedef struct {
    uint64_t addr;
    uint32_t n;
    const uint8_t *before, *after;
} Eff;
typedef struct {
    uint32_t step, handle, rq[64], rp[64], neff;
    Eff *eff;
} Rec;

static struct { uint32_t rec, mine; char label[48]; } g_map[256];
static int g_nmap, g_fail, g_checks;
static uint8_t *g_arena;
static uint64_t g_arena_used;
#define ARENA_BYTES (4u << 20)

static int map_find(uint32_t rec) {
    for (int i = 0; i < g_nmap; i++)
        if (g_map[i].rec == rec) return i;
    return -1;
}
static void map_add(uint32_t rec, uint32_t mine, const char *label) {
    int i = map_find(rec);
    if (i < 0) {
        if (g_nmap == 256) rt_fatal("selftest: handle map full");
        i = g_nmap++;
    }
    g_map[i].rec = rec;
    g_map[i].mine = mine;
    snprintf(g_map[i].label, sizeof g_map[i].label, "%s", label);
}

static uint8_t *arena(uint64_t n) {
    n = (n + 15) & ~15ull;
    if (g_arena_used + n > ARENA_BYTES) rt_fatal("selftest: scratch memory exhausted");
    uint8_t *p = g_arena + g_arena_used;
    g_arena_used += n;
    memset(p, 0, n);
    return p;
}

static void fail(const Rec *r, const char *label, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void fail(const Rec *r, const char *label, const char *fmt, ...) {
    g_fail++;
    if (g_fail > 40) return;
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    rt_log("selftest: MISMATCH P%u %s: %s", r ? r->step : 0, label, msg);
}

// ---- descriptor rewriting (HIPC layout, as ipc.c parses it)
typedef struct {
    uint32_t *w;   // descriptor words in the message
    int kind;      // 0 X, 1 A/B/W, 2 C
    uint64_t addr, size, mine;
} Desc;

static uint64_t x_addr(const uint32_t *d) {
    return d[1] | ((uint64_t)((d[0] >> 12) & 0xf) << 32) | ((uint64_t)((d[0] >> 6) & 0x7) << 36);
}
static void x_set(uint32_t *d, uint64_t a) {
    d[0] = (d[0] & ~((0xfu << 12) | (0x7u << 6))) | (uint32_t)(((a >> 32) & 0xf) << 12) | (uint32_t)(((a >> 36) & 7) << 6);
    d[1] = (uint32_t)a;
}
static uint64_t b_addr(const uint32_t *d) {
    return d[1] | ((uint64_t)((d[2] >> 28) & 0xf) << 32) | ((uint64_t)((d[2] >> 2) & 0x3fffff) << 36);
}
static void b_set(uint32_t *d, uint64_t a) {
    d[1] = (uint32_t)a;
    d[2] = (d[2] & 0x0f000003u) | (uint32_t)(((a >> 32) & 0xf) << 28) | (uint32_t)(((a >> 36) & 0x3fffff) << 2);
}

static int descriptors(uint32_t *m, Desc *out) {
    unsigned nx = (m[0] >> 16) & 0xf, na = (m[0] >> 20) & 0xf, nb = (m[0] >> 24) & 0xf, nw = (m[0] >> 28) & 0xf;
    unsigned ndata = m[1] & 0x3ff, recv = (m[1] >> 10) & 0xf;
    uint32_t *p = m + 2;
    if (m[1] >> 31) {
        uint32_t h = *p++;
        p += (h & 1) ? 2 : 0;
        p += ((h >> 1) & 0xf) + ((h >> 5) & 0xf);
    }
    int n = 0;
    for (unsigned i = 0; i < nx; i++, p += 2) out[n++] = (Desc){p, 0, x_addr(p), p[0] >> 16, 0};
    for (unsigned i = 0; i < na + nb + nw; i++, p += 3)
        out[n++] = (Desc){p, 1, b_addr(p), p[0] | ((uint64_t)((p[2] >> 24) & 0xf) << 32), 0};
    uint32_t *c = p + ndata;
    unsigned nc = recv == 2 ? 1 : recv > 2 ? recv - 2 : 0;
    for (unsigned i = 0; i < nc; i++, c += 2)
        out[n++] = (Desc){c, 2, c[0] | ((uint64_t)(c[1] & 0xffff) << 32), c[1] >> 16, 0};
    return n;
}

static void handles_in_request(uint32_t *m) {
    if (!(m[1] >> 31)) return;
    uint32_t *p = m + 2, h = *p++;
    p += (h & 1) ? 2 : 0;
    unsigned n = ((h >> 1) & 0xf) + ((h >> 5) & 0xf);
    for (unsigned i = 0; i < n; i++) {
        int k = map_find(p[i]);
        if (k >= 0) p[i] = g_map[k].mine;
    }
}

// ---- reply comparison
static void compare_reply(const Rec *r, const char *label, const uint32_t *got) {
    const uint32_t *exp = r->rp;
    g_checks++;
    if (exp[0] != got[0] || exp[1] != got[1]) {
        fail(r, label, "header %08x %08x, expected %08x %08x", got[0], got[1], exp[0], exp[1]);
        return;
    }
    unsigned at = 2;
    if (exp[1] >> 31) {
        if (exp[2] != got[2]) {
            fail(r, label, "handle header %08x, expected %08x", got[2], exp[2]);
            return;
        }
        unsigned ncopy = (exp[2] >> 1) & 0xf, nmove = (exp[2] >> 5) & 0xf;
        at = 3;
        for (unsigned i = 0; i < ncopy; i++, at++)
            if (!got[at]) fail(r, label, "copy handle %u is 0", i);
        for (unsigned i = 0; i < nmove; i++, at++) map_add(exp[at], got[at], label);   // sessions it opened
    }
    unsigned nd = exp[1] & 0x3ff;
    for (unsigned i = 0; i < nd && at + i < 64; i++)
        if (exp[at + i] != got[at + i]) {
            char e[200] = "", g[200] = "";
            for (unsigned k = 0; k < nd && at + k < 64 && k < 12; k++) {
                snprintf(e + strlen(e), sizeof e - strlen(e), " %08x", exp[at + k]);
                snprintf(g + strlen(g), sizeof g - strlen(g), " %08x", got[at + k]);
            }
            fail(r, label, "data word %u: got%s, expected%s", i, g, e);
            return;
        }
}

static uint32_t cmif_cmd(const uint32_t *m) {
    unsigned type = m[0] & 0xffff;
    if (type >= 16) return type - 16;
    unsigned nx = (m[0] >> 16) & 0xf, na = (m[0] >> 20) & 0xf, nb = (m[0] >> 24) & 0xf, nw = (m[0] >> 28) & 0xf;
    const uint32_t *p = m + 2;
    if (m[1] >> 31) {
        uint32_t h = *p++;
        p += (h & 1) ? 2 : 0;
        p += ((h >> 1) & 0xf) + ((h >> 5) & 0xf);
    }
    p += nx * 2 + (na + nb + nw) * 3;
    size_t off = (((const uint8_t *)p - (const uint8_t *)m) + 15) & ~15u;
    return ((const uint32_t *)((const uint8_t *)m + off))[2];
}

static void replay(Rec *r, uint32_t sm) {
    uint32_t m[64];
    memcpy(m, r->rq, sizeof m);
    int k = map_find(r->handle);
    if (k < 0) {
        rt_log("selftest: P%u on handle %#x that this run never opened (skipped)", r->step, r->handle);
        return;
    }
    char label[64];
    snprintf(label, sizeof label, "%s", g_map[k].label);
    unsigned type = m[0] & 0xffff;
    uint32_t cmd = type == 2 ? 0 : cmif_cmd(m);
    if (type == 0x11) {   // sm GetServiceHandle: the service name becomes the label of what it opens
        char name[9] = {0};
        memcpy(name, &m[2], 8);
        snprintf(label, sizeof label, "%s", name);
    } else {
        snprintf(label + strlen(label), sizeof label - strlen(label), "%s%u",
                 type == 5 || type == 7 ? " control " : " cmd ", cmd);
    }
    handles_in_request(m);
    Desc d[32];
    int nd = descriptors(m, d);
    for (int i = 0; i < nd; i++) {
        if (!d[i].size) continue;
        uint8_t *p = arena(d[i].size);
        d[i].mine = (uint64_t)(uintptr_t)p;
        for (uint32_t e = 0; e < r->neff; e++) {
            const Eff *f = &r->eff[e];
            if (f->addr >= d[i].addr && f->addr + f->n <= d[i].addr + d[i].size)
                memcpy(p + (f->addr - d[i].addr), f->before, f->n);
        }
        if (!strncmp(label, "audout:u cmd 1 cmd ", 19) && (cmd == 3 || cmd == 7) && d[i].kind != 2) {
            // AppendAudioOutBuffer: its samples live in guest memory the recording did not keep; point the
            // AudioOutBuffer at a 440 Hz stereo tone in scratch memory so a sink (FF_AUDIO=wav) has data to read
            uint64_t ab[5];
            memcpy(ab, p, sizeof ab);
            if (d[i].size >= 0x28 && ab[2] && ab[2] <= 0x100000) {
                int16_t *pcm = (int16_t *)arena(ab[2]);
                for (uint64_t s = 0; s < ab[2] / 4; s++)
                    pcm[2 * s] = pcm[2 * s + 1] = (int16_t)(8000 * __builtin_sin(6.283185307 * 440.0 * s / 48000));
                ab[1] = (uint64_t)(uintptr_t)pcm;
                memcpy(p, ab, sizeof ab);
            }
        }
        if (d[i].kind == 0) x_set(d[i].w, d[i].mine);
        else if (d[i].kind == 1) b_set(d[i].w, d[i].mine);
        else {
            d[i].w[0] = (uint32_t)d[i].mine;
            d[i].w[1] = (d[i].w[1] & 0xffff0000u) | (uint32_t)((d[i].mine >> 32) & 0xffff);
        }
    }
    if (ipc_host_request(g_map[k].mine, m)) {
        fail(r, label, "handle %#x is not a session", g_map[k].mine);
        return;
    }
    if (type == 2) return;   // CloseSession: no reply
    compare_reply(r, label, m);   // sessions this reply opens are labelled by the command that opened them
    for (uint32_t e = 0; e < r->neff; e++) {
        const Eff *f = &r->eff[e];
        for (int i = 0; i < nd; i++) {
            if (!d[i].mine || f->addr < d[i].addr || f->addr + f->n > d[i].addr + d[i].size) continue;
            if (d[i].kind == 0 && !memcmp(f->before, f->after, f->n)) break;   // X: input only (may be patched)
            const uint8_t *got = (const uint8_t *)(uintptr_t)(d[i].mine + (f->addr - d[i].addr));
            g_checks++;
            if (memcmp(got, f->after, f->n)) {
                uint32_t o = 0;
                while (o < f->n && got[o] == f->after[o]) o++;
                char g[80] = "", x[80] = "";
                for (uint32_t b = o & ~3u; b < f->n && b < (o & ~3u) + 24; b++) {
                    snprintf(g + strlen(g), sizeof g - strlen(g), "%02x", got[b]);
                    snprintf(x + strlen(x), sizeof x - strlen(x), "%02x", f->after[b]);
                }
                fail(r, label, "buffer %#llx+%u differs at byte %u: got %s, expected %s",
                     (unsigned long long)f->addr, f->n, o, g, x);
            }
            break;
        }
    }
    (void)sm;
}

// ---- synthetic requests for the live checks
typedef struct {
    uint64_t addr, size;
} SBuf;

// A CMIF request (type 4) with A and B buffers; returns the payload's result, out data at *out, handles in h[].
static uint32_t request(uint32_t session, uint32_t cmd, const void *args, uint32_t nargs, const SBuf *a, int na,
                        const SBuf *b, int nb, const uint8_t **out, uint32_t *h, int *nh) {
    static uint32_t m[64];
    memset(m, 0, sizeof m);
    uint32_t *p = m + 2;
    for (int i = 0; i < na + nb; i++, p += 3) {
        const SBuf *s = i < na ? &a[i] : &b[i - na];
        p[0] = (uint32_t)s->size;
        p[1] = (uint32_t)s->addr;
        p[2] = (uint32_t)(((s->addr >> 36) & 0x3fffff) << 2) | (uint32_t)(((s->size >> 32) & 0xf) << 24) |
               (uint32_t)(((s->addr >> 32) & 0xf) << 28);
    }
    uint8_t *payload = (uint8_t *)m + ((((uint8_t *)p - (uint8_t *)m) + 15) & ~15u);
    uint32_t hdr[4] = {0x49434653, 1, cmd, 0};
    memcpy(payload, hdr, 16);
    memcpy(payload + 16, args, nargs);
    uint32_t ndata = (uint32_t)((payload + 16 + nargs - (uint8_t *)p + 3) / 4) + 2;
    m[0] = 4 | (uint32_t)na << 20 | (uint32_t)nb << 24;
    m[1] = ndata;
    if (ipc_host_request(session, m)) rt_fatal("selftest: %#x is not a session", session);
    p = m + 2;
    *nh = 0;
    if (m[1] >> 31) {
        uint32_t s = *p++, n = ((s >> 1) & 0xf) + ((s >> 5) & 0xf);
        for (uint32_t i = 0; i < n; i++) h[(*nh)++] = *p++;
    }
    const uint8_t *pl = (const uint8_t *)m + ((((const uint8_t *)p - (const uint8_t *)m) + 15) & ~15u);
    uint32_t res;
    memcpy(&res, pl + 8, 4);
    *out = pl + 16;
    return res;
}

static void check(int ok, const char *what) {
    g_checks++;
    if (!ok) fail(NULL, "live", "%s", what);
    else rt_log("selftest: ok: %s", what);
}

static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

uint64_t vi_vsync_count(void);

static void live_hid(uint32_t shm_handle) {
    RtShmem *s = shm_handle ? kern_handle_get(shm_handle, KERN_SHMEM) : NULL;
    check(s != NULL, "hid: GetSharedMemoryHandle gave a shared memory handle");
    if (!s) return;
    plat_sleep_ns(60000000ull);
    const uint8_t *np = kern_shmem_ptr(s) + 0x9a00;
    const uint8_t *lifo = np + 0x28;
    // An entry's first word is the reader's sequence lock: 2 * sampling + 2 once written.
    uint64_t tail = rd64(lifo + 16), count = rd64(lifo + 24), n1 = (rd64(lifo + 0x20 + tail * 0x30) - 2) / 2;
    const uint8_t *st = lifo + 0x20 + tail * 0x30 + 8;
    char msg[200];
    snprintf(msg, sizeof msg, "hid: npad No1 style %#x device %#x, full key LIFO count %llu, latest #%llu buttons %#llx "
             "attributes %#x", rd32(np), rd32(np + 0x4188), (unsigned long long)count, (unsigned long long)n1,
             (unsigned long long)rd64(st + 8), rd32(st + 32));
    check(rd32(np) == 1 && rd32(np + 0x4188) == 1 && count == 16 && rd64(st) == n1 && rd64(st + 8) == 0 &&
              rd32(st + 32) == 1, msg);
    plat_sleep_ns(50000000ull);
    uint64_t n2 = (rd64(lifo + 0x20 + rd64(lifo + 16) * 0x30) - 2) / 2;
    snprintf(msg, sizeof msg, "hid: sampling advanced by %llu in 50 ms (5 ms period)", (unsigned long long)(n2 - n1));
    check(n2 - n1 >= 7 && n2 - n1 <= 12, msg);
    const uint8_t *other = kern_shmem_ptr(s) + 0x9a00 + 0x5000;
    check(rd32(other) == 0 && rd64(other + 0x28 + 24) == 0, "hid: npad No2 stays disconnected (ids = {No1})");
}

static void live_audout(uint32_t stream, uint64_t started_ns) {
    const uint8_t *out;
    uint32_t h[8];
    int nh;
    uint64_t *tags = (uint64_t *)arena(64);
    SBuf b = {(uint64_t)(uintptr_t)tags, 64};
    uint64_t at = started_ns + 64000000ull;   // between the first (42.7 ms) and the second (85.3 ms) buffer
    uint64_t now = plat_now_ns();
    if (at > now) plat_sleep_ns(at - now);
    uint32_t r = request(stream, 5, NULL, 0, NULL, 0, &b, 1, &out, h, &nh);
    char msg[200];
    uint32_t n = rd32(out);
    snprintf(msg, sizeof msg, "audout: 64 ms after Start %u buffer released (tag %#llx), result %#x", n,
             (unsigned long long)tags[0], r);
    check(r == 0 && n == 1 && tags[0] == 0x138006ae08ull, msg);
    plat_sleep_ns(40000000ull);
    r = request(stream, 5, NULL, 0, NULL, 0, &b, 1, &out, h, &nh);
    n = rd32(out);
    snprintf(msg, sizeof msg, "audout: 104 ms after Start the second buffer too (%u, tag %#llx)", n,
             (unsigned long long)tags[0]);
    check(r == 0 && n == 1 && tags[0] == 0x138006ae30ull, msg);
    r = request(stream, 10, NULL, 0, NULL, 0, NULL, 0, &out, h, &nh);
    snprintf(msg, sizeof msg, "audout: played sample count %llu (2 x 0x2000 bytes of stereo PCM16 = 4096)",
             (unsigned long long)rd64(out));
    check(r == 0 && rd64(out) == 4096, msg);
    r = request(stream, 9, NULL, 0, NULL, 0, NULL, 0, &out, h, &nh);
    check(r == 0 && rd32(out) == 0, "audout: no buffer left queued");
}

static void live_audren(uint32_t audren) {
    const uint8_t *out;
    uint32_t h[8];
    int nh;
    char msg[200];
    // AudioRendererParameterInternal: 48 kHz, 240 samples, 6 mix buffers, no submix, 1 voice, 1 sink, no effect
    uint8_t param[0x48] = {0};
    int32_t pv[8] = {48000, 240, 6, 0, 1, 1, 0, 1};
    memcpy(param, pv, sizeof pv);
    uint32_t rev = 0x3f564552;   // REV15, as the recorded GetAudioDeviceServiceWithRevisionInfo
    memcpy(param + 0x30, &rev, 4);
    uint64_t work = 0x10000, aruid = 1;
    uint32_t r = request(audren, 1, param, 0x34, NULL, 0, NULL, 0, &out, h, &nh);
    work = rd64(out);
    check(r == 0 && work > 0, "audren: GetWorkBufferSize");
    memcpy(param + 0x38, &work, 8);
    memcpy(param + 0x40, &aruid, 8);
    r = request(audren, 0, param, 0x48, NULL, 0, NULL, 0, &out, h, &nh);
    check(r == 0 && nh == 1, "audren: OpenAudioRenderer gives an IAudioRenderer session");
    if (r || nh != 1) return;
    uint32_t ren = h[0];
    r = request(ren, 7, NULL, 0, NULL, 0, NULL, 0, &out, h, &nh);
    check(r == 0 && nh == 1, "audren: QuerySystemEvent");
    // RequestUpdate input: header, behavior, 4 memory pools, the voice (REV15, 0x188), the sink
    const uint32_t pools = 4 * 0x20, voice = 0x188, sink = 0x140, total = 0x40 + 0x10 + pools + voice + sink;
    uint8_t *in = arena(total), *outb = arena(0x1000), *perf = arena(0x100);
    uint32_t hdr[16] = {rev, 0x10, pools, voice, 0, 0, 0, sink, 0, 0, 0, 0, 0, 0, 0, total};
    memcpy(in, hdr, sizeof hdr);
    uint8_t *v = in + 0x40 + 0x10 + pools;
    v[8] = 1;                      // is_new
    v[9] = 1;                      // in_use
    v[10] = 0;                     // play state started
    v[11] = 2;                     // PCM16
    uint32_t rate = 48000, ch = 1, one = 0x3f800000;
    memcpy(v + 12, &rate, 4);
    memcpy(v + 24, &ch, 4);
    memcpy(v + 28, &one, 4);       // pitch
    memcpy(v + 32, &one, 4);       // volume
    uint32_t wbc = 1;
    memcpy(v + 0x54, &wbc, 4);     // wave buffer count (0x3c + 0x18)
    uint8_t *wb = v + 0x78;        // wave_buffers[0] (0x60 + 0x18)
    uint64_t addr = (uint64_t)(uintptr_t)arena(960), size = 960;
    int32_t se[2] = {0, 480};      // 480 samples: two 240-sample frames
    memcpy(wb, &addr, 8);
    memcpy(wb + 8, &size, 8);
    memcpy(wb + 16, se, 8);
    for (int i = 1; i < 4; i++) wb[i * 0x38 + 0x1a] = 1;   // slots never appended read as sent, as the SDK sends them
    SBuf a = {(uint64_t)(uintptr_t)in, total}, bo[2] = {{(uint64_t)(uintptr_t)outb, 0x1000}, {(uint64_t)(uintptr_t)perf, 0x100}};
    r = request(ren, 4, NULL, 0, &a, 1, bo, 2, &out, h, &nh);
    uint32_t ototal = rd32(outb + 0x3c);
    snprintf(msg, sizeof msg, "audren: RequestUpdate #1 result %#x, output %#x bytes (REV%c)", r, ototal,
             (char)(rd32(outb) >> 24));
    check(r == 0 && ototal == 0x40 + 0x40 + 0x10 + 0x20 + 0x10 + 0xb0 + 0x10, msg);
    r = request(ren, 5, NULL, 0, NULL, 0, NULL, 0, &out, h, &nh);   // Start
    check(r == 0, "audren: Start");
    plat_sleep_ns(40000000ull);
    v[8] = 0;
    wb[0x1a] = 1;                  // sent
    r = request(ren, 4, NULL, 0, &a, 1, bo, 2, &out, h, &nh);
    const uint8_t *vo = outb + 0x40 + 0x40;
    uint64_t frames = rd64(outb + 0x40 + 0x40 + 0x10 + 0x20 + 0x10 + 0xb0);
    snprintf(msg, sizeof msg, "audren: 40 ms after Start the voice played %llu samples, %u wave buffer(s) consumed, "
             "%llu frames rendered", (unsigned long long)rd64(vo), rd32(vo + 8), (unsigned long long)frames);
    check(r == 0 && rd64(vo) == 480 && rd32(vo + 8) == 1 && frames >= 5 && frames <= 10, msg);
}

void ipc_selftest(const char *path) {
    PlatFile *f = plat_open(path, 0);
    if (!f) rt_fatal("selftest: cannot open %s", path);
    int64_t size = plat_file_size(f);
    uint8_t *blob = malloc((size_t)size);
    if (!blob || plat_pread(f, blob, (uint64_t)size, 0) != size) rt_fatal("selftest: cannot read %s", path);
    plat_close(f);
    if (size < 8 || memcmp(blob, "FFCV", 4)) rt_fatal("selftest: %s is not a vector file", path);
    uint32_t n = rd32(blob + 4);
    Rec *recs = calloc(n, sizeof *recs);
    const uint8_t *p = blob + 8, *end = blob + size;
    for (uint32_t i = 0; i < n; i++) {
        if (p + 8 + 512 + 4 > end) rt_fatal("selftest: truncated vector file");
        Rec *r = &recs[i];
        r->step = rd32(p);
        r->handle = rd32(p + 4);
        memcpy(r->rq, p + 8, 256);
        memcpy(r->rp, p + 264, 256);
        r->neff = rd32(p + 520);
        p += 524;
        r->eff = calloc(r->neff ? r->neff : 1, sizeof *r->eff);
        for (uint32_t e = 0; e < r->neff; e++) {
            uint32_t sz = rd32(p + 8), padded = (sz + 3) & ~3u;
            r->eff[e] = (Eff){rd64(p), sz, p + 12, p + 12 + padded};
            p += 12 + 2 * padded;
        }
    }
    g_arena = mem_kernel_alloc(ARENA_BYTES, 0x1000);
    rt_log("selftest: replaying %u recorded exchanges from %s", n, path);
    uint32_t sm = ipc_sm_connect();
    map_add(0x102, sm, "sm:");
    uint32_t hid_shm = 0, audout_stream = 0, audren = 0;
    uint64_t audout_started = 0;
    for (uint32_t i = 0; i < n; i++) {
        Rec *r = &recs[i];
        replay(r, sm);
        if (r->step == 319) audout_started = plat_now_ns();   // P319 IAudioOut Start
    }
    // handles of this run for the live checks
    for (int i = 0; i < g_nmap; i++) {
        if (g_map[i].rec == 0x1b9) audout_stream = g_map[i].mine;   // the stream P313 opened and P319 started
        if (g_map[i].rec == 0x1b0) audren = g_map[i].mine;
    }
    {   // GetSharedMemoryHandle again on the IAppletResource (recorded 0x191) for the live HID check
        int k = map_find(0x191);
        if (k >= 0) {
            const uint8_t *out;
            uint32_t h[8];
            int nh;
            if (!request(g_map[k].mine, 0, NULL, 0, NULL, 0, NULL, 0, &out, h, &nh) && nh == 1) hid_shm = h[0];
        }
    }
    int replay_fail = g_fail, replay_checks = g_checks;
    rt_log("selftest: replay: %d checks, %d mismatches", replay_checks, replay_fail);
    if (audout_stream) live_audout(audout_stream, audout_started);
    else check(0, "audout: the recorded stream was not opened");
    live_hid(hid_shm);
    if (audren) live_audren(audren);
    else check(0, "audren: not opened");
    uint64_t v0 = vi_vsync_count(), t0 = plat_now_ns();
    plat_sleep_ns(500000000ull);   // half a second: +-1 tick is +-2 Hz
    uint64_t v1 = vi_vsync_count(), t1 = plat_now_ns();
    double hz = (v1 - v0) / ((t1 - t0) / 1e9);
    char msg[120];
    snprintf(msg, sizeof msg, "vi: vsync at %.1f Hz", hz);
    check(hz > 57 && hz < 63, msg);
    rt_log("selftest: %s: %d checks, %d mismatches (replay %d/%d)", g_fail ? "FAIL" : "PASS", g_checks, g_fail,
           replay_checks - replay_fail, replay_checks);
    plat_exit(g_fail ? 1 : 0);
}
