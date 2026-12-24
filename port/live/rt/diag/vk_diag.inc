// ---------------------------------------------------------------- diagnostics (port/live/rt/diag/vk_diag.inc)
// Included at the end of gfx/vk_backend.c (it reads the back end's static state); the hooks are declared in
// diag/vk_diag_decl.h and called from one-line "diag:" hooks in vk_backend.c. diag.h describes the features.
//
// Frame capture. A request (diag_capture_request) arms it; at the next present the warm-up frame starts: it notes
// every image the frame uses. At the present after it the capture starts: the images noted (uncompressed ones as
// their contents, read back from the GPU; block-compressed ones as their storage in guest memory), the texture and
// sampler registrations, the GPU-visible pools and the replay state S are written, and during the captured frame each
// submission's command records (texture pointers made table indices), the registrations that changed before it and the
// guest memory pages it read (guest_src: every byte the GPU side reads, in 4 KiB pages, content-deduplicated, at the
// first read of the submission) are written; each render pass's targets go to passes/ as thumbnails. At the present
// that ends it the final image is written and the capture closed.
//
// capture.ffcap: "FFCAP001", a header (struct sizes: a replay refuses another build's layout) and chunks
// {u32 tag, u32 flags (1 = LZ4 blocks), u64 raw bytes, u64 stored bytes, data}; LZ4 data is a sequence of blocks
// {u32 raw, u32 stored, bytes} (stored == raw: not compressed). Tags in file order:
//   STAT S at the frame start; RESV per-capture info; POOL GPU-visible pools; TEXT new entries of the texture table;
//   TREG / SREG registration changes; IMAG one image's contents; PAGE page contents (ids in order);
//   RELS a texture released; SUBM one submission (records + the pages to restore); FIMG the final image; FRAM end.
// The Linux replay (FF_DIAG_REPLAY=<dir>, dg_replay below) maps the pages at their addresses, makes the images, and
// runs the submissions through this back end; it writes replay.png / replay.txt (PSNR against final.png) and, with
// FF_GFX_PASS_DUMP=1, every pass at full size.
#include "../diag/diag.h"
#include "../diag/spirv_guard.h"
#include "../settings.h"

// ================================================================ settings, small helpers
static const DiagCfg *dg_cfg_cur;
static uint64_t dg_want_stats_ns;   // the quick menu showed an inspector row: per-frame stats wanted for a while
static PlatMutex g_dgl;             // the inspector's last-frame tables (read by the menu's thread)

static const DiagCfg *dg_cfg(void) {
    if (!dg_cfg_cur) dg_cfg_cur = diag_cfg();
    return dg_cfg_cur;
}
static int dg_markers(void) { return dg_cfg()->skip_markers; }
static int dg_astc_force_cpu(void) { return dg_cfg()->astc == 1; }

// The bytes a copy recorded just before staged at src, into dst now: runs what is recorded and waits, then copies from
// the staging (it stays as it is until the next stage call). Not with readback_add: inside a draw or dispatch (a pass
// ended by a binding: FF_GFX_PASS_DUMP, the capture's thumbnails and NaN scan) cb_run keeps the readbacks registered
// since the draw began for a later run, so the buffer would be read before it was filled (black dumps, made-up NaN)
// and written after it was freed (heap corruption: the replay's "malloc(): unaligned tcache chunk detected").
// Recording goes on afterwards (as cb_sync does): cb_run leaves the command buffer ended, and the commands the replay
// records after a pass's thumbnails went into a buffer not begun; the state the back end keeps (gfx_cmd_state) then
// was not in the buffer that ran, so the capture frame lost draws (the HUD's last pass: missing in final.png).
static void dg_read_staged(void *dst, const void *src, uint64_t n) {
    if (g_in_op) cb_run();   // (inside a draw or dispatch: what it staged stays)
    else cb_flush();
    cb_begin();   // (a new command buffer: no state kept)
    memcpy(dst, src, n);
}

// tex_upload_storage, with diag_nan_guard: NaN and Inf in a float image's storage become 0 as the image is made. Images
// the game only renders to are made from guest storage that still holds old CPU-side bytes (the GPU's writes go to the
// Vulkan images, not back to that memory); where no draw covers them (a 384x217 viewport in a 384x218 target, the edge
// of a bloom chain) those bytes stay, and a filter that touches such a texel with weight 0 still makes NaN (0 * NaN).
// Texture data the game wrote holds no NaN / Inf: storage that does is old bytes (pointers read as half floats are
// NaN), and its other values are as random (huge finite ones glow through bloom: magenta / green flashes that differ
// from run to run). Such a level / layer starts as 0 as a whole. Each case is logged (the first 40) with its frame.
static uint64_t g_dg_clean_vals, g_dg_clean_imgs, g_dg_clean_bytes;
static void dg_upload_clean(VkFormat f, uint8_t *p, uint64_t n) {
    int kind = f == VK_FORMAT_R16G16B16A16_SFLOAT || f == VK_FORMAT_R16G16_SFLOAT || f == VK_FORMAT_R16_SFLOAT ? 1
             : f == VK_FORMAT_R32G32B32A32_SFLOAT || f == VK_FORMAT_R32G32B32_SFLOAT || f == VK_FORMAT_R32G32_SFLOAT ||
               f == VK_FORMAT_R32_SFLOAT || f == VK_FORMAT_D32_SFLOAT ? 2
             : f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ? 3 : 0;
    if (!kind || !dg_cfg()->nan_guard) return;
    uint64_t hit = 0;
    if (kind == 1) {
        for (uint64_t i = 0; i + 2 <= n; i += 2) {
            uint16_t h;
            memcpy(&h, p + i, 2);
            if ((h & 0x7c00) == 0x7c00) memset(p + i, 0, 2), hit++;
        }
    } else if (kind == 2) {
        for (uint64_t i = 0; i + 4 <= n; i += 4) {
            uint32_t x;
            memcpy(&x, p + i, 4);
            if ((x & 0x7f800000u) == 0x7f800000u) memset(p + i, 0, 4), hit++;
        }
    } else {
        for (uint64_t i = 0; i + 4 <= n; i += 4) {
            uint32_t x, y;
            memcpy(&x, p + i, 4);
            y = x;
            if ((x >> 6 & 0x1f) == 0x1f) y &= ~0x7ffu;               // R: 11 bits, exponent bits 6..10
            if ((x >> 17 & 0x1f) == 0x1f) y &= ~(0x7ffu << 11);      // G: 11 bits at 11
            if ((x >> 27 & 0x1f) == 0x1f) y &= ~(0x3ffu << 22);      // B: 10 bits at 22, exponent bits 27..31
            if (y != x) memcpy(p + i, &y, 4), hit++;
        }
    }
    if (!hit) return;
    memset(p, 0, n);   // (the rest is as old: all of it 0)
    if (g_dg_clean_imgs++ < 40)
        rt_log("diag: NaN guard: frame %llu: a new float image's storage (format %d, %llu bytes of a level / layer) held %llu "
               "NaN / Inf values: old bytes, it starts as 0 (totals in a capture's README)",
               (unsigned long long)st.presents + 1, (int)f, (unsigned long long)n, (unsigned long long)hit);
    g_dg_clean_vals += hit, g_dg_clean_bytes += n;
}

// module_for: fragment and compute modules with the NaN guard (diag_nan_guard, diag/spirv_guard.h); NULL: as they are
static uint64_t g_dg_guard_mods, g_dg_guard_writes;
static uint32_t *dg_spirv_guard(const uint32_t *w, uint64_t n, uint64_t *out_n) {
    if (!dg_cfg()->nan_guard) return NULL;
    uint32_t writes = 0;
    uint32_t *o = spirv_nan_guard(w, n, out_n, &writes);
    if (!o) return NULL;
    __atomic_fetch_add(&g_dg_guard_writes, writes, __ATOMIC_RELAXED);   // (modules are made on several threads)
    if (__atomic_add_fetch(&g_dg_guard_mods, 1, __ATOMIC_RELAXED) == 1)
        rt_log("diag: NaN guard on (diag_nan_guard): NaN that shaders write to float targets is stored as 0 (first module: "
               "%u writes guarded)", writes);
    return o;
}

static void dg_hex(const uint8_t *k, int n, char *out) {
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < n; i++) out[2 * i] = hx[k[i] >> 4], out[2 * i + 1] = hx[k[i] & 15];
    out[2 * n] = 0;
}

// Bytes per texel of an image aspect as vkCmdCopyImageToBuffer packs it; 0 unknown (not captured)
static uint32_t dg_texel(VkFormat f, VkImageAspectFlags a) {
    if (a == VK_IMAGE_ASPECT_STENCIL_BIT) return 1;
    switch (f) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_D16_UNORM_S8_UINT: return 2;
    case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return 4;
    case VK_FORMAT_S8_UINT: return 1;
    case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8_SRGB:
        return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16:
    case VK_FORMAT_R5G5B5A1_UNORM_PACK16: case VK_FORMAT_B5G5R5A1_UNORM_PACK16: case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
    case VK_FORMAT_R4G4B4A4_UNORM_PACK16: case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
        return 2;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32: case VK_FORMAT_A8B8G8R8_SRGB_PACK32: case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32: case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SNORM:
    case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R32_UINT:
    case VK_FORMAT_R32_SINT: case VK_FORMAT_R32_SFLOAT:
        return 4;
    case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32_SFLOAT:
        return 8;
    case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
    default: return 0;
    }
}

// ================================================================ LZ4 block format (compressor: greedy, one hash probe)
static uint32_t dg_rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint8_t *dg_lz4_len(uint8_t *o, uint32_t n) {
    for (; n >= 255; n -= 255) *o++ = 255;
    *o++ = (uint8_t)n;
    return o;
}
static uint32_t dg_lz4(const uint8_t *src, uint32_t n, uint8_t *dst) {   // dst: n + n / 255 + 16 bytes
    static uint32_t ht[1 << 14];
    memset(ht, 0, sizeof ht);
    uint8_t *o = dst;
    uint32_t anchor = 0, i = 0;
    if (n >= 13) {
        uint32_t mflimit = n - 12, lim = n - 5;
        while (i < mflimit) {
            uint32_t seq = dg_rd32(src + i), h = (seq * 2654435761u) >> 18;
            uint32_t ref = ht[h];
            ht[h] = i + 1;
            if (!ref || i - (ref - 1) > 65535 || dg_rd32(src + ref - 1) != seq) { i++; continue; }
            ref--;
            uint32_t ml = 4;
            while (i + ml < lim && src[ref + ml] == src[i + ml]) ml++;
            uint32_t ll = i - anchor, m = ml - 4;
            uint8_t *tok = o++;
            if (ll >= 15) o = dg_lz4_len(o, ll - 15);
            memcpy(o, src + anchor, ll), o += ll;
            uint32_t off = i - ref;
            *o++ = (uint8_t)off, *o++ = (uint8_t)(off >> 8);
            if (m >= 15) o = dg_lz4_len(o, m - 15);
            *tok = (uint8_t)((ll >= 15 ? 15 : ll) << 4 | (m >= 15 ? 15 : m));
            i += ml;
            anchor = i;
        }
    }
    uint32_t ll = n - anchor;
    uint8_t *tok = o++;
    if (ll >= 15) o = dg_lz4_len(o, ll - 15);
    memcpy(o, src + anchor, ll), o += ll;
    *tok = (uint8_t)((ll >= 15 ? 15 : ll) << 4);
    return (uint32_t)(o - dst);
}
static int64_t dg_unlz4(const uint8_t *s, uint32_t n, uint8_t *d, uint32_t cap) {
    const uint8_t *e = s + n;
    uint8_t *o = d, *oe = d + cap;
    while (s < e) {
        uint32_t t = *s++, ll = t >> 4;
        if (ll == 15) { uint32_t b; do { if (s >= e) return -1; b = *s++; ll += b; } while (b == 255); }
        if (ll > (uint32_t)(e - s) || ll > (uint32_t)(oe - o)) return -1;
        memcpy(o, s, ll), o += ll, s += ll;
        if (s >= e) break;
        if (e - s < 2) return -1;
        uint32_t off = (uint32_t)s[0] | (uint32_t)s[1] << 8, ml = t & 15;
        s += 2;
        if (ml == 15) { uint32_t b; do { if (s >= e) return -1; b = *s++; ml += b; } while (b == 255); }
        ml += 4;
        if (!off || off > (uint32_t)(o - d) || ml > (uint32_t)(oe - o)) return -1;
        const uint8_t *m = o - off;
        while (ml--) *o++ = *m++;
    }
    return o - d;
}

// ================================================================ the inspector's per-frame tables
#define DG_MAXPASS 1024
#define DG_MAXFS 1024
typedef struct {
    VTex *ct[8], *dt;
    uint32_t lv[8], ly[8], dlv, dly;
    int nc;
    uint32_t w, h;
    int fmt0;            // NVN format of the first colour target (0 none)
    int draws, hidden, skipped;
    uint64_t gpu_ns;     // 0 unknown
    uint8_t thumb_pending;
    uint32_t nan_px, inf_px;   // capture: pixels of its float colour targets holding NaN / Inf after the pass, inside
                               // the area its draws covered (what they wrote or blended over)
    uint32_t nan_out, inf_out; // ... outside that area: not written by this pass (left from before, or never written)
    uint16_t nan_x, nan_y;     // the first NaN pixel inside the area (target nan_t)
    int8_t nan_t;              // -1 none
    int32_t ax0, ay0, ax1, ay1;   // the drawn area: the union of the draws' viewport and scissor rectangles (empty: none)
} DgPass;
typedef struct { const GfxShader *s; uint8_t key[8]; int draws, first_pass; } DgFs;
typedef struct {
    DgPass pass[DG_MAXPASS];
    int npass, nfs, draws, hidden, skipped;
    DgFs fs[DG_MAXFS];
    uint64_t frame, gpu_total_ns, dummies;
} DgFrame;
static DgFrame *g_dgf;      // [2]: being recorded, the last whole frame
static int g_dgcur;
static uint64_t g_dg_dummy0;
static VkQueryPool g_dgq;   // 2 timestamps per pass
static int g_dgq_state;     // 0 not tried, 1 on, -1 off
static int g_dg_timing;     // this frame's passes are timed

static DgFrame *dg_frame(void) {
    if (!g_dgf) g_dgf = calloc(2, sizeof *g_dgf);
    return &g_dgf[g_dgcur];
}

// ================================================================ capture state
enum { DGC_IDLE, DGC_ARMED, DGC_WARM, DGC_REC };
#define DG_PAGE 4096ull
static struct {
    volatile int state;
    char dir[256];
    int index;
    int nodata;          // diag_capture_data off: no capture.ffcap
    int nan_passes, first_nan_pass;   // passes whose float targets hold NaN after them (in the drawn area); the first
    int nan_out_passes;               // passes with NaN / Inf outside the area their draws covered
    PlatFile *f;
    uint64_t off;
    // images in use (pointer sets, open addressing; 0 empty)
    VTex **touch;
    uint32_t ntouch, captouch;
    VTex **snap;
    uint32_t nsnap, capsnap;
    // texture table: pin pointer -> index
    const tex_t **tp;
    uint32_t *tpi, captp;
    tex_t *tv;
    uint32_t ntex, captv, ntex_written;
    // page contents: 64-bit content hash -> id
    uint64_t *ph;
    uint32_t *pid, capph, npages;
    uint8_t *pbuf;
    uint32_t pbuf_n, pbuf_first;
    // this submission's pages
    uint64_t *sset;
    uint32_t capsset, nsset;
    uint64_t *saddr;
    uint32_t *sid, nsp, capsp;
    // this submission's records
    uint8_t *rec;
    uint64_t nrec, caprec;
    uint32_t nh, nx;
    uint64_t *xsrc;   // called recordings found (their handles), in order
    uint32_t capx;
    // registrations as last written
    TexReg *treg;
    uint32_t ntreg;
    SampReg *sreg;
    uint32_t nsreg;
    // text
    char *draws;
    size_t ndraws, capdraws;
    char *passes;
    size_t npasses, cappasses;
    // totals
    uint64_t raw, img_bytes, page_bytes, big_reads;
    uint32_t images, img_skipped, missed, subs, full, thumbs;
    uint64_t missed_addr[8];   // the first images first used mid-frame (README)
    int missed_fmt[8];
    uint64_t t0;
    int pass_no;
} C;

static void dg_text(char **b, size_t *n, size_t *cap, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static void dg_text(char **b, size_t *n, size_t *cap, const char *fmt, ...) {
    if (*n + 1024 > *cap) {
        *cap = *cap ? *cap * 2 : 1 << 16;
        *b = realloc(*b, *cap);
    }
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(*b + *n, *cap - *n, fmt, ap);
    va_end(ap);
    if (k > 0) *n += (size_t)k < *cap - *n ? (size_t)k : *cap - *n - 1;
}

// ---- pointer sets / maps (open addressing, power-of-two capacity)
static uint32_t dg_ph(uint64_t k) { k *= 0x9E3779B97F4A7C15ull; return (uint32_t)(k >> 32); }
static int dg_set_add(VTex ***set, uint32_t *n, uint32_t *cap, VTex *v) {   // 1 when added
    if ((*n + 1) * 2 > *cap) {
        uint32_t oc = *cap, nc = oc ? oc * 2 : 4096;
        VTex **old = *set, **s = calloc(nc, sizeof *s);
        for (uint32_t i = 0; i < oc; i++)
            if (old[i]) {
                uint32_t j = dg_ph((uintptr_t)old[i]) & (nc - 1);
                while (s[j]) j = (j + 1) & (nc - 1);
                s[j] = old[i];
            }
        free(old);
        *set = s, *cap = nc;
    }
    uint32_t j = dg_ph((uintptr_t)v) & (*cap - 1);
    for (; (*set)[j]; j = (j + 1) & (*cap - 1))
        if ((*set)[j] == v) return 0;
    (*set)[j] = v;
    (*n)++;
    return 1;
}
static int dg_set_has(VTex **set, uint32_t cap, const VTex *v) {
    if (!cap) return 0;
    for (uint32_t j = dg_ph((uintptr_t)v) & (cap - 1); set[j]; j = (j + 1) & (cap - 1))
        if (set[j] == v) return 1;
    return 0;
}

// ---- file
static void dg_write(const void *p, uint64_t n) {
    if (!C.f || !n) return;
    if (plat_pwrite(C.f, p, n, C.off) != (int64_t)n && !C.full) {
        C.full = 2;
        rt_log("diag: capture: write failed at %llu bytes (disk full?)", (unsigned long long)C.off);
    }
    C.off += n;
}
// A chunk; compress: LZ4 in blocks of 4 MiB
static void dg_chunk(const char tag[4], const void *data, uint64_t n, int compress) {
    if (!C.f) return;
    uint8_t h[24];
    uint32_t flags = compress ? 1 : 0;
    memcpy(h, tag, 4), memcpy(h + 4, &flags, 4), memcpy(h + 8, &n, 8);
    uint64_t at = C.off, stored = 0;
    dg_write(h, 24);
    C.raw += n;
    if (!compress) {
        dg_write(data, n);
        stored = n;
    } else {
        static uint8_t *z;
        if (!z) z = malloc((4u << 20) + (4u << 20) / 255 + 64);
        for (uint64_t o = 0; o < n;) {
            uint32_t k = n - o > (4u << 20) ? (4u << 20) : (uint32_t)(n - o);
            uint32_t c = dg_lz4((const uint8_t *)data + o, k, z);
            const void *w = z;
            if (c >= k) c = k, w = (const uint8_t *)data + o;
            uint32_t bh[2] = {k, c};
            dg_write(bh, 8), dg_write(w, c);
            stored += 8 + c;
            o += k;
        }
    }
    plat_pwrite(C.f, &stored, 8, at + 16);
}

// ================================================================ capture: texture table, pages
static uint64_t dg_tex_index(const tex_t *t) {   // index + 1; 0 for NULL
    if (!t) return 0;
    if ((C.ntex + 1) * 2 > C.captp) {
        uint32_t oc = C.captp, nc = oc ? oc * 2 : 1024;
        const tex_t **np_ = calloc(nc, sizeof *np_);
        uint32_t *ni = calloc(nc, sizeof *ni);
        for (uint32_t i = 0; i < oc; i++)
            if (C.tp[i]) {
                uint32_t j = dg_ph((uintptr_t)C.tp[i]) & (nc - 1);
                while (np_[j]) j = (j + 1) & (nc - 1);
                np_[j] = C.tp[i], ni[j] = C.tpi[i];
            }
        free(C.tp), free(C.tpi);
        C.tp = np_, C.tpi = ni, C.captp = nc;
    }
    uint32_t j = dg_ph((uintptr_t)t) & (C.captp - 1);
    for (; C.tp[j]; j = (j + 1) & (C.captp - 1))
        if (C.tp[j] == t) return C.tpi[j] + 1ull;
    if (C.ntex == C.captv) C.tv = realloc(C.tv, sizeof *C.tv * (C.captv = C.captv ? C.captv * 2 : 256));
    C.tv[C.ntex] = *t;
    C.tp[j] = t, C.tpi[j] = C.ntex;
    return ++C.ntex;
}
static void dg_text_flush(void) {   // new texture table entries
    if (C.ntex > C.ntex_written) {
        dg_chunk("TEXT", C.tv + C.ntex_written, sizeof *C.tv * (C.ntex - C.ntex_written), 1);
        C.ntex_written = C.ntex;
    }
}

static uint64_t dg_page_hash(const uint8_t *p) {
    uint64_t h = 0x84222325cbf29ce4ull;
    const uint64_t *w = (const uint64_t *)(const void *)p;
    for (int i = 0; i < 512; i += 4) {
        h = (h ^ w[i]) * 0x100000001b3ull;
        h = (h ^ (w[i + 1] + (h >> 29))) * 0xff51afd7ed558ccdull;
        h = (h ^ (w[i + 2] + (h >> 31))) * 0xc4ceb9fe1a85ec53ull;
        h = (h ^ (w[i + 3] + (h >> 27))) * 0x9E3779B97F4A7C15ull;
    }
    return h ^ (h >> 33);
}
static void dg_pages_flush(void) {
    if (!C.pbuf_n) return;
    uint32_t hd[2] = {C.pbuf_first, C.pbuf_n};
    uint64_t n = 8 + (uint64_t)C.pbuf_n * DG_PAGE;
    memcpy(C.pbuf, hd, 8);
    dg_chunk("PAGE", C.pbuf, n, 1);
    C.pbuf_first += C.pbuf_n;
    C.pbuf_n = 0;
}
static uint32_t dg_page_content(const uint8_t *p) {   // content id (deduplicated)
    uint64_t h = dg_page_hash(p);
    if ((C.npages + 1) * 2 > C.capph) {
        uint32_t oc = C.capph, nc = oc ? oc * 2 : 1 << 16;
        uint64_t *nh = calloc(nc, 8);
        uint32_t *ni = calloc(nc, 4);
        for (uint32_t i = 0; i < oc; i++)
            if (C.ph[i]) {
                uint32_t j = (uint32_t)C.ph[i] & (nc - 1);
                while (nh[j]) j = (j + 1) & (nc - 1);
                nh[j] = C.ph[i], ni[j] = C.pid[i];
            }
        free(C.ph), free(C.pid);
        C.ph = nh, C.pid = ni, C.capph = nc;
    }
    if (!h) h = 1;
    uint32_t j = (uint32_t)h & (C.capph - 1);
    for (; C.ph[j]; j = (j + 1) & (C.capph - 1))
        if (C.ph[j] == h) return C.pid[j];
    C.ph[j] = h, C.pid[j] = C.npages;
    if (!C.pbuf) C.pbuf = malloc(8 + 256 * DG_PAGE);
    memcpy(C.pbuf + 8 + (uint64_t)C.pbuf_n * DG_PAGE, p, DG_PAGE);
    C.page_bytes += DG_PAGE;
    if (++C.pbuf_n == 256) dg_pages_flush();
    return C.npages++;
}

// ================================================================ race check (diag_race)
// The uniform buffers a submission's replay reads out of guest memory, compared again when its replay ends. A range
// whose bytes changed in between was written by another game thread while the replay ran: on the Switch the GPU has
// read those bytes within microseconds of the submit, here the replay takes milliseconds, so draws late in the
// submission (or all of it, if the write came first) see values meant for another frame: geometry in the wrong place,
// black or flashing areas, motion vectors off. Writes the submission makes itself (buffer copies, fills, uniform
// updates, events, counters) are left out. A range read twice in one submission with different bytes in between is
// counted too (the second read sees the rewrite). Log lines "diag: race: ..." and a summary every 10 s.
typedef struct { uint64_t addr; uint32_t size, off, draw; int32_t pass; uint8_t stage, slot; } DgRr;
#define DG_RR_MAX 65536u
static struct {
    int on, active;
    DgRr *r;
    uint32_t n, *ht;                    // ht: DG_RR_MAX * 2 slots, index + 1 into r
    uint8_t *copy;
    uint64_t ncopy, capcopy;
    uint64_t own[2048][2];              // [addr, end) the submission writes itself
    uint32_t nown, own_over;
    uint64_t subs, bad_subs, ranges, bytes, changed, changed_bytes, mid, skipped;   // totals
    uint64_t w_subs, w_bad, w_changed, w_mid, w_t;                               // since the last summary
    uint32_t logged;
} R;

static int dg_race_ubo(uint64_t addr, uint8_t *stage, uint8_t *slot) {   // a bound uniform buffer starts at addr
    for (int s = 0; s < 6; s++)
        for (int j = 0; j < 18; j++)
            if (S.ubo[s][j].addr == addr && S.ubo[s][j].size) { *stage = (uint8_t)s, *slot = (uint8_t)(j + 3); return 1; }
    return 0;
}

static void dg_race_own(uint64_t a, uint64_t n) {
    if (!a || !n) return;
    if (R.nown < 2048) R.own[R.nown][0] = a, R.own[R.nown][1] = a + n, R.nown++;
    else R.own_over = 1;
}

static int dg_race_isown(uint64_t a, uint64_t n) {   // the submission writes [a, a+n) itself
    if (R.own_over) return 1;
    for (uint32_t k = 0; k < R.nown; k++)
        if (a < R.own[k][1] && R.own[k][0] < a + n) return 1;
    return 0;
}

static void dg_race_scan(uint64_t handle, int depth) {   // the guest memory the submission's own records write
    const op_hdr *h = nvn_op_first(handle);
    for (int guard = 0; guard < 4000000 && h->op != OP_END; guard++) {
        const void *a = h + 1;
        switch (h->op) {
        case OP_COPY_B2B: dg_race_own(((const p_copy_b2b *)a)->dst, ((const p_copy_b2b *)a)->size); break;
        case OP_CLEAR_BUF: dg_race_own(((const p_clear_buf *)a)->addr, ((const p_clear_buf *)a)->size); break;
        case OP_UPDATE_UB: dg_race_own(((const p_update_ub *)a)->dst, ((const p_update_ub *)a)->size); break;
        case OP_SIGNAL_EVENT: dg_race_own((uint64_t)(uintptr_t)((const p_signal_event *)a)->val, 4); break;
        case OP_REPORT_COUNTER: dg_race_own(((const p_report_counter *)a)->addr, 16); break;
        case OP_COPY_T2B: {   // (src: the buffer written; at most 16 bytes a texel)
            const p_copy_b2t *x = a;
            dg_race_own(x->src, 16ull * (uint64_t)(x->r.width > 0 ? x->r.width : 1) * (uint64_t)(x->r.height > 0 ? x->r.height : 1) *
                                    (uint64_t)(x->r.depth > 0 ? x->r.depth : 1));
            break;
        }
        case OP_CALL: if (depth < 8) dg_race_scan(((const p_jump *)a)->target, depth + 1); break;
        default: break;
        }
        if (!h->size) break;
        h = nvn_op_next(h);
    }
}

static void dg_race_begin(const uint64_t *handles, int n) {
    R.active = R.on;
    if (!R.active) return;
    if (!R.r) {
        R.r = malloc(sizeof *R.r * DG_RR_MAX), R.ht = malloc(4ull * DG_RR_MAX * 2);
        if (!R.r || !R.ht) { R.active = R.on = 0; rt_log("diag: race check: out of memory (off)"); return; }
    }
    memset(R.ht, 0, 4ull * DG_RR_MAX * 2);
    R.n = 0, R.ncopy = 0, R.nown = 0, R.own_over = 0;
    for (int i = 0; i < n; i++) dg_race_scan(handles[i], 0);
}

static void dg_race_detail(const DgRr *e, const uint8_t *was, const uint8_t *now, const char *what) {
    uint32_t o = 0, nd = 0;
    while (o < e->size && was[o] == now[o]) o++;
    for (uint32_t i = o; i < e->size; i++) nd += was[i] != now[i];
    uint32_t a = o & ~15u;
    float f0[4] = {0}, f1[4] = {0};
    if (a + 16 <= e->size) memcpy(f0, was + a, 16), memcpy(f1, now + a, 16);
    rt_log("diag: race: %s: uniform buffer c%u of stage %u at %#llx (%u bytes, read by draw %u of pass %d of frame %llu): %u "
           "bytes differ from +%#x; at +%#x %g %g %g %g -> %g %g %g %g", what, e->slot, e->stage, (unsigned long long)e->addr,
           e->size, e->draw, e->pass, (unsigned long long)st.presents + 1, nd, o, a, f0[0], f0[1], f0[2], f0[3], f1[0], f1[1],
           f1[2], f1[3]);
}

static void dg_race_read(uint64_t addr, uint64_t size) {
    uint8_t stage, slot;
    if (!dg_race_ubo(addr, &stage, &slot) || size > 65536) return;
    const uint8_t *g = (const uint8_t *)(uintptr_t)addr;
    uint32_t sz = (uint32_t)size, j = (uint32_t)(dg_ph(addr ^ (uint64_t)sz << 48)) & (DG_RR_MAX * 2 - 1);
    for (; R.ht[j]; j = (j + 1) & (DG_RR_MAX * 2 - 1)) {
        DgRr *e = &R.r[R.ht[j] - 1];
        if (e->addr != addr || e->size != sz) continue;
        if (memcmp(R.copy + e->off, g, sz)) {   // read again in this submission, other bytes than at the first read
            if (!dg_race_isown(addr, sz)) {
                R.mid++, R.w_mid++;
                if (R.logged < 40) R.logged++, dg_race_detail(e, R.copy + e->off, g, "rewritten between two reads of one submission");
            }
            memcpy(R.copy + e->off, g, sz);
        }
        return;
    }
    if (R.n >= DG_RR_MAX) { R.skipped++; return; }
    if (R.ncopy + sz > R.capcopy) {
        uint64_t nc = R.capcopy ? R.capcopy * 2 : 4ull << 20;
        while (nc < R.ncopy + sz) nc *= 2;
        if (nc > (256ull << 20)) { R.skipped++; return; }
        uint8_t *p = realloc(R.copy, nc);
        if (!p) { R.skipped++; return; }
        R.copy = p, R.capcopy = nc;
    }
    DgFrame *f = dg_frame();
    DgRr *e = &R.r[R.n];
    *e = (DgRr){addr, sz, (uint32_t)R.ncopy, (uint32_t)f->draws, f->npass, stage, slot};
    memcpy(R.copy + R.ncopy, g, sz);
    R.ncopy += sz;
    R.ht[j] = ++R.n;
}

static void dg_race_end(void) {
    if (!R.active) return;
    R.active = 0;
    uint32_t bad = 0, first = ~0u;
    uint64_t bb = 0;
    for (uint32_t i = 0; i < R.n; i++) {
        const DgRr *e = &R.r[i];
        R.ranges++, R.bytes += e->size;
        if (!memcmp(R.copy + e->off, (const uint8_t *)(uintptr_t)e->addr, e->size)) continue;
        if (dg_race_isown(e->addr, e->size)) continue;
        if (first == ~0u) first = i;
        bad++, bb += e->size;
    }
    R.subs++, R.w_subs++;
    if (!bad) return;
    R.bad_subs++, R.w_bad++, R.changed += bad, R.changed_bytes += bb, R.w_changed += bad;
    if (R.logged < 40) {
        R.logged++;
        rt_log("diag: race: submission %llu: %u of %u uniform ranges it read were rewritten before its replay ended "
               "(%llu bytes)", (unsigned long long)R.subs, bad, R.n, (unsigned long long)bb);
        const DgRr *e = &R.r[first];
        dg_race_detail(e, R.copy + e->off, (const uint8_t *)(uintptr_t)e->addr, "first");
    }
}

static void dg_race_present(uint64_t now) {   // dg_present: on / off, the summary every 10 s
    int on = dg_cfg()->race;
    if (on != R.on) {
        R.on = on;
        rt_log("diag: race check %s (diag_race): uniform buffers the replay reads, compared again when each submission's "
               "replay ends", on ? "on" : "off");
        R.w_t = now;
    }
    if (!R.on || now - R.w_t < 10000000000ull) return;
    rt_log("diag: race check, last %.0f s: %llu of %llu submissions read uniform data another thread rewrote during the "
           "replay (%llu ranges), %llu ranges read twice with other bytes; totals %llu of %llu submissions, %llu of %llu "
           "ranges (%.1f MiB checked)%s", (now - R.w_t) / 1e9, (unsigned long long)R.w_bad, (unsigned long long)R.w_subs,
           (unsigned long long)R.w_changed, (unsigned long long)R.w_mid, (unsigned long long)R.bad_subs,
           (unsigned long long)R.subs, (unsigned long long)R.changed, (unsigned long long)R.ranges, R.bytes / 1048576.0,
           R.skipped ? " (some ranges not checked: limits)" : "");
    R.w_subs = R.w_bad = R.w_changed = R.w_mid = 0, R.w_t = now;
}

static void dg_mem_read(uint64_t addr, uint64_t size) {
    if (R.active && addr && size) dg_race_read(addr, size);
    if (C.state != DGC_REC || C.full) return;
    if (!size) size = 1;
    if (size > (256ull << 20)) {
        if (!C.big_reads++) rt_log("diag: capture: a GPU read of %llu MiB at %#llx is not recorded", (unsigned long long)(size >> 20),
                                   (unsigned long long)addr);
        return;
    }
    if (C.page_bytes > (1200ull << 20)) {   // budget: past it the capture stops recording memory (README says so)
        C.full = 1;
        rt_log("diag: capture: guest memory budget reached (1200 MiB of pages): the rest of the frame is not recorded");
        return;
    }
    uint64_t a0 = addr & ~(DG_PAGE - 1), a1 = (addr + size + DG_PAGE - 1) & ~(DG_PAGE - 1);
    for (uint64_t a = a0; a < a1; a += DG_PAGE) {
        if ((C.nsset + 1) * 2 > C.capsset) {
            uint32_t oc = C.capsset, nc = oc ? oc * 2 : 1 << 14;
            uint64_t *ns = calloc(nc, 8);
            for (uint32_t i = 0; i < oc; i++)
                if (C.sset[i]) {
                    uint32_t j = dg_ph(C.sset[i]) & (nc - 1);
                    while (ns[j]) j = (j + 1) & (nc - 1);
                    ns[j] = C.sset[i];
                }
            free(C.sset);
            C.sset = ns, C.capsset = nc;
        }
        uint32_t j = dg_ph(a) & (C.capsset - 1);
        int seen = 0;
        for (; C.sset[j]; j = (j + 1) & (C.capsset - 1))
            if (C.sset[j] == a) { seen = 1; break; }
        if (seen) continue;
        if (!mem_guest_readable(a, DG_PAGE)) continue;   // (the range's own bytes are; a partial page may not be)
        C.sset[j] = a, C.nsset++;
        uint32_t id = dg_page_content((const uint8_t *)(uintptr_t)a);
        if (C.nsp == C.capsp) {
            C.capsp = C.capsp ? C.capsp * 2 : 4096;
            C.saddr = realloc(C.saddr, 8ull * C.capsp);
            C.sid = realloc(C.sid, 4ull * C.capsp);
        }
        C.saddr[C.nsp] = a, C.sid[C.nsp++] = id;
    }
}

// ================================================================ capture: images
static uint32_t dg_mip(uint32_t x, uint32_t l) { x >>= l; return x ? x : 1; }
typedef struct {
    uint64_t addr;
    nvn_texdesc desc;
    int32_t vkfmt;
    uint32_t w, h, depth3d, levels, layers, aspect, samples, texel_d, texel_s;
    uint32_t blk;   // block-compressed in Vulkan (BCn, ETC2, ASTC the GPU samples): block width | height << 8; texel_d: bytes a block
    uint64_t bytes;
} DgImg;

// Block-compressed Vulkan formats (BCn, ETC2 / EAC, ASTC): bytes a block and its size; 0 for others
static uint32_t dg_vk_block(VkFormat f, uint32_t *bw, uint32_t *bh) {
    static const uint8_t astc[14][2] = {{4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6}, {8, 8}, {10, 5}, {10, 6},
                                        {10, 8}, {10, 10}, {12, 10}, {12, 12}};
    *bw = *bh = 4;
    if (f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_BC1_RGBA_SRGB_BLOCK) return 8;
    if (f >= VK_FORMAT_BC2_UNORM_BLOCK && f <= VK_FORMAT_BC3_SRGB_BLOCK) return 16;
    if (f == VK_FORMAT_BC4_UNORM_BLOCK || f == VK_FORMAT_BC4_SNORM_BLOCK) return 8;
    if (f >= VK_FORMAT_BC5_UNORM_BLOCK && f <= VK_FORMAT_BC7_SRGB_BLOCK) return 16;
    if (f >= VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK && f <= VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK) return 8;
    if (f == VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK || f == VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK) return 16;
    if (f == VK_FORMAT_EAC_R11_UNORM_BLOCK || f == VK_FORMAT_EAC_R11_SNORM_BLOCK) return 8;
    if (f == VK_FORMAT_EAC_R11G11_UNORM_BLOCK || f == VK_FORMAT_EAC_R11G11_SNORM_BLOCK) return 16;
    if (f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) {
        int i = (f - VK_FORMAT_ASTC_4x4_UNORM_BLOCK) / 2;
        *bw = astc[i][0], *bh = astc[i][1];
        return 16;
    }
    *bw = *bh = 1;
    return 0;
}

// Bytes of one level of one layer and aspect (tb: bytes a texel, or a block): block-compressed images in whole blocks
static uint64_t dg_img_level_bytes(const DgImg *o, uint32_t l, uint32_t tb) {
    uint32_t w = dg_mip(o->w, l), h = o->h > 1 ? dg_mip(o->h, l) : 1, d = dg_mip(o->depth3d, l);
    uint32_t bw = o->blk & 0xff, bh = o->blk >> 8 & 0xff;
    if (o->blk) w = (w + bw - 1) / bw, h = (h + bh - 1) / bh;
    return (uint64_t)w * h * d * tb;
}

static uint64_t dg_img_layout(const VTex *v, DgImg *o) {   // bytes; 0: not captured as an image
    memset(o, 0, sizeof *o);
    o->addr = v->addr, o->desc = v->desc, o->vkfmt = (int32_t)v->tf.vk;
    o->w = v->w ? v->w : 1, o->h = v->type == VK_IMAGE_TYPE_1D ? 1 : v->h ? v->h : 1, o->depth3d = v->depth3d ? v->depth3d : 1;
    o->levels = v->img_levels ? v->img_levels : 1, o->layers = v->layers ? v->layers : 1, o->aspect = v->aspect;
    o->samples = (uint32_t)v->samples;
    if (v->samples > 1) return 0;
    // Block-compressed images too: their storage in guest memory is not what they hold when the game filled them with
    // GPU copies (the image is written, the storage stays as it was), so a replay made from the storage samples garbage.
    // (ASTC decoded on the CPU is an RGBA8 image here: captured as one.)
    uint32_t bw, bh, bpb = dg_vk_block(v->tf.vk, &bw, &bh);
    if (bpb) {   // (the Vulkan format's blocks: ASTC re-encoded to BC3 has 4x4 blocks, not the NVN format's)
        if (!(v->aspect & VK_IMAGE_ASPECT_COLOR_BIT)) return 0;
        o->texel_d = bpb, o->blk = bw | bh << 8;
    } else if (v->aspect & VK_IMAGE_ASPECT_COLOR_BIT) o->texel_d = dg_texel(v->tf.vk, VK_IMAGE_ASPECT_COLOR_BIT);
    else {
        if (v->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) o->texel_d = dg_texel(v->tf.vk, VK_IMAGE_ASPECT_DEPTH_BIT);
        if (v->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) o->texel_s = 1;
        if ((v->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && !o->texel_d) return 0;
    }
    if ((v->aspect & VK_IMAGE_ASPECT_COLOR_BIT) && !o->texel_d) return 0;
    uint64_t b = 0;
    for (uint32_t l = 0; l < o->levels; l++)
        b += o->layers * (dg_img_level_bytes(o, l, o->texel_d) + dg_img_level_bytes(o, l, o->texel_s));
    return o->bytes = b;
}

// One image's contents (every level, layer and aspect) into an IMAG chunk. Nothing is recording when called.
static void dg_snap_image(VTex *v) {
    DgImg hd;
    uint64_t bytes = dg_img_layout(v, &hd);
    if (!bytes || !v->img) {
        C.img_skipped++;
        if (v->img) {   // its storage instead (MSAA, a format without a texel size here)
            nvn_texlayout L;
            nvn_tex_layout(&v->desc, &L);
            if (!nvn_gpu_only(v->addr) && guest_src(v->addr, L.size)) dg_mem_read(v->addr, L.size);
        }
        return;
    }
    if (C.img_bytes + bytes > (1500ull << 20)) {   // budget
        C.img_skipped++;
        if (!C.full) rt_log("diag: capture: image budget reached (1500 MiB): image %#llx not captured", (unsigned long long)v->addr);
        return;
    }
    uint8_t *buf = malloc(sizeof hd + bytes);
    if (!buf) { C.img_skipped++; return; }
    memcpy(buf, &hd, sizeof hd);
    uint64_t at = sizeof hd;
    cb_begin();
    barrier();
    for (uint32_t l = 0; l < hd.levels; l++) {
        uint32_t w = dg_mip(hd.w, l), h = hd.h > 1 ? dg_mip(hd.h, l) : 1, d = dg_mip(hd.depth3d, l);
        for (uint32_t y = 0; y < hd.layers; y++)
            for (int asp = 0; asp < 2; asp++) {
                VkImageAspectFlags a = v->aspect & VK_IMAGE_ASPECT_COLOR_BIT ? VK_IMAGE_ASPECT_COLOR_BIT
                                       : asp == 0 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT;
                uint32_t tb = a == VK_IMAGE_ASPECT_STENCIL_BIT ? hd.texel_s : hd.texel_d;
                if ((asp == 1 && (v->aspect & VK_IMAGE_ASPECT_COLOR_BIT)) || !(v->aspect & a) || !tb) continue;
                uint64_t n = dg_img_level_bytes(&hd, l, tb);
                VkBuffer sb;
                uint64_t so;
                uint8_t *p = stage_al(n, 16, &sb, &so);
                VkBufferImageCopy bic = {so, 0, 0, {a, l, y, 1}, {0, 0, 0}, {w, h, d}};
                vkCmdCopyImageToBuffer(g_cb, v->img, VK_IMAGE_LAYOUT_GENERAL, sb, 1, &bic);
                readback_add((Readback){buf + at, p, 1, n, n, n, 0});
                at += n;
            }
    }
    barrier();
    cb_flush();
    dg_chunk("IMAG", buf, sizeof hd + bytes, 1);
    free(buf);
    C.images++;
    C.img_bytes += bytes;
}

// ================================================================ pass thumbnails
// Colour: the level / layer blitted into a small RGBA8 image (at most 480 wide); depth: read back and shown as grey
// over its own range. PNG files of the captured frame in <capture>/passes/.
static VkImage g_dg_th;
static VkDeviceMemory g_dg_thm;
#define DG_TH 480
static int dg_thumb_color(VTex *v, uint32_t lv, uint32_t ly, const char *path) {
    if (!v->blit_src || v->samples > 1 || !(v->aspect & VK_IMAGE_ASPECT_COLOR_BIT) || v->is_int) return 0;
    if (!g_dg_th) {
        VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R8G8B8A8_UNORM;
        ici.extent = (VkExtent3D){DG_TH, DG_TH, 1};
        ici.mipLevels = ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (vkCreateImage(g.dev, &ici, NULL, &g_dg_th) != VK_SUCCESS) return g_dg_th = VK_NULL_HANDLE, 0;
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(g.dev, g_dg_th, &mr);
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, (uint32_t)pick_memory(mr.memoryTypeBits, 0)};
        VKCHECK(vkAllocateMemory(g.dev, &mai, NULL, &g_dg_thm));
        VKCHECK(vkBindImageMemory(g.dev, g_dg_th, g_dg_thm, 0));
        cb_begin();
        VkImageMemoryBarrier ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_MEMORY_WRITE_BIT,
                                   VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED,
                                   VK_QUEUE_FAMILY_IGNORED, g_dg_th, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(g_cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
    }
    uint32_t w = dg_mip(v->w, lv), h = v->type == VK_IMAGE_TYPE_1D ? 1 : dg_mip(v->h, lv);
    uint32_t tw = w > DG_TH ? DG_TH : w, th = (uint32_t)((uint64_t)h * tw / w);
    if (th > DG_TH) th = DG_TH, tw = (uint32_t)((uint64_t)w * th / h);
    if (!tw) tw = 1;
    if (!th) th = 1;
    int is3d = v->type == VK_IMAGE_TYPE_3D;
    VkFormatProperties fp = vk_format_props(v->tf.vk);
    VkFilter filt = fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkImageBlit bl = {{VK_IMAGE_ASPECT_COLOR_BIT, lv, is3d ? 0 : ly, 1},
                      {{0, 0, is3d ? (int32_t)ly : 0}, {(int32_t)w, (int32_t)h, is3d ? (int32_t)ly + 1 : 1}},
                      {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)tw, (int32_t)th, 1}}};
    cb_begin();
    barrier();
    vkCmdBlitImage(g_cb, v->img, VK_IMAGE_LAYOUT_GENERAL, g_dg_th, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, filt);
    barrier();
    VkBuffer sb;
    uint64_t so;
    uint8_t *p = stage((uint64_t)tw * th * 4, &sb, &so);
    VkBufferImageCopy bic = {so, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {tw, th, 1}};
    vkCmdCopyImageToBuffer(g_cb, g_dg_th, VK_IMAGE_LAYOUT_GENERAL, sb, 1, &bic);
    uint8_t *out = malloc((size_t)tw * th * 4);
    if (!out) return 0;
    dg_read_staged(out, p, (uint64_t)tw * th * 4);
    for (uint64_t k = 0; k < (uint64_t)tw * th; k++) out[k * 4 + 3] = 255;
    int ok = png_write(path, out, tw, th);
    free(out);
    return ok;
}
static int dg_thumb_depth(VTex *v, uint32_t lv, uint32_t ly, const char *path) {
    if (v->samples > 1 || !(v->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return 0;
    uint32_t tb = dg_texel(v->tf.vk, VK_IMAGE_ASPECT_DEPTH_BIT);
    if (tb != 4 && tb != 2) return 0;
    uint32_t w = dg_mip(v->w, lv), h = dg_mip(v->h, lv);
    uint64_t n = (uint64_t)w * h * tb;
    cb_begin();
    barrier();
    VkBuffer sb;
    uint64_t so;
    uint8_t *p = stage(n, &sb, &so);
    VkBufferImageCopy bic = {so, 0, 0, {VK_IMAGE_ASPECT_DEPTH_BIT, lv, ly, 1}, {0, 0, 0}, {w, h, 1}};
    vkCmdCopyImageToBuffer(g_cb, v->img, VK_IMAGE_LAYOUT_GENERAL, sb, 1, &bic);
    uint8_t *raw = malloc(n);
    if (!raw) return 0;
    dg_read_staged(raw, p, n);
    float lo = 1e30f, hi = -1e30f;
    for (uint64_t i = 0; i < (uint64_t)w * h; i++) {
        float d;
        if (tb == 2) { uint16_t u; memcpy(&u, raw + 2 * i, 2); d = u / 65535.0f; }
        else if (v->tf.vk == VK_FORMAT_X8_D24_UNORM_PACK32 || v->tf.vk == VK_FORMAT_D24_UNORM_S8_UINT) {
            uint32_t u; memcpy(&u, raw + 4 * i, 4); d = (u & 0xffffff) / 16777215.0f;
        } else memcpy(&d, raw + 4 * i, 4);
        if (d > 0.0f && d < 1.0f) { if (d < lo) lo = d; if (d > hi) hi = d; }
    }
    if (hi <= lo) lo = 0, hi = 1;
    uint32_t tw = w > DG_TH ? DG_TH : w, th = (uint32_t)((uint64_t)h * tw / w);
    if (!th) th = 1;
    uint8_t *out = malloc((size_t)tw * th * 4);
    for (uint32_t y = 0; y < th; y++)
        for (uint32_t x = 0; x < tw; x++) {
            uint64_t i = (uint64_t)(y * h / th) * w + x * w / tw;
            float d;
            if (tb == 2) { uint16_t u; memcpy(&u, raw + 2 * i, 2); d = u / 65535.0f; }
            else if (v->tf.vk == VK_FORMAT_X8_D24_UNORM_PACK32 || v->tf.vk == VK_FORMAT_D24_UNORM_S8_UINT) {
                uint32_t u; memcpy(&u, raw + 4 * i, 4); d = (u & 0xffffff) / 16777215.0f;
            } else memcpy(&d, raw + 4 * i, 4);
            float t = (d - lo) / (hi - lo);
            uint8_t g8 = (uint8_t)(t < 0 ? 0 : t > 1 ? 255 : t * 255.0f);
            uint8_t *q = out + ((uint64_t)y * tw + x) * 4;
            q[0] = q[1] = q[2] = g8, q[3] = 255;
            if (d <= 0.0f) q[0] = 0, q[1] = 0, q[2] = 64;          // cleared to 0 (reverse Z: far): dark blue
            else if (d >= 1.0f) q[0] = 64, q[1] = 0, q[2] = 0;     // cleared to 1: dark red
        }
    int ok = png_write(path, out, tw, th);
    free(out), free(raw);
    return ok;
}
// NaN / Inf pixels of a float colour target's level / layer (full size, read back): adds to the pass's counts
static void dg_nan_scan(VTex *v, uint32_t lv, uint32_t ly, int t, DgPass *p) {
    VkFormat f = v->tf.vk;
    uint32_t tb = f == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : f == VK_FORMAT_R16G16_SFLOAT ? 4 : f == VK_FORMAT_R16_SFLOAT ? 2
                : f == VK_FORMAT_R32G32B32A32_SFLOAT ? 16 : f == VK_FORMAT_R32G32_SFLOAT ? 8 : f == VK_FORMAT_R32_SFLOAT ? 4
                : f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ? 4 : 0;
    if (!tb || v->samples > 1 || !(v->aspect & VK_IMAGE_ASPECT_COLOR_BIT)) return;
    int is3d = v->type == VK_IMAGE_TYPE_3D;
    uint32_t w = dg_mip(v->w, lv), h = v->type == VK_IMAGE_TYPE_1D ? 1 : dg_mip(v->h, lv);
    uint64_t n = (uint64_t)w * h * tb;
    if (n > (64ull << 20)) return;
    cb_begin();
    barrier();
    VkBuffer sb;
    uint64_t so;
    uint8_t *src = stage_al(n, 16, &sb, &so);
    VkBufferImageCopy bic = {so, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, lv, is3d ? 0 : ly, 1}, {0, 0, is3d ? (int32_t)ly : 0}, {w, h, 1}};
    vkCmdCopyImageToBuffer(g_cb, v->img, VK_IMAGE_LAYOUT_GENERAL, sb, 1, &bic);
    uint8_t *b = malloc(n);
    if (!b) return;
    dg_read_staged(b, src, n);
    uint32_t half = tb == 8 || (tb == 4 && f == VK_FORMAT_R16G16_SFLOAT) || tb == 2, comps = 0;
    if (f == VK_FORMAT_B10G11R11_UFLOAT_PACK32) comps = 1;
    else comps = half ? tb / 2 : tb / 4;
    for (uint64_t i = 0; i < (uint64_t)w * h; i++) {
        int nan = 0, inf = 0;
        const uint8_t *q = b + i * tb;
        if (f == VK_FORMAT_B10G11R11_UFLOAT_PACK32) {
            uint32_t x;
            memcpy(&x, q, 4);
            uint32_t c[3] = {x & 0x7ff, x >> 11 & 0x7ff, x >> 22};   // 5-bit exponents at bits 6 / 6 / 5 of each
            for (int k = 0; k < 3; k++) {
                uint32_t mb = k < 2 ? 6 : 5, e = c[k] >> mb, m = c[k] & ((1u << mb) - 1);
                if (e == 31) nan |= m != 0, inf |= m == 0;
            }
        } else if (half) {
            for (uint32_t k = 0; k < comps; k++) {
                uint16_t hv;
                memcpy(&hv, q + 2 * k, 2);
                if ((hv & 0x7c00) == 0x7c00) nan |= (hv & 0x3ff) != 0, inf |= (hv & 0x3ff) == 0;
            }
        } else {
            for (uint32_t k = 0; k < comps; k++) {
                uint32_t fv;
                memcpy(&fv, q + 4 * k, 4);
                if ((fv & 0x7f800000u) == 0x7f800000u) nan |= (fv & 0x7fffffu) != 0, inf |= (fv & 0x7fffffu) == 0;
            }
        }
        int32_t x = (int32_t)(i % w), y = (int32_t)(i / w);
        if (x < p->ax0 || x >= p->ax1 || y < p->ay0 || y >= p->ay1) {   // (not written by the pass: counted apart)
            p->nan_out += (uint32_t)nan, p->inf_out += (uint32_t)inf;
            continue;
        }
        if (nan && p->nan_t < 0) p->nan_t = (int8_t)t, p->nan_x = (uint16_t)x, p->nan_y = (uint16_t)y;
        p->nan_px += (uint32_t)nan, p->inf_px += (uint32_t)inf;
    }
    free(b);
}

static void dg_thumbs(int pi, DgPass *p) {
    char path[400];
    p->nan_t = -1;
    for (int i = 0; i < p->nc && i < 8; i++)
        if (p->ct[i]) {
            snprintf(path, sizeof path, "%s/passes/p%04d_c%d.png", C.dir, pi, i);
            C.thumbs += dg_thumb_color(p->ct[i], p->lv[i], p->ly[i], path);
            dg_nan_scan(p->ct[i], p->lv[i], p->ly[i], i, p);
        }
    if (p->dt) {
        snprintf(path, sizeof path, "%s/passes/p%04d_depth.png", C.dir, pi);
        C.thumbs += dg_thumb_depth(p->dt, p->dlv, p->dly, path);
    }
    p->thumb_pending = 0;
}

// ================================================================ hooks: passes, draws, skips
static void dg_pass_begin(void) {
    DgFrame *f = dg_frame();
    if (C.state == DGC_REC && f->npass > 0 && f->npass <= DG_MAXPASS && f->pass[f->npass - 1].thumb_pending && !g_in_run)
        dg_thumbs(f->npass, &f->pass[f->npass - 1]);   // (the pass before ended inside cb_run)
    int pi = f->npass++;
    if (pi >= DG_MAXPASS) return;
    DgPass *p = &f->pass[pi];
    memset(p, 0, sizeof *p);
    p->nc = S.ncolor;
    for (int i = 0; i < S.ncolor && i < 8; i++) {
        p->ct[i] = S.ct[i];
        uint32_t nl;
        view_of(&S.rt.cview[i], S.rt.has_cview[i], &p->lv[i], &p->ly[i], &nl);
        if (S.ct[i] && !p->fmt0) p->fmt0 = S.ct[i]->fmt;
    }
    p->dt = S.dt;
    if (S.dt) {
        uint32_t nl;
        view_of(&S.rt.dview, S.rt.has_dview, &p->dlv, &p->dly, &nl);
    }
    p->w = S.pass_w, p->h = S.pass_h;
    if (g_dg_timing && g_dgq) {
        vkCmdResetQueryPool(g_cb, g_dgq, 2u * (uint32_t)pi, 2);
        vkCmdWriteTimestamp(g_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_dgq, 2u * (uint32_t)pi);
    }
}

static void dg_pass_end(void) {
    DgFrame *f = dg_frame();
    int pi = f->npass - 1;
    if (pi < 0 || pi >= DG_MAXPASS) return;
    if (g_dg_timing && g_dgq) vkCmdWriteTimestamp(g_cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_dgq, 2u * (uint32_t)pi + 1);
    if (C.state == DGC_REC && dg_cfg()->capture_passes) {
        if (g_in_run) f->pass[pi].thumb_pending = 1;   // (cb_run ends the pass: taken at the next safe point)
        else dg_thumbs(pi + 1, &f->pass[pi]);
    }
}

// A texture a stage samples, for the draw list: "id 12 0x22 256x256 t2 ASTC native"
static void dg_tex_desc(uint32_t id, uint32_t type, char *buf, size_t n) {
    const TexReg *r = tex_reg(id);
    if (!r) { snprintf(buf, n, "id %u unregistered", id); return; }
    TexVkFormat tf;
    int mapped = tex_vk_format(r->t.d.format, &tf);
    VTex **s = tex_slot((uintptr_t)r->t.mem, &r->t.d);
    int astc = r->t.d.format >= 0x79 && r->t.d.format <= 0x94;
    char nofmt[160];
    snprintf(nofmt, sizeof nofmt, "NO VULKAN FORMAT (%s): reads 0 (dummy)", tf.reason ? tf.reason : "?");
    const char *path = !mapped ? nofmt : tf.astc_bw ? (dg_cfg()->astc == 2 ? "ASTC not decoded (zeros)" : "ASTC CPU-decoded")
                       : astc ? "ASTC sampled by the driver" : tf.ideal != tf.vk ? "fallback format" : "";
    // reg_view's fit test (a mismatch binds the zero dummy)
    const VTex *v = *s;
    const char *fit = "";
    if (v && v->img) {
        VkImageViewType vt = view_type_of(type);
        int ok = vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? v->type == VK_IMAGE_TYPE_1D
                 : vt == VK_IMAGE_VIEW_TYPE_3D ? v->type == VK_IMAGE_TYPE_3D
                 : vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY ? v->cube
                 : v->type == VK_IMAGE_TYPE_2D;
        if (((type & 0x200) != 0) != (v->samples > 1)) ok = 0;
        if (!ok) fit = " VIEW TYPE MISMATCH: reads 0 (dummy)";
    }
    snprintf(buf, n, "id %u fmt %#x %ux%ux%u t%d @%#llx vk %d%s%s%s%s", id, r->t.d.format, r->t.d.width, r->t.d.height,
             r->t.d.depth, r->t.d.target, (unsigned long long)(uintptr_t)r->t.mem, (int)tf.vk, *path ? " " : "", path,
             v && v->img ? "" : " (no image yet: made at the bind)", fit);
}

// x0, y0, x1, y1 a draw writes: its viewport (the pass when it has none) within the scissor and the pass
static void dg_draw_rect(int32_t r[4]) {
    float x = 0, y = 0, w = (float)S.pass_w, h = (float)S.pass_h;
    if (S.has_vp && S.vp[2] > 0 && S.vp[3] > 0) x = S.vp[0], y = S.vp[1], w = S.vp[2], h = S.vp[3];
    VkRect2D sc = scissor_rect();
    double x0 = floor(x), y0 = floor(y), x1 = ceil(x + w), y1 = ceil(y + h);
    if (x0 < sc.offset.x) x0 = sc.offset.x;
    if (y0 < sc.offset.y) y0 = sc.offset.y;
    if (x1 > (double)sc.offset.x + sc.extent.width) x1 = (double)sc.offset.x + sc.extent.width;
    if (y1 > (double)sc.offset.y + sc.extent.height) y1 = (double)sc.offset.y + sc.extent.height;
    r[0] = (int32_t)x0, r[1] = (int32_t)y0, r[2] = (int32_t)(x1 > x0 ? x1 : x0), r[3] = (int32_t)(y1 > y0 ? y1 : y0);
}

static void dg_draw_line(const GfxShader *vs, const GfxShader *fs, int indexed, int count, int instances, int prim,
                         int hidden, DgFrame *f) {
    char vk_[17], fk[17] = "-";
    dg_hex(gfx_shader_key(vs), 8, vk_);
    if (fs) dg_hex(gfx_shader_key(fs), 8, fk);
    dg_text(&C.draws, &C.ndraws, &C.capdraws,
            "p%04d d%05d %s vs %s fs %s prim %d %s count %d inst %d | depth test %d write %d func %d | stencil %d | cull %d "
            "| colour %d mask %#x blend %#x",
            f->npass, f->draws, hidden ? "HIDDEN" : "drawn", vk_, fk, prim, indexed ? "indexed" : "arrays", count, instances,
            S.ds.dt, S.ds.dw, S.ds.df, S.ds.st, S.poly.cull, S.ncolor, S.chmask.mask, S.color.blend_en);
    for (int i = 0; i < S.ncolor && i < 8; i++)
        if (S.color.blend_en >> i & 1)
            dg_text(&C.draws, &C.ndraws, &C.capdraws, " [rt%d rgb %d*src %d %d*dst, a %d %d %d]", i, (int)S.blend[i].src_rgb,
                    (int)S.blend[i].eq_rgb, (int)S.blend[i].dst_rgb, (int)S.blend[i].src_a, (int)S.blend[i].eq_a,
                    (int)S.blend[i].dst_a);
    if (S.color.logic_op != NVN_LOGIC_OP_COPY) dg_text(&C.draws, &C.ndraws, &C.capdraws, " logic op %d (not applied)", S.color.logic_op);
    if (S.color.alpha_func != NVN_ALPHA_FUNC_ALWAYS && S.color.alpha_func)
        dg_text(&C.draws, &C.ndraws, &C.capdraws, " alpha test %d (not applied)", S.color.alpha_func);
    int32_t r[4];
    dg_draw_rect(r);
    dg_text(&C.draws, &C.ndraws, &C.capdraws, " | area %d,%d-%d,%d of %ux%u", r[0], r[1], r[2], r[3], S.pass_w, S.pass_h);
    dg_text(&C.draws, &C.ndraws, &C.capdraws, "\n");
    for (int k = 0; k < 2; k++) {   // the textures each stage samples (non-pool slots; pool arrays: the count)
        const GfxShader *sh = k ? fs : vs;
        if (!sh) continue;
        int st_ = k ? NVN_SHADER_STAGE_FRAGMENT : NVN_SHADER_STAGE_VERTEX;
        const GfxShaderRes *r;
        int n = gfx_shader_resources(sh, GFX_RES_TEX, &r);
        for (int i = 0; i < n; i++) {
            char d[200];
            if (r[i].slot < 0 || r[i].slot >= 128) {
                dg_text(&C.draws, &C.ndraws, &C.capdraws, "      %s tex binding %u: pool array of %u\n", k ? "fs" : "vs",
                        r[i].binding, r[i].count);
                continue;
            }
            uint64_t h = S.tex[st_][r[i].slot];
            if (!h) { dg_text(&C.draws, &C.ndraws, &C.capdraws, "      %s tex slot %d: unbound (dummy: reads 0)\n", k ? "fs" : "vs", r[i].slot); continue; }
            dg_tex_desc((uint32_t)(h & 0xfffff), r[i].type, d, sizeof d);
            dg_text(&C.draws, &C.ndraws, &C.capdraws, "      %s tex slot %d type %#x: %s, sampler %u\n", k ? "fs" : "vs",
                    r[i].slot, r[i].type, d,
                    (unsigned)((r[i].samp_slot >= 0 && r[i].samp_slot < 32 ? S.samp[st_][r[i].samp_slot] : h) >> 20 & 0xfff));
        }
    }
}

// FF_DIAG_DUMP_DRAW=<n>[,<n>...] (a capture's replay; n as in draws.txt dNNNNN): the uniform and storage buffers draw n
// binds, as floats (and hex), into <FF_DIAG_DUMP_DIR or the data folder>/draw_NNNNN.txt, once per draw number. For
// matrices the shaders read: LocalToWorld against PreviousLocalToWorld, ViewProj against PrevViewProj (velocity).
static void dg_dump_draw(const GfxShader *vs, const GfxShader *fs, int n) {
    static int nd = -1, want[16];
    static uint16_t done[16];
    if (nd < 0) {
        nd = 0;
        const char *e = plat_getenv("FF_DIAG_DUMP_DRAW");
        for (const char *p = e; p && *p && nd < 16;) {
            int v = atoi(p);
            if (v > 0) want[nd++] = v;
            while (*p && *p != ',') p++;
            if (*p) p++;
        }
    }
    int k = -1;
    for (int i = 0; i < nd; i++)
        if (want[i] == n && !done[i]) k = i;
    if (k < 0) return;
    done[k] = 1;
    const char *d = plat_getenv("FF_DIAG_DUMP_DIR");
    char path[512], vk_[17], fk[17] = "-";
    snprintf(path, sizeof path, "%s/draw_%05d.txt", d && *d ? d : diag_data_dir(), n);
    FILE *o = fopen(path, "w");
    if (!o) return;
    dg_hex(gfx_shader_key(vs), 8, vk_);
    if (fs) dg_hex(gfx_shader_key(fs), 8, fk);
    fprintf(o, "draw %d: vs %s fs %s, pass %d\n", n, vk_, fk, dg_frame()->npass);
    static const char *nm[6] = {"vertex", "fragment", "geometry", "tess control", "tess eval", "compute"};
    for (int s = 0; s < 6; s++)
        for (int kind = 0; kind < 2; kind++)
            for (int j = 0; j < (kind ? 16 : 18); j++) {
                const p_bind_buf *b = kind ? &S.ssbo[s][j] : &S.ubo[s][j];
                if (!b->addr || !b->size) continue;
                uint64_t sz = b->size > 4096 ? 4096 : b->size;
                const uint8_t *g = guest_src(b->addr, sz);
                fprintf(o, "\n%s %s %d at %#llx, %llu bytes%s\n", nm[s], kind ? "storage buffer" : "uniform buffer c",
                        kind ? j : j + 3, (unsigned long long)b->addr, (unsigned long long)b->size,
                        !g ? " (not readable)" : b->size > sz ? " (first 4 KiB)" : "");
                for (uint64_t o16 = 0; g && o16 + 16 <= sz; o16 += 16) {
                    float v[4];
                    uint32_t u[4];
                    memcpy(v, g + o16, 16), memcpy(u, g + o16, 16);
                    fprintf(o, "  +%04llx  %14.6g %14.6g %14.6g %14.6g   %08x %08x %08x %08x\n", (unsigned long long)o16, v[0],
                            v[1], v[2], v[3], u[0], u[1], u[2], u[3]);
                }
            }
    fclose(o);
    rt_log("diag: draw %d's buffers: %s", n, path);
}

static int dg_draw(const GfxShader *vs, const GfxShader *fs, int indexed, int count, int instances, int prim) {
    DgFrame *f = dg_frame();
    const DiagCfg *c = dg_cfg();
    f->draws++;
    dg_dump_draw(vs, fs, f->draws);
    DgPass *p = f->npass > 0 && f->npass <= DG_MAXPASS ? &f->pass[f->npass - 1] : NULL;
    if (p) p->draws++;
    int fi = -1;
    if (fs) {
        for (int i = 0; i < f->nfs; i++)
            if (f->fs[i].s == fs) { fi = i; break; }
        if (fi < 0 && f->nfs < DG_MAXFS) {
            fi = f->nfs++;
            f->fs[fi].s = fs, f->fs[fi].draws = 0, f->fs[fi].first_pass = f->npass;
            memcpy(f->fs[fi].key, gfx_shader_key(fs), 8);
        }
        if (fi >= 0) f->fs[fi].draws++;
    }
    int hide = 0;
    if (c->hide_pass && f->npass == c->hide_pass) hide = 1;
    if (c->hide_fs && fs) {
        const DgFrame *l = &g_dgf[1 - g_dgcur];
        if (c->hide_fs <= l->nfs && l->fs[c->hide_fs - 1].s == fs) hide = 1;
    }
    for (int i = 0; i < c->nhide_shader && !hide; i++) {
        char vk_[17], fk[17] = "";
        dg_hex(gfx_shader_key(vs), 8, vk_);
        if (fs) dg_hex(gfx_shader_key(fs), 8, fk);
        size_t n = strlen(c->hide_shader[i]);
        if (!strncmp(vk_, c->hide_shader[i], n) || (fs && !strncmp(fk, c->hide_shader[i], n))) hide = 1;
    }
    if (hide) {
        f->hidden++;
        if (p) p->hidden++;
    }
    if (p && !hide) {   // the drawn area: viewport (rows y .. y+h either origin) and scissor, as draw_real sets them
        int32_t r[4];
        dg_draw_rect(r);
        if (r[2] > r[0] && r[3] > r[1]) {
            if (p->ax1 <= p->ax0 || p->ay1 <= p->ay0) memcpy(&p->ax0, r, sizeof r);
            else {
                if (r[0] < p->ax0) p->ax0 = r[0];
                if (r[1] < p->ay0) p->ay0 = r[1];
                if (r[2] > p->ax1) p->ax1 = r[2];
                if (r[3] > p->ay1) p->ay1 = r[3];
            }
        }
    }
    if (C.state == DGC_REC) dg_draw_line(vs, fs, indexed, count, instances, prim, hide, f);
    return hide;
}

static void dg_skip(int why) {
    DgFrame *f = dg_frame();
    f->skipped++;
    if (f->npass > 0 && f->npass <= DG_MAXPASS) f->pass[f->npass - 1].skipped++;
    if (C.state == DGC_REC)
        dg_text(&C.draws, &C.ndraws, &C.capdraws, "p%04d   -   SKIPPED: %s (vs code %#llx len %u, fs code %#llx len %u)%s\n",
                f->npass, why >= 0 && why < FB_N ? fb_names[why] : "?", (unsigned long long)(uintptr_t)S.sh[0].code,
                S.sh[0].len, (unsigned long long)(uintptr_t)S.sh[1].code, S.sh[1].len,
                dg_markers() ? " (drawn by the debug shaders: diag_skip_markers)" : "");
}

// ================================================================ hooks: images, releases, ASTC
static void dg_tex_touch(VTex *v, int fresh) {
    if (!v) return;
    if (C.state == DGC_WARM) {
        dg_set_add(&C.touch, &C.ntouch, &C.captouch, v);
    } else if (C.state == DGC_REC && !dg_set_has(C.snap, C.capsnap, v)) {
        dg_set_add(&C.snap, &C.nsnap, &C.capsnap, v);
        // not captured at the frame start: the replay makes it from its storage (fresh images are made from it here)
        nvn_texlayout L;
        nvn_tex_layout(&v->desc, &L);
        if (!nvn_gpu_only(v->addr) && guest_src(v->addr, L.size)) dg_mem_read(v->addr, L.size);
        if (!fresh && C.missed < 8) C.missed_addr[C.missed] = v->addr, C.missed_fmt[C.missed] = v->fmt;
        if (!fresh) C.missed++;
    }
}

static void dg_tex_release(const tex_t *t) {
    if (C.state != DGC_REC || !t) return;
    dg_chunk("RELS", t, sizeof *t, 0);
}

// ASTC decoded on the CPU into the RGBA8 image (tex_astc.c), level by level and layer by layer
static int dg_astc_upload(VTex *v) {
    if (dg_cfg()->astc == 2 || !v->tf.astc_bw || v->samples > 1 || nvn_gpu_only(v->addr)) return 0;
    nvn_texlayout L;
    nvn_tex_layout(&v->desc, &L);
    if (!cpu_src(v->addr, L.size)) return 0;
    uint32_t bw = v->tf.astc_bw, bh = v->tf.astc_bh;
    uint32_t levels = v->img_levels ? v->img_levels : 1, layers = v->layers ? v->layers : 1;
    static uint8_t *tmp;
    static uint64_t tcap;
    static int logged;
    if (!logged++) rt_log("diag: ASTC textures decoded on the CPU (diag_astc %s; first %ux%u %ux%u blocks)",
                          dg_cfg()->astc == 1 ? "cpu" : "auto", v->w, v->h, bw, bh);
    barrier();
    for (uint32_t l = 0; l < levels; l++) {
        uint32_t w = dg_mip(v->w, l), h = v->type == VK_IMAGE_TYPE_1D ? 1 : dg_mip(v->h, l), dz = dg_mip(v->depth3d, l);
        uint32_t bx = (w + bw - 1) / bw, by = (h + bh - 1) / bh;
        uint64_t pitch = (uint64_t)bx * 16, blocks = pitch * by * dz, out = (uint64_t)w * h * 4 * dz;
        if (blocks > tcap) tmp = realloc(tmp, tcap = blocks);
        for (uint32_t y = 0; y < layers; y++) {
            VkBuffer sb;
            uint64_t so;
            uint8_t *p = stage(out, &sb, &so);
            if (nvn_deswizzle(&v->desc, l, y, (const void *)(uintptr_t)v->addr, tmp, pitch) != 0) memset(p, 0, out);
            else
                for (uint32_t z = 0; z < dz; z++)
                    astc_decode_ldr(tmp + (uint64_t)z * pitch * by, w, h, bw, bh, v->tf.astc_srgb != 0, p + (uint64_t)z * w * h * 4);
            ff_perf.upload_bytes += out;
            VkBufferImageCopy bic = {so, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, l, y, 1}, {0, 0, 0}, {w, h, dz}};
            vkCmdCopyBufferToImage(g_cb, sb, v->img, VK_IMAGE_LAYOUT_GENERAL, 1, &bic);
        }
    }
    barrier();
    return 1;
}

// ================================================================ hooks: submissions
static void dg_rec_put(const void *p, uint64_t n) {
    if (C.nrec + n > C.caprec) {
        while (C.nrec + n > C.caprec) C.caprec = C.caprec ? C.caprec * 2 : 1 << 20;
        C.rec = realloc(C.rec, C.caprec);
    }
    memcpy(C.rec + C.nrec, p, n);
    C.nrec += n;
}
// One recording's records, pointers made indices; OP_CALL targets join the extra list
static void dg_rec_handle(uint64_t handle) {
    const op_hdr *h0 = nvn_op_first(handle), *h = h0;
    for (int guard = 0; guard < 4000000 && h->op != OP_END; guard++) h = nvn_op_next(h);
    uint64_t n = (uint64_t)((const uint8_t *)h - (const uint8_t *)h0) + h->size;
    dg_rec_put(&n, 8);
    uint64_t at = C.nrec;
    dg_rec_put(h0, n);
    for (uint64_t o = 0; o < n;) {
        op_hdr *r = (op_hdr *)(void *)(C.rec + at + o);
        void *a = r + 1;
        switch (r->op) {
        case OP_SET_RT: {
            p_set_rt *x = a;
            for (int i = 0; i < 8; i++) x->color[i] = (const tex_t *)(uintptr_t)dg_tex_index(x->color[i]);
            x->depth = (const tex_t *)(uintptr_t)dg_tex_index(x->depth);
            break;
        }
        case OP_COPY_B2T: case OP_COPY_T2B: {
            p_copy_b2t *x = a;
            x->tex = (const tex_t *)(uintptr_t)dg_tex_index(x->tex);
            break;
        }
        case OP_COPY_T2T: {
            p_copy_t2t *x = a;
            x->src = (const tex_t *)(uintptr_t)dg_tex_index(x->src);
            x->dst = (const tex_t *)(uintptr_t)dg_tex_index(x->dst);
            break;
        }
        case OP_CLEAR_TEX: {
            p_clear_tex *x = a;
            x->tex = (const tex_t *)(uintptr_t)dg_tex_index(x->tex);
            break;
        }
        case OP_BIND_PROGRAM: {
            p_bind_program *x = a;
            x->prog = x->prog ? (const prog_t *)(uintptr_t)1 : NULL;   // (the replay reads only whether there is one)
            break;
        }
        case OP_SIGNAL_EVENT: {
            p_signal_event *x = a;
            if (x->val) dg_mem_read((uint64_t)(uintptr_t)x->val, 4);
            break;
        }
        case OP_REPORT_COUNTER: dg_mem_read(((p_report_counter *)a)->addr, 16); break;
        case OP_RENDER_COND: dg_mem_read(((p_render_cond *)a)->addr, 32); break;
        case OP_FENCE_SYNC: ((p_fence_sync *)a)->sync = NULL; break;
        case OP_SET_TEX_POOL: case OP_SET_SAMP_POOL: ((p_set_pool *)a)->pool = NULL; break;
        case OP_CALL: {
            p_jump *x = a;
            if (C.nx == C.capx) C.xsrc = realloc(C.xsrc, 8ull * (C.capx = C.capx ? C.capx * 2 : 16));
            C.xsrc[C.nx] = x->target;
            x->target = C.nh + ++C.nx;   // (1-based handle number in the submission's list)
            break;
        }
        default: break;
        }
        if (!r->size) break;
        o += r->size;
    }
}

static void dg_reg_delta(int full) {
    if (!C.treg || C.ntreg < g_ntreg) {
        C.treg = realloc(C.treg, sizeof *C.treg * (g_ntreg ? g_ntreg : 1));
        memset(C.treg + C.ntreg, 0, sizeof *C.treg * (g_ntreg - C.ntreg));
        C.ntreg = g_ntreg;
    }
    if (!C.sreg || C.nsreg < g_nsreg) {
        C.sreg = realloc(C.sreg, sizeof *C.sreg * (g_nsreg ? g_nsreg : 1));
        memset(C.sreg + C.nsreg, 0, sizeof *C.sreg * (g_nsreg - C.nsreg));
        C.nsreg = g_nsreg;
    }
    uint8_t *b = NULL;
    size_t n = 0, cap = 0;
    for (uint32_t i = 0; i < g_ntreg; i++) {
        if (!full && !memcmp(&C.treg[i], &g_treg[i], sizeof *g_treg)) continue;
        if (!full && !g_treg[i].valid && !C.treg[i].valid) continue;
        if (full && !g_treg[i].valid) continue;
        if (n + 4 + sizeof *g_treg > cap) b = realloc(b, cap = cap ? cap * 2 : 1 << 16);
        memcpy(b + n, &i, 4), memcpy(b + n + 4, &g_treg[i], sizeof *g_treg);
        n += 4 + sizeof *g_treg;
        C.treg[i] = g_treg[i];
    }
    if (n) dg_chunk("TREG", b, n, 1);
    n = 0;
    for (uint32_t i = 0; i < g_nsreg; i++) {
        if (!g_sreg[i].valid) continue;
        if (!full && C.sreg[i].valid && !memcmp(&C.sreg[i].p, &g_sreg[i].p, sizeof g_sreg[i].p)) continue;
        if (n + 4 + sizeof(samp_par) > cap) b = realloc(b, cap = cap ? cap * 2 : 1 << 16);
        memcpy(b + n, &i, 4), memcpy(b + n + 4, &g_sreg[i].p, sizeof(samp_par));
        n += 4 + sizeof(samp_par);
        C.sreg[i] = g_sreg[i];
    }
    if (n) dg_chunk("SREG", b, n, 1);
    free(b);
}

static void dg_submit_begin(const uint64_t *handles, int n) {
    dg_race_begin(handles, n);   // (diag_race)
    if (C.state != DGC_REC || !C.f) return;
    for (int i = 0; i < g_npl; i++) dg_mem_read(g_pl[i].a, g_pl[i].n);   // placed pools: the GPU reads them in place
    dg_reg_delta(0);
    C.nrec = 0, C.nh = (uint32_t)n, C.nx = 0;
    for (int i = 0; i < n; i++) dg_rec_handle(handles[i]);
    for (uint32_t i = 0; i < C.nx; i++) dg_rec_handle(C.xsrc[i]);   // (more may join while this runs)
}

static void dg_submit_end(void) {
    dg_race_end();   // (diag_race)
    if (C.state != DGC_REC || !C.f) return;
    dg_text_flush();
    dg_pages_flush();
    uint64_t n = 16 + C.nrec + 8 + (uint64_t)C.nsp * 12;
    uint8_t *b = malloc(n);
    uint32_t hd[4] = {C.nh, C.nx, C.nsp, (uint32_t)C.subs};
    memcpy(b, hd, 16);
    memcpy(b + 16, C.rec, C.nrec);
    uint64_t o = 16 + C.nrec;
    memcpy(b + o, &C.nrec, 8), o += 8;   // (a check)
    for (uint32_t i = 0; i < C.nsp; i++) memcpy(b + o, &C.saddr[i], 8), memcpy(b + o + 8, &C.sid[i], 4), o += 12;
    dg_chunk("SUBM", b, n, 1);
    free(b);
    C.subs++;
    C.nsp = 0;
    memset(C.sset, 0, 8ull * C.capsset);
    C.nsset = 0;
}

// ================================================================ capture start / finish (be_present, under g_lock)
typedef struct {
    char magic[8];
    uint32_t hsize, version;
    uint32_t sz_S, sz_tex, sz_view, sz_samp, sz_treg, sz_desc, sz_setrt, op_count;
    uint32_t origin_upper_left, astc_native, d24_native, placed;
    uint64_t frame, time_ms;
    char build[64];
} DgHdr;

static void dg_capture_start(void) {
    char path[400];
    snprintf(path, sizeof path, "%s/passes", C.dir);
    plat_mkdir_p(path);
    if (!dg_cfg()->capture_data) {   // diag_capture_data off: thumbnails, final image and lists only (no capture.ffcap)
        C.f = NULL, C.nodata = 1;
        C.state = DGC_REC, dg_rec = 0;
        dg_text(&C.passes, &C.npasses, &C.cappasses, "pass  size        targets (NVN format @ address, level/layer)            draws hidden skipped  GPU ms  NaN / Inf pixels\n");
        rt_log("diag: capture %d: pictures and lists only (diag_capture_data off); recording frame %llu", C.index,
               (unsigned long long)st.presents + 1);
        return;
    }
    snprintf(path, sizeof path, "%s/capture.ffcap", C.dir);
    C.f = plat_open(path, 1);
    C.off = 0;
    if (!C.f) {
        C.state = DGC_IDLE, dg_rec = 0;
        diag_capture_done(C.index, NULL, 0, "cannot write capture.ffcap");
        return;
    }
    DgHdr h;
    memset(&h, 0, sizeof h);
    memcpy(h.magic, "FFCAP001", 8);
    h.hsize = sizeof h, h.version = 1;
    h.sz_S = sizeof S, h.sz_tex = sizeof(tex_t), h.sz_view = sizeof(view_t), h.sz_samp = sizeof(samp_par);
    h.sz_treg = sizeof(TexReg), h.sz_desc = sizeof(nvn_texdesc), h.sz_setrt = sizeof(p_set_rt), h.op_count = OP_COUNT_;
    h.origin_upper_left = (uint32_t)origin_upper_left();
    h.astc_native = (uint32_t)dx.astc, h.d24_native = (uint32_t)vk_d24_native(VK_FORMAT_D24_UNORM_S8_UINT);
    h.placed = (uint32_t)g_npl;
    h.frame = st.presents + 1, h.time_ms = (plat_now_ns() - C.t0) / 1000000;   // (the frame recorded: the next present)
#ifdef FFRL_VERSION
    snprintf(h.build, sizeof h.build, "%s %s", FFRL_VERSION, __DATE__);
#else
    snprintf(h.build, sizeof h.build, "linux %s", __DATE__);
#endif
    dg_write(&h, sizeof h);
    // the GPU-visible pools (the replay's nvn_pool_find)
    static uint64_t lo[4096], sz[4096];
    int np = nvn_diag_pools(lo, sz, 4096);
    uint8_t *pb = malloc(16ull * (size_t)(np ? np : 1));
    for (int i = 0; i < np; i++) memcpy(pb + 16 * i, &lo[i], 8), memcpy(pb + 16 * i + 8, &sz[i], 8);
    dg_chunk("POOL", pb, 16ull * (size_t)np, 0);
    free(pb);
    // registrations, the state, the images in use (the warm-up frame's)
    dg_reg_delta(1);
    __typeof__(S) s2 = S;
    for (int i = 0; i < 8; i++) s2.rt.color[i] = (const tex_t *)(uintptr_t)dg_tex_index(S.rt.color[i]);
    s2.rt.depth = (const tex_t *)(uintptr_t)dg_tex_index(S.rt.depth);
    for (int i = 0; i < 8; i++) s2.ct[i] = NULL;
    s2.dt = NULL, s2.rendering = 0;
    dg_text_flush();
    dg_chunk("STAT", &s2, sizeof s2, 1);
    C.state = DGC_REC;   // (dg_mem_read records from here: storage of compressed images below)
    for (uint32_t i = 0; i < C.captouch; i++)
        if (C.touch[i]) {
            dg_set_add(&C.snap, &C.nsnap, &C.capsnap, C.touch[i]);
            dg_snap_image(C.touch[i]);
        }
    dg_text(&C.passes, &C.npasses, &C.cappasses, "pass  size        targets (NVN format @ address, level/layer)            draws hidden skipped  GPU ms  NaN / Inf pixels\n");
    rt_log("diag: capture %d: %u images (%.0f MiB) and %u storages at the frame start; recording frame %llu", C.index,
           C.images, C.img_bytes / 1048576.0, C.img_skipped, (unsigned long long)st.presents + 1);
}

static void dg_capture_finish(const tex_t *t, const int crop[4], DgFrame *f) {
    char path[400];
    // passes.txt (the frame's passes; GPU times when the timing was on)
    for (int i = 0; i < f->npass && i < DG_MAXPASS; i++) {
        DgPass *p = &f->pass[i];
        if (p->thumb_pending) dg_thumbs(i + 1, p);
        char tg[300] = "";
        size_t k = 0;
        for (int c = 0; c < p->nc && c < 8; c++)
            if (p->ct[c]) k += (size_t)snprintf(tg + k, sizeof tg - k, "c%d %#x @%#llx %u/%u ", c, p->ct[c]->fmt,
                                                (unsigned long long)p->ct[c]->addr, p->lv[c], p->ly[c]);
        if (p->dt && k < sizeof tg) snprintf(tg + k, sizeof tg - k, "depth %#x @%#llx", p->dt->fmt, (unsigned long long)p->dt->addr);
        char nan[200] = "";
        if (p->nan_px || p->inf_px)
            snprintf(nan, sizeof nan, "  NaN %u Inf %u", p->nan_px, p->inf_px);
        if (p->nan_px && p->nan_t >= 0)
            snprintf(nan + strlen(nan), sizeof nan - strlen(nan), " (first NaN: c%d %u,%u)", p->nan_t, p->nan_x, p->nan_y);
        if (p->nan_out || p->inf_out)   // (pixels the pass's draws did not cover: not made by this pass)
            snprintf(nan + strlen(nan), sizeof nan - strlen(nan), "  [outside the drawn area %d,%d-%d,%d: NaN %u Inf %u]",
                     p->ax0, p->ay0, p->ax1, p->ay1, p->nan_out, p->inf_out);
        dg_text(&C.passes, &C.npasses, &C.cappasses, "%4d  %5ux%-5u %-60s %5d %6d %7d  %s%.3f%s\n", i + 1, p->w, p->h, tg,
                p->draws, p->hidden, p->skipped, p->gpu_ns ? "" : "-", p->gpu_ns / 1e6, nan);
        if (p->nan_px) C.nan_passes++;
        if (p->nan_px && !C.first_nan_pass) C.first_nan_pass = i + 1;
        if (p->nan_out) C.nan_out_passes++;
    }
    // the final image (the texture the game presents, before the overlay and the upscaler)
    VTex *v = t ? tex_get(t) : NULL;
    uint32_t w = 0, h = 0;
    uint8_t *px = v ? read_rgba8(v, &w, &h) : NULL;
    if (px) {
        for (uint64_t i = 0; i < (uint64_t)w * h; i++) px[i * 4 + 3] = 255;
        snprintf(path, sizeof path, "%s/final.png", C.dir);
        png_write(path, px, w, h);
        uint64_t n = 8 + (uint64_t)w * h * 4;
        uint8_t *b = malloc(n);
        memcpy(b, &w, 4), memcpy(b + 4, &h, 4), memcpy(b + 8, px, n - 8);
        dg_chunk("FIMG", b, n, 1);
        free(b), free(px);
    }
    uint8_t fr[8 + 16 + sizeof(tex_t)];
    uint64_t ti = dg_tex_index(t);
    dg_text_flush();
    memcpy(fr, &ti, 8);
    int cr[4] = {0, 0, 0, 0};
    if (crop) memcpy(cr, crop, 16);
    memcpy(fr + 8, cr, 16);
    if (t) memcpy(fr + 24, t, sizeof(tex_t));
    else memset(fr + 24, 0, sizeof(tex_t));
    dg_chunk("FRAM", fr, sizeof fr, 0);
    dg_chunk("END ", NULL, 0, 0);
    uint64_t total = C.off;
    if (C.f) plat_close(C.f);
    C.f = NULL;
    // text files
    snprintf(path, sizeof path, "%s/draws.txt", C.dir);
    PlatFile *df = plat_open(path, 1);
    if (df) { plat_pwrite(df, C.draws, C.ndraws, 0); plat_close(df); }
    snprintf(path, sizeof path, "%s/passes.txt", C.dir);
    df = plat_open(path, 1);
    if (df) { plat_pwrite(df, C.passes, C.npasses, 0); plat_close(df); }
    char *rd = NULL;
    size_t rn = 0, rc = 0;
    const DiagCfg *c = dg_cfg();
    dg_text(&rd, &rn, &rc,
            "FF Resonance frame capture %d\n"
            "frame %llu of the run, %.1f s after the start; final image %ux%u (format %#x)\n"
            "%d render passes, %d draws (%d hidden by the draw inspector, %d skipped), %d fragment shaders, %d submissions\n"
            "dummy texture binds this frame: %llu (a sampled texture without an image reads 0)\n"
            "images at the frame start: %u captured (%.1f MiB), %u as storage (MSAA, formats without a size here);\n"
            "images first used in the frame that existed before it: %u (their GPU-written contents are not in the capture:\n"
            "  the replay makes them from their storage)\n"
            "guest memory pages the GPU read: %u distinct (%.1f MiB)%s%s\n"
            "capture.ffcap: %.1f MiB on disk (%.1f MiB raw)\n"
            "settings: diag_hide_pass %d, diag_hide_fs %d, diag_skip_markers %d, diag_astc %d, placed pools %d\n\n"
            "Files\n"
            "  final.png          the frame the game presented (before the quick menu / overlay and the upscaler)\n"
            "  passes/pNNNN_cK.png  colour target K of render pass NNNN after the pass (thumbnail, at most %d wide)\n"
            "  passes/pNNNN_depth.png  its depth target (grey over the pass's depth range; blue: 0, red: 1)\n"
            "  passes.txt         every pass: size, targets (NVN format @ storage address, level/layer), draws, GPU ms\n"
            "  draws.txt          every draw: pass, shaders (key prefixes), state, blend factors, the textures each\n"
            "                     stage samples (format, size, ASTC path, dummy binds), and every skipped draw and why\n"
            "  capture.ffcap      the frame's NVN command records, the guest memory they read, the registrations, the\n"
            "                     replay state and the images: replayable on Linux\n\n"
            "Replay on Linux (from the FF Resonance folder):\n"
            "  bash tools/ffrl_capture_replay.sh <this folder>\n"
            "  -> replay/: replay.png, replay.txt (PSNR against final.png), passes/ (every pass at full size), ops.txt\n"
            "  Draw inspector offline: FF_DIAG_HIDE_PASS=<n> / FF_DIAG_HIDE_SHADER=<key prefix> before the script.\n",
            C.index, (unsigned long long)st.presents, (plat_now_ns() - C.t0) / 1e9, w, h, t ? t->d.format : 0, f->npass,
            f->draws, f->hidden, f->skipped, f->nfs, C.subs, (unsigned long long)(g_tex_dummy - g_dg_dummy0), C.images,
            C.img_bytes / 1048576.0, C.img_skipped, C.missed, C.npages, C.page_bytes / 1048576.0,
            C.full == 1 ? " (BUDGET REACHED: the rest of the frame was not recorded)" : C.full == 2 ? " (WRITE FAILED)" : "",
            C.big_reads ? " (some very large reads were not recorded)" : "", total / 1048576.0, C.raw / 1048576.0,
            c->hide_pass, c->hide_fs, c->skip_markers, c->astc, g_npl, DG_TH);
    for (uint32_t i = 0; i < C.missed && i < 8; i++)
        dg_text(&rd, &rn, &rc, "%s%#llx (format %#x)%s", i ? ", " : "first used mid-frame: ", (unsigned long long)C.missed_addr[i],
                C.missed_fmt[i], i + 1 == C.missed || i == 7 ? "\n" : "");
    if (C.nodata) dg_text(&rd, &rn, &rc, "\nNOTE: diag_capture_data was off: no capture.ffcap, nothing to replay.\n");
    if (C.first_nan_pass)
        dg_text(&rd, &rn, &rc, "\nNaN: %d passes leave NaN pixels in their float targets; the first is pass %d (passes.txt): a draw of\n"
                "that pass (draws.txt lines p%04d) writes them, or a pass before it wrote them into a texture it reads.\n"
                "A NaN in a temporal history (TAA) stays on screen as a black block. diag_nan_guard is %s.\n",
                C.nan_passes, C.first_nan_pass, C.first_nan_pass, c->nan_guard ? "on (shaders made after it was turned on store 0)" : "off");
    else if (dg_cfg()->capture_passes)
        dg_text(&rd, &rn, &rc, "\nNaN: no pass left NaN pixels in the area its draws covered.\n");
    if (C.nan_out_passes)
        dg_text(&rd, &rn, &rc, "%d passes have NaN / Inf pixels outside the area their draws covered (passes.txt [outside ...]): left\n"
                "from before or never written (a new image's memory); a later pass reads them only past its UV clamp.\n",
                C.nan_out_passes);
    dg_text(&rd, &rn, &rc, "NaN guard (diag_nan_guard %s) so far: %llu shader modules rewritten (%llu writes guarded); %llu levels /\n"
            "layers of new float images whose storage held NaN / Inf (%llu values, old bytes) started as 0 (%.1f MiB).\n",
            c->nan_guard ? "on" : "off", (unsigned long long)g_dg_guard_mods, (unsigned long long)g_dg_guard_writes,
            (unsigned long long)g_dg_clean_imgs, (unsigned long long)g_dg_clean_vals, g_dg_clean_bytes / 1048576.0);
    snprintf(path, sizeof path, "%s/README.txt", C.dir);
    df = plat_open(path, 1);
    if (df) { plat_pwrite(df, rd, rn, 0); plat_close(df); }
    free(rd);
    char sum[160];
    snprintf(sum, sizeof sum, "%d passes, %d draws, %d skipped, %u thumbnails", f->npass, f->draws, f->skipped, C.thumbs);
    rt_log("diag: capture %d written to %s: %.1f MiB, %s", C.index, C.dir, total / 1048576.0, sum);
    diag_capture_done(C.index, C.dir, total, sum);
}

static void dg_capture_reset(void) {
    free(C.touch), free(C.snap), free(C.tp), free(C.tpi), free(C.tv), free(C.ph), free(C.pid), free(C.pbuf);
    free(C.sset), free(C.saddr), free(C.sid), free(C.rec), free(C.xsrc), free(C.treg), free(C.sreg), free(C.draws), free(C.passes);
    char dir[256];
    int idx = C.index;
    memcpy(dir, C.dir, sizeof dir);
    memset(&C, 0, sizeof C);
    memcpy(C.dir, dir, sizeof dir);
    C.index = idx;
}

int diag_gfx_capture_arm(const char *dir, int index) {
    if (C.state != DGC_IDLE) return 0;
    plat_mutex_lock(&g_lock);
    dg_capture_reset();
    snprintf(C.dir, sizeof C.dir, "%s", dir);
    C.index = index;
    C.t0 = 0;
    __atomic_store_n(&C.state, DGC_ARMED, __ATOMIC_RELEASE);
    plat_mutex_unlock(&g_lock);
    return 1;
}

// ================================================================ every present
static uint64_t g_dg_t0, g_dg_lastlog;

static void dg_timing_collect(DgFrame *f) {
    f->gpu_total_ns = 0;
    if (!g_dg_timing || !g_dgq) return;
    int n = f->npass < DG_MAXPASS ? f->npass : DG_MAXPASS;
    for (int i = 0; i < n; i++) {
        uint64_t d[4];
        if (vkGetQueryPoolResults(g.dev, g_dgq, 2u * (uint32_t)i, 2, sizeof d, d, 16,
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) >= 0 &&
            d[1] && d[3] && d[2] >= d[0]) {
            f->pass[i].gpu_ns = (uint64_t)((double)(d[2] - d[0]) * g.props.limits.timestampPeriod);
            f->gpu_total_ns += f->pass[i].gpu_ns;
        }
    }
}

static int dg_top(const DgFrame *f, int *idx, int max) {   // passes by GPU time, longest first
    int n = 0, np = f->npass < DG_MAXPASS ? f->npass : DG_MAXPASS;
    for (int i = 0; i < np; i++) {
        uint64_t g_ = f->pass[i].gpu_ns;
        if (!g_ || (n == max && f->pass[idx[n - 1]].gpu_ns >= g_)) continue;
        int k = n < max ? n++ : max - 1;
        while (k > 0 && f->pass[idx[k - 1]].gpu_ns < g_) idx[k] = idx[k - 1], k--;
        idx[k] = i;
    }
    return n;
}

static void dg_present(const tex_t *t, const int crop[4]) {
    diag_present();   // frame times, the freeze watchdog
    if (!g_up) return;
    dg_cfg_cur = diag_cfg();
    const DiagCfg *c = dg_cfg_cur;
    uint64_t now = plat_now_ns();
    if (!g_dg_t0) g_dg_t0 = now;
    DgFrame *f = dg_frame();
    f->frame = st.presents;
    f->dummies = g_tex_dummy - g_dg_dummy0;
    dg_timing_collect(f);
    // capture state machine
    int cs = __atomic_load_n(&C.state, __ATOMIC_ACQUIRE);
    if (cs == DGC_REC) {
        dg_capture_finish(t, crop, f);
        dg_capture_reset();
        __atomic_store_n(&C.state, DGC_IDLE, __ATOMIC_RELEASE);
    } else if (cs == DGC_WARM) {
        dg_capture_start();
    } else if (cs == DGC_ARMED) {
        C.t0 = g_dg_t0;
        __atomic_store_n(&C.state, DGC_WARM, __ATOMIC_RELEASE);
    }
    dg_race_present(now);
    // (the race check uses the capture's hooks: guest_src's reads, the submission's start and end)
    dg_rec = ((C.state == DGC_WARM || C.state == DGC_REC) && !C.nodata && c->capture_data) || R.on;
    // GPU pass timing: the top 10 in the log every 10 s
    if (g_dg_timing && f->gpu_total_ns && now - g_dg_lastlog > 10000000000ull) {
        g_dg_lastlog = now;
        int idx[10], n = dg_top(f, idx, 10);
        char line[1400];
        size_t k = (size_t)snprintf(line, sizeof line, "diag: GPU passes of frame %llu: %d passes %.2f ms; longest:",
                                    (unsigned long long)f->frame, f->npass, f->gpu_total_ns / 1e6);
        for (int i = 0; i < n && k < sizeof line; i++) {
            const DgPass *p = &f->pass[idx[i]];
            k += (size_t)snprintf(line + k, sizeof line - k, " #%d %.2f ms %ux%u fmt %#x%s %d draws;", idx[i] + 1, p->gpu_ns / 1e6,
                                  p->w, p->h, p->fmt0, p->dt ? "+depth" : "", p->draws);
        }
        rt_log("%s", line);
    }
    // the next frame: flip the tables, decide what it needs
    plat_mutex_lock(&g_dgl);
    g_dgcur = 1 - g_dgcur;
    DgFrame *nf = dg_frame();   // (its pass and shader entries are set when used: no 190 KB memset a frame)
    nf->npass = nf->nfs = nf->draws = nf->hidden = nf->skipped = 0;
    nf->frame = nf->gpu_total_ns = nf->dummies = 0;
    plat_mutex_unlock(&g_dgl);
    g_dg_dummy0 = g_tex_dummy;
    int want_timing = c->gpu_passes || C.state == DGC_REC;
    if (want_timing && !g_dgq_state) {
        g_dgq_state = -1;
        if (g_ts_state > 0) {
            VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 2 * DG_MAXPASS, 0};
            if (vkCreateQueryPool(g.dev, &qi, NULL, &g_dgq) == VK_SUCCESS) g_dgq_state = 1;
        }
        rt_log("diag: GPU pass timing %s", g_dgq_state > 0 ? "on" : "not available (no GPU timestamps)");
    }
    g_dg_timing = want_timing && g_dgq_state > 0;
    dg_on = g_dg_timing || c->hide_pass || c->hide_fs || c->nhide_shader || c->skip_markers || dg_rec ||
            (dg_want_stats_ns && now - dg_want_stats_ns < 3000000000ull);
}

// ================================================================ text for the quick menu and the overlay
int diag_gfx_text(char *buf, size_t n) {
    if (!n) return 0;
    buf[0] = 0;
    if (!g_dgf || !g_dg_timing) return 0;
    plat_mutex_lock(&g_dgl);
    const DgFrame *f = &g_dgf[1 - g_dgcur];
    int idx[10], np = dg_top(f, idx, 10), lines = 0;
    size_t k = 0;
    if (f->gpu_total_ns) {
        k += (size_t)snprintf(buf + k, n - k, "GPU passes %.2f ms (%d passes)\n", f->gpu_total_ns / 1e6, f->npass);
        lines++;
    }
    for (int i = 0; i < np && k < n; i++, lines++) {
        const DgPass *p = &f->pass[idx[i]];
        k += (size_t)snprintf(buf + k, n - k, "%2d. #%-4d %5.2f ms %ux%u %#x%s %dd\n", i + 1, idx[i] + 1, p->gpu_ns / 1e6, p->w,
                              p->h, p->fmt0, p->dt ? "+D" : "", p->draws);
    }
    plat_mutex_unlock(&g_dgl);
    return lines;
}

void diag_gfx_row(const char *key, char *buf, size_t n) {
    dg_want_stats_ns = plat_now_ns();
    int v = settings_get_int(key, 0);
    if (!g_dgf) { snprintf(buf, n, v ? "%d" : "Off", v); return; }
    plat_mutex_lock(&g_dgl);
    const DgFrame *f = &g_dgf[1 - g_dgcur];
    if (!strcmp(key, "diag_hide_pass")) {
        if (!v) snprintf(buf, n, "Off (%d passes)", f->npass);
        else if (v <= f->npass && v <= DG_MAXPASS) {
            const DgPass *p = &f->pass[v - 1];
            snprintf(buf, n, "Pass %d/%d: %ux%u %#x%s, %d draws", v, f->npass, p->w, p->h, p->fmt0, p->dt ? "+depth" : "", p->draws);
        } else snprintf(buf, n, "Pass %d (of %d)", v, f->npass);
    } else if (!strcmp(key, "diag_hide_fs")) {
        if (!v) snprintf(buf, n, "Off (%d shaders)", f->nfs);
        else if (v <= f->nfs) {
            char kx[17];
            dg_hex(f->fs[v - 1].key, 8, kx);
            snprintf(buf, n, "Shader %d/%d: %.8s, %d draws, pass %d", v, f->nfs, kx, f->fs[v - 1].draws, f->fs[v - 1].first_pass);
        } else snprintf(buf, n, "Shader %d (of %d)", v, f->nfs);
    } else snprintf(buf, n, "%d", v);
    plat_mutex_unlock(&g_dgl);
}

#include "../diag/vk_diag_replay.inc"
