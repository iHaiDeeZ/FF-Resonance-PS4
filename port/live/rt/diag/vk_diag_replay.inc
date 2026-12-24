// ---------------------------------------------------------------- replay of a frame capture (diag/vk_diag.inc)
// FF_DIAG_REPLAY=<capture dir> (main.c, before the game boots; Linux): the capture's guest memory pages are mapped at
// their own addresses, its pools, registrations, replay state and images restored, and its submissions replayed through
// this back end in order, each after its pages were put back. The texture the game presented is then read back:
// <out>/replay.png, and <out>/replay.txt compares it with the capture's final image (PSNR, pixels off by more than 16).
// <out> is FF_DIAG_REPLAY_OUT or <capture dir>/replay. ops.txt lists every record replayed. With FF_GFX_PASS_DUMP=1
// and FF_GFX_DUMP_DIR=<dir> every pass is written at full size (the replayed frame is frame 1).
// Exit status (main.c): 0 the replay matches the captured frame (PSNR >= 30 dB), 1 it differs, 2 it failed.
#if !defined(FF_PS4)
#include <math.h>
#include <stdlib.h>
#include <time.h>

typedef struct { const tex_t **t; uint32_t n, cap; } DgrTex;

static int dgr_chunk(PlatFile *f, uint64_t *off, char tag[5], uint8_t **data, uint64_t *n) {
    uint8_t h[24];
    if (plat_pread(f, h, 24, *off) != 24) return 0;
    uint32_t flags;
    uint64_t raw, stored;
    memcpy(tag, h, 4), tag[4] = 0;
    memcpy(&flags, h + 4, 4), memcpy(&raw, h + 8, 8), memcpy(&stored, h + 16, 8);
    *off += 24;
    uint8_t *d = malloc(raw ? raw : 1);
    if (!d) return 0;
    if (!(flags & 1)) {
        if (raw && plat_pread(f, d, raw, *off) != (int64_t)raw) { free(d); return 0; }
    } else {
        uint8_t *z = malloc(stored ? stored : 1);
        if (!z || plat_pread(f, z, stored, *off) != (int64_t)stored) { free(z), free(d); return 0; }
        uint64_t o = 0, at = 0;
        while (at + 8 <= stored && o < raw) {
            uint32_t k, c;
            memcpy(&k, z + at, 4), memcpy(&c, z + at + 4, 4);
            at += 8;
            if (c > stored - at || k > raw - o) { free(z), free(d); return 0; }
            if (c == k) memcpy(d + o, z + at, k);
            else if (dg_unlz4(z + at, c, d + o, k) != (int64_t)k) { free(z), free(d); return 0; }
            at += c, o += k;
        }
        free(z);
        if (o != raw) { free(d); return 0; }
    }
    *off += stored;
    *data = d, *n = raw;
    return 1;
}

static void dgr_map(uint64_t a, uint64_t n) {   // guest memory at its own address, committed in 2 MiB blocks
    static uint64_t *blocks;
    static uint32_t nb, cap;
    for (uint64_t b = a & ~((2ull << 20) - 1); b < a + n; b += 2ull << 20) {
        int have = 0;
        for (uint32_t i = 0; i < nb; i++)
            if (blocks[i] == b) { have = 1; break; }
        if (have) continue;
        if (nb == cap) blocks = realloc(blocks, 8ull * (cap = cap ? cap * 2 : 1024));
        blocks[nb++] = b;
        if (!plat_reserve(b, 2ull << 20) && !plat_readable(b, 1))
            rt_log("diag replay: cannot map guest memory at %#llx", (unsigned long long)b);
        plat_commit(b, 2ull << 20);
    }
}

static const tex_t *dgr_tex(const DgrTex *T, uint64_t i) { return i && i <= T->n ? T->t[i - 1] : NULL; }

static void dgr_patch(uint8_t *rec, uint64_t n, const DgrTex *T, uint64_t *handles, uint32_t nhandles) {
    for (uint64_t o = 0; o < n;) {
        op_hdr *r = (op_hdr *)(void *)(rec + o);
        void *a = r + 1;
        switch (r->op) {
        case OP_SET_RT: {
            p_set_rt *x = a;
            for (int i = 0; i < 8; i++) x->color[i] = dgr_tex(T, (uintptr_t)x->color[i]);
            x->depth = dgr_tex(T, (uintptr_t)x->depth);
            break;
        }
        case OP_COPY_B2T: case OP_COPY_T2B: { p_copy_b2t *x = a; x->tex = dgr_tex(T, (uintptr_t)x->tex); break; }
        case OP_COPY_T2T: {
            p_copy_t2t *x = a;
            x->src = dgr_tex(T, (uintptr_t)x->src), x->dst = dgr_tex(T, (uintptr_t)x->dst);
            break;
        }
        case OP_CLEAR_TEX: { p_clear_tex *x = a; x->tex = dgr_tex(T, (uintptr_t)x->tex); break; }
        case OP_BIND_PROGRAM: {
            static prog_t stand_in;
            p_bind_program *x = a;
            if (x->prog) x->prog = &stand_in;
            break;
        }
        case OP_CALL: {
            p_jump *x = a;
            x->target = x->target && x->target <= nhandles ? handles[x->target - 1] : 0;
            break;
        }
        default: break;
        }
        if (!r->size || r->op == OP_END) break;
        o += r->size;
    }
}

static void dgr_ops(char **b, size_t *bn, size_t *bc, const uint8_t *rec, uint64_t n, uint32_t sub, uint32_t h) {
    for (uint64_t o = 0; o < n;) {
        const op_hdr *r = (const op_hdr *)(const void *)(rec + o);
        const void *a = r + 1;
        dg_text(b, bn, bc, "s%u h%u %-14s", sub, h, nvn_op_name(r->op));
        switch (r->op) {
        case OP_SET_RT: {
            const p_set_rt *x = a;
            for (int i = 0; i < x->n && i < 8; i++)
                if (x->color[i]) dg_text(b, bn, bc, " c%d %#x %ux%u @%p", i, x->color[i]->d.format, x->color[i]->d.width,
                                         x->color[i]->d.height, (void *)x->color[i]->mem);
            if (x->depth) dg_text(b, bn, bc, " depth %#x @%p", x->depth->d.format, (void *)x->depth->mem);
            break;
        }
        case OP_DRAW: { const p_draw *x = a; dg_text(b, bn, bc, " prim %d first %d count %d inst %d", x->prim, x->first, x->count, x->instances); break; }
        case OP_DRAW_IDX: {
            const p_draw_idx *x = a;
            dg_text(b, bn, bc, " prim %d count %d inst %d base %d ibuf %#llx", x->prim, x->count, x->instances, x->base_vertex,
                    (unsigned long long)x->ibuf);
            break;
        }
        case OP_DISPATCH: { const p_dispatch *x = a; dg_text(b, bn, bc, " %d %d %d", x->x, x->y, x->z); break; }
        case OP_BIND_PROGRAM: {
            const p_bind_program *x = a;
            dg_text(b, bn, bc, " stages %#x vs %p+%u fs %p+%u cs %p+%u", x->stages, (const void *)x->st[0].code, x->st[0].len,
                    (const void *)x->st[1].code, x->st[1].len, (const void *)x->st[2].code, x->st[2].len);
            break;
        }
        case OP_BIND_UBO: case OP_BIND_SSBO: {
            const p_bind_buf *x = a;
            dg_text(b, bn, bc, " stage %d slot %d %#llx+%llu", x->stage, x->index, (unsigned long long)x->addr, (unsigned long long)x->size);
            break;
        }
        case OP_BIND_TEX: case OP_BIND_SAMP: case OP_BIND_IMG: {
            const p_bind_handles *x = a;
            dg_text(b, bn, bc, " stage %d first %d n %d:", x->stage, x->first, x->n);
            for (int i = 0; i < x->n && i < 32; i++) dg_text(b, bn, bc, " %#llx", (unsigned long long)x->h[i]);
            break;
        }
        case OP_BIND_STATE: dg_text(b, bn, bc, " kind %d", ((const p_bind_state *)a)->kind); break;
        case OP_CLEAR_COLOR: {
            const p_clear_color *x = a;
            dg_text(b, bn, bc, " rt %d mask %#x %g %g %g %g", x->index, x->mask, x->rgba[0], x->rgba[1], x->rgba[2], x->rgba[3]);
            break;
        }
        case OP_COPY_B2B: {
            const p_copy_b2b *x = a;
            dg_text(b, bn, bc, " %#llx -> %#llx %llu", (unsigned long long)x->src, (unsigned long long)x->dst, (unsigned long long)x->size);
            break;
        }
        default: break;
        }
        dg_text(b, bn, bc, "\n");
        if (!r->size || r->op == OP_END) break;
        o += r->size;
    }
}

// ---- FF_DIAG_REPLAY_LOOP=<n>: after the frame its submissions are replayed n times more, each time from the frame's
// own state and guest pages, and the CPU time the replay thread spends in be_submit is logged (median, best) per frame
// and per draw. For profiling: perf's samples under dgr_loop_submit are the replay's. With RADV's device without a
// GPU (VK_ICD_FILENAMES=<radeon icd> RADV_FORCE_FAMILY=bonaire) the console's driver code is measured too; nothing is
// drawn then, so its images are worthless.
typedef struct { int kind; uint8_t *d; uint64_t n; uint64_t *handles; uint32_t nh; const uint8_t *pg; uint32_t npg; } DgrItem;
static DgrItem *dgr_items;
static uint32_t dgr_nitems, dgr_capitems;
static uint8_t dgr_S[sizeof S];
static DgrItem *dgr_item(int kind) {
    if (dgr_nitems == dgr_capitems) dgr_items = realloc(dgr_items, sizeof *dgr_items * (dgr_capitems = dgr_capitems ? dgr_capitems * 2 : 64));
    DgrItem *it = &dgr_items[dgr_nitems++];
    memset(it, 0, sizeof *it);
    it->kind = kind;
    return it;
}
static uint64_t dgr_cpu_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static __attribute__((noinline)) void dgr_loop_submit(const DgrItem *it) {
    be_submit(it->handles, (int)it->nh);
    __asm__ volatile("");   // (no tail call: the frame shows in profiles)
}
static void dgr_treg(const uint8_t *d, uint64_t n) {
    for (uint64_t i = 0; i + 4 + sizeof(TexReg) <= n; i += 4 + sizeof(TexReg)) {
        uint32_t id;
        TexReg r;
        memcpy(&id, d + i, 4), memcpy(&r, d + i + 4, sizeof r);
        if (r.valid) be_texture_register((int)id, &r.t, r.has_v ? &r.v : NULL);
        else if (id < g_ntreg) g_treg[id].valid = 0, tans_update(id);
    }
}
static int dgr_cmp(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}
extern int mem_diag_memo;   // memory.c
static __attribute__((noinline)) void dgr_loop(int loops, const uint8_t *pages, uint64_t npages) {
    mem_diag_memo = 1;
    g_diag_loop = 1;
    double *cpu = calloc((size_t)loops, sizeof *cpu), *wall = calloc((size_t)loops, sizeof *wall);
    uint64_t draws = 0, disp = 0, sets = 0, first = dgr_nitems;
    for (uint32_t i = 0; i < dgr_nitems; i++) if (dgr_items[i].kind == 2) { first = i; break; }
    for (int l = 0; l < loops; l++) {
        if (l == 2) mem_diag_memo = 2;
        plat_mutex_lock(&g_lock);
        if (g_recording) cb_flush();
        memcpy(&S, dgr_S, sizeof S);
        for (int i = 0; i < 8; i++) S.ct[i] = NULL;
        S.dt = NULL, S.rendering = 0;
        for (int i = 0; i < 6; i++) c0_revision[i]++, c2_revision[i]++;
        g_key_rev++;
        st.presents++;
        occ_ordinal = 0, occ_fresh = 0;
        plat_mutex_unlock(&g_lock);
        uint64_t c = 0, w = 0, d0 = ff_perf.draws, p0 = ff_perf.dispatches, s0 = ff_perf.dsets;
        for (uint32_t i = (uint32_t)first; i < dgr_nitems; i++) {
            const DgrItem *it = &dgr_items[i];
            if (it->kind == 0) { dgr_treg(it->d, it->n); continue; }
            if (it->kind == 1) continue;
            for (uint32_t k = 0; k < it->npg; k++) {
                uint64_t a;
                uint32_t id;
                memcpy(&a, it->pg + 12ull * k, 8), memcpy(&id, it->pg + 12ull * k + 8, 4);
                if (id < npages) memcpy((void *)(uintptr_t)a, pages + (uint64_t)id * DG_PAGE, DG_PAGE);
            }
            uint64_t c0 = dgr_cpu_ns(), w0 = plat_now_ns();
            dgr_loop_submit(it);
            c += dgr_cpu_ns() - c0, w += plat_now_ns() - w0;
        }
        cpu[l] = (double)c / 1e6, wall[l] = (double)w / 1e6;
        draws = ff_perf.draws - d0, disp = ff_perf.dispatches - p0, sets = ff_perf.dsets - s0;
    }
    qsort(cpu, (size_t)loops, sizeof *cpu, dgr_cmp), qsort(wall, (size_t)loops, sizeof *wall, dgr_cmp);
    double m = cpu[loops / 2];
    rt_log("diag replay loop: %d frames, replay thread CPU %.3f ms median, %.3f best, %.3f p10; wall %.3f median; %llu draws "
           "%llu dispatches %llu sets a frame: %.3f us a draw (median)", loops, m, cpu[0], cpu[loops / 10], wall[loops / 2],
           (unsigned long long)draws, (unsigned long long)disp, (unsigned long long)sets, draws ? m * 1000 / (double)draws : 0);
    free(cpu), free(wall);
}

int diag_gfx_replay(const char *dir) {
    char path[700], out[600];
    const char *le = plat_getenv("FF_DIAG_REPLAY_LOOP");
    int loops = le ? atoi(le) : 0;
    const char *ne = plat_getenv("FF_DIAG_REPLAY_NOGPU");   // no GPU writes query results: not waited for
    g_occ_nowait = ne && atoi(ne);
    snprintf(path, sizeof path, "%s/capture.ffcap", dir);
    PlatFile *f = plat_open(path, 0);
    if (!f) { rt_log("diag replay: no %s", path); return 2; }
    DgHdr h;
    if (plat_pread(f, &h, sizeof h, 0) != (int64_t)sizeof h || memcmp(h.magic, "FFCAP001", 8)) {
        rt_log("diag replay: %s is not a capture", path);
        return 2;
    }
    if (h.sz_S != sizeof S || h.sz_tex != sizeof(tex_t) || h.sz_view != sizeof(view_t) || h.sz_samp != sizeof(samp_par) ||
        h.sz_treg != sizeof(TexReg) || h.sz_desc != sizeof(nvn_texdesc) || h.sz_setrt != sizeof(p_set_rt) || h.op_count != OP_COUNT_) {
        rt_log("diag replay: the capture is of another build's layout (S %u/%zu, tex_t %u/%zu, TexReg %u/%zu, ops %u/%d): rebuild "
               "this runtime from the capture's source (%s)", h.sz_S, sizeof S, h.sz_tex, sizeof(tex_t), h.sz_treg,
               sizeof(TexReg), h.op_count, (int)OP_COUNT_, h.build);
        return 2;
    }
    const char *e = plat_getenv("FF_DIAG_REPLAY_OUT");
    if (e && *e) snprintf(out, sizeof out, "%s", e);
    else snprintf(out, sizeof out, "%s/replay", dir);
    plat_mkdir_p(out);
    // what the capture's run had: the viewport origin, the depth formats
    setenv("FF_GFX_VP_FLIP", h.origin_upper_left ? "1" : "0", 0);
    if (!h.d24_native) setenv("FF_GFX_D24", "0", 0);
    rt_log("diag replay: capture of %s, frame %llu, %.1f s; origin upper-left %u, ASTC native %u, D24 %u, placed pools %u",
           h.build, (unsigned long long)h.frame, h.time_ms / 1000.0, h.origin_upper_left, h.astc_native, h.d24_native, h.placed);
    plat_mutex_lock(&g_lock);
    device_up();
    plat_mutex_unlock(&g_lock);
    dg_cfg_cur = diag_cfg();
    const char *dd = plat_getenv("FF_DIAG_DUMP_DRAW");   // (dg_dump_draw: per-draw hooks wanted)
    dg_on = dg_cfg_cur->hide_pass || dg_cfg_cur->nhide_shader || dg_cfg_cur->skip_markers || (dd && *dd);
    DgrTex T = {0};
    uint8_t *pages = NULL;
    uint64_t npages = 0, pcap = 0;
    uint32_t fw = 0, fh = 0, subs = 0, imgs = 0, img_bad = 0;
    uint8_t *fimg = NULL;
    char *ops = NULL;
    size_t nops = 0, cops = 0;
    uint64_t off = sizeof h, t0 = plat_now_ns();
    int ok = 1, done = 0;
    double psnr = -1;
    uint64_t off16 = 0, npx = 0;
    while (!done) {
        char tag[5];
        uint8_t *d;
        uint64_t n;
        if (!dgr_chunk(f, &off, tag, &d, &n)) { rt_log("diag replay: truncated capture at %llu", (unsigned long long)off); ok = 0; break; }
        if (!strcmp(tag, "POOL")) {
            for (uint64_t i = 0; i + 16 <= n; i += 16) {
                pool_t *p = calloc(1, sizeof *p);
                uint64_t lo, sz;
                memcpy(&lo, d + i, 8), memcpy(&sz, d + i + 8, 8);
                p->magic = NVN_POOL_MAGIC, p->mem = p->game_mem = (uint8_t *)(uintptr_t)lo, p->size = sz;
                nvn_diag_pool_add(p);
            }
        } else if (!strcmp(tag, "TEXT")) {
            for (uint64_t i = 0; i + sizeof(tex_t) <= n; i += sizeof(tex_t)) {
                tex_t *t = malloc(sizeof *t);
                memcpy(t, d + i, sizeof *t);
                if (T.n == T.cap) T.t = realloc(T.t, sizeof *T.t * (T.cap = T.cap ? T.cap * 2 : 256));
                T.t[T.n++] = t;
            }
        } else if (!strcmp(tag, "TREG")) {
            for (uint64_t i = 0; i + 4 + sizeof(TexReg) <= n; i += 4 + sizeof(TexReg)) {
                uint32_t id;
                TexReg r;
                memcpy(&id, d + i, 4), memcpy(&r, d + i + 4, sizeof r);
                if (r.valid) be_texture_register((int)id, &r.t, r.has_v ? &r.v : NULL);
                else if (id < g_ntreg) g_treg[id].valid = 0, tans_update(id);
            }
            if (loops > 0) {
                DgrItem *it = dgr_item(0);
                it->n = n, memcpy(it->d = malloc(n ? n : 1), d, n);
            }
        } else if (!strcmp(tag, "SREG")) {
            for (uint64_t i = 0; i + 4 + sizeof(samp_par) <= n; i += 4 + sizeof(samp_par)) {
                uint32_t id;
                samp_par p;
                memcpy(&id, d + i, 4), memcpy(&p, d + i + 4, sizeof p);
                be_sampler_register((int)id, &p);
            }
        } else if (!strcmp(tag, "STAT")) {
            plat_mutex_lock(&g_lock);
            memcpy(&S, d, sizeof S);
            for (int i = 0; i < 8; i++) S.rt.color[i] = dgr_tex(&T, (uintptr_t)S.rt.color[i]);
            S.rt.depth = dgr_tex(&T, (uintptr_t)S.rt.depth);
            for (int i = 0; i < 8; i++) S.ct[i] = NULL;
            S.dt = NULL, S.rendering = 0;
            memcpy(dgr_S, &S, sizeof S);
            plat_mutex_unlock(&g_lock);
        } else if (!strcmp(tag, "IMAG")) {
            DgImg hd;
            memcpy(&hd, d, sizeof hd);
            tex_t tt;
            memset(&tt, 0, sizeof tt);
            tt.mem = (uint8_t *)(uintptr_t)hd.addr, tt.d = hd.desc;
            plat_mutex_lock(&g_lock);
            VTex *v = tex_get(&tt);
            // ASTC the capture's GPU sampled (the PS4) and this one decodes on the CPU (an RGBA8 image): decoded here
            uint32_t bw = hd.blk & 0xff, bh = hd.blk >> 8 & 0xff;
            int astc_cpu = v && hd.blk && v->tf.astc_bw && v->tf.astc_bw == bw && v->tf.astc_bh == bh &&
                           (int32_t)v->tf.vk != hd.vkfmt && hd.texel_d == 16;
            if (!v || ((int32_t)v->tf.vk != hd.vkfmt && !astc_cpu) || (v->img_levels ? v->img_levels : 1) != hd.levels ||
                (v->layers ? v->layers : 1) != hd.layers || n < sizeof hd + hd.bytes) {
                if (!img_bad++) rt_log("diag replay: image %#llx (format %d) differs here (%d): not restored; later ones counted",
                                       (unsigned long long)hd.addr, hd.vkfmt, v ? (int)v->tf.vk : -1);
            } else {
                cb_begin();
                barrier();
                uint64_t at = sizeof hd;
                for (uint32_t l = 0; l < hd.levels; l++) {
                    uint32_t w = dg_mip(hd.w, l), hh = hd.h > 1 ? dg_mip(hd.h, l) : 1, dz = dg_mip(hd.depth3d, l);
                    for (uint32_t y = 0; y < hd.layers; y++)
                        for (int asp = 0; asp < 2; asp++) {
                            VkImageAspectFlags a = v->aspect & VK_IMAGE_ASPECT_COLOR_BIT ? VK_IMAGE_ASPECT_COLOR_BIT
                                                   : asp == 0 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT;
                            uint32_t tb = a == VK_IMAGE_ASPECT_STENCIL_BIT ? hd.texel_s : hd.texel_d;
                            if ((asp == 1 && (v->aspect & VK_IMAGE_ASPECT_COLOR_BIT)) || !(v->aspect & a) || !tb) continue;
                            uint64_t bytes = dg_img_level_bytes(&hd, l, tb);   // (block-compressed: whole blocks)
                            VkBuffer sb;
                            uint64_t so;
                            uint8_t *p;
                            if (astc_cpu) {
                                uint64_t slice = bytes / dz, out = (uint64_t)w * hh * 4;
                                p = stage_al(out * dz, 16, &sb, &so);
                                for (uint32_t z = 0; z < dz; z++)
                                    astc_decode_ldr(d + at + z * slice, w, hh, bw, bh, v->tf.astc_srgb != 0, p + z * out);
                            } else {
                                p = stage_al(bytes, 16, &sb, &so);
                                memcpy(p, d + at, bytes);
                            }
                            at += bytes;
                            VkBufferImageCopy bic = {so, 0, 0, {a, l, y, 1}, {0, 0, 0}, {w, hh, dz}};
                            vkCmdCopyBufferToImage(g_cb, sb, v->img, VK_IMAGE_LAYOUT_GENERAL, 1, &bic);
                        }
                }
                barrier();
                cb_flush();
                imgs++;
            }
            plat_mutex_unlock(&g_lock);
        } else if (!strcmp(tag, "PAGE")) {
            uint32_t first, cnt;
            memcpy(&first, d, 4), memcpy(&cnt, d + 4, 4);
            if (first != npages) rt_log("diag replay: page ids out of order (%u, expected %llu)", first, (unsigned long long)npages);
            if ((npages + cnt) * DG_PAGE > pcap) {
                while ((npages + cnt) * DG_PAGE > pcap) pcap = pcap ? pcap * 2 : 64ull << 20;
                pages = realloc(pages, pcap);
            }
            memcpy(pages + npages * DG_PAGE, d + 8, (uint64_t)cnt * DG_PAGE);
            npages += cnt;
        } else if (!strcmp(tag, "RELS")) {
            tex_t t;
            memcpy(&t, d, sizeof t);
            be_texture_release(&t);
        } else if (!strcmp(tag, "SUBM")) {
            uint32_t hd4[4];
            memcpy(hd4, d, 16);
            uint32_t nh = hd4[0], nx = hd4[1], nsp = hd4[2], all = nh + nx;
            uint64_t o = 16;
            uint64_t *handles = calloc(all ? all : 1, 8), *sizes = calloc(all ? all : 1, 8);
            uint8_t **bufs = calloc(all ? all : 1, sizeof *bufs);
            for (uint32_t i = 0; i < all && o + 8 <= n; i++) {
                uint64_t k;
                memcpy(&k, d + o, 8), o += 8;
                bufs[i] = aligned_alloc(16, (k + 15) & ~15ull);
                memcpy(bufs[i], d + o, k), o += k;
                sizes[i] = k;
                handles[i] = (uint64_t)(uintptr_t)bufs[i];
            }
            o += 8;   // (the record bytes, a check)
            const uint8_t *plist = d + o;
            for (uint32_t i = 0; i < nsp && o + 12 <= n; i++, o += 12) {
                uint64_t a;
                uint32_t id;
                memcpy(&a, d + o, 8), memcpy(&id, d + o + 8, 4);
                if (id >= npages) continue;
                dgr_map(a, DG_PAGE);
                memcpy((void *)(uintptr_t)a, pages + (uint64_t)id * DG_PAGE, DG_PAGE);
            }
            for (uint32_t i = 0; i < all; i++) {
                dgr_patch(bufs[i], sizes[i], &T, handles, all);
                dgr_ops(&ops, &nops, &cops, bufs[i], sizes[i], subs, i);
            }
            be_submit(handles, (int)nh);
            subs++;
            if (loops > 0) {   // (kept for the loop)
                DgrItem *it = dgr_item(2);
                it->handles = handles, it->nh = nh, it->npg = nsp;
                it->pg = memcpy(malloc(12ull * nsp + 1), plist, 12ull * nsp);
                free(bufs), free(sizes);
                free(d);
                continue;
            }
            for (uint32_t i = 0; i < all; i++) free(bufs[i]);
            free(bufs), free(handles), free(sizes);
        } else if (!strcmp(tag, "FIMG")) {
            memcpy(&fw, d, 4), memcpy(&fh, d + 4, 4);
            fimg = malloc((uint64_t)fw * fh * 4 + 1);
            memcpy(fimg, d + 8, (uint64_t)fw * fh * 4);
        } else if (!strcmp(tag, "FRAM")) {
            uint64_t ti;
            memcpy(&ti, d, 8);
            const tex_t *t = dgr_tex(&T, ti);
            plat_mutex_lock(&g_lock);
            VTex *v = t ? tex_get(t) : NULL;
            uint32_t w = 0, hh = 0;
            uint8_t *px = v ? read_rgba8(v, &w, &hh) : NULL;
            plat_mutex_unlock(&g_lock);
            if (px) {
                for (uint64_t i = 0; i < (uint64_t)w * hh; i++) px[i * 4 + 3] = 255;
                snprintf(path, sizeof path, "%s/replay.png", out);
                png_write(path, px, w, hh);
                if (fimg && w == fw && hh == fh) {
                    double se = 0;
                    for (uint64_t i = 0; i < (uint64_t)w * hh; i++) {
                        int worst = 0;
                        for (int c = 0; c < 3; c++) {
                            int dd = (int)px[i * 4 + c] - (int)fimg[i * 4 + c];
                            se += (double)dd * dd;
                            if (abs(dd) > worst) worst = abs(dd);
                        }
                        off16 += worst > 16;
                    }
                    npx = (uint64_t)w * hh;
                    double mse = se / (3.0 * (double)npx);
                    psnr = mse > 0 ? 10.0 * log10(255.0 * 255.0 / mse) : 99.0;
                }
                free(px);
            } else {
                rt_log("diag replay: the presented texture cannot be read back");
                ok = 0;
            }
        } else if (!strcmp(tag, "END ")) {
            done = 1;
        }
        free(d);
    }
    plat_close(f);
    snprintf(path, sizeof path, "%s/ops.txt", out);
    PlatFile *of = plat_open(path, 1);
    if (of) { plat_truncate(of, 0); plat_pwrite(of, ops, nops, 0); plat_close(of); }
    char rep[1200];
    int rn = snprintf(rep, sizeof rep,
                      "replay of %s\nsubmissions %u, images restored %u (%u not), guest pages %llu, %.1f s\n"
                      "final image %ux%u: %s; PSNR %.2f dB, pixels off by more than 16: %llu of %llu (%.3f%%)\n",
                      dir, subs, imgs, img_bad, (unsigned long long)npages, (plat_now_ns() - t0) / 1e9, fw, fh,
                      fimg ? "compared with final.png" : "no final image in the capture", psnr, (unsigned long long)off16,
                      (unsigned long long)npx, npx ? off16 * 100.0 / (double)npx : 0.0);
    snprintf(path, sizeof path, "%s/replay.txt", out);
    of = plat_open(path, 1);
    if (of) { plat_truncate(of, 0); plat_pwrite(of, rep, (uint64_t)rn, 0); plat_close(of); }
    rt_log("diag replay: %llu hardware draws, %llu merged, %llu new pipelines",
           (unsigned long long)ff_perf.draws, (unsigned long long)ff_perf.batched,
           (unsigned long long)ff_perf.pipeline_new);
    rt_log("diag replay: %s", rep);
    if (loops > 0 && ok) dgr_loop(loops, pages, npages);
    free(ops), free(pages), free(fimg);
    plat_mutex_lock(&g_lock);
    if (g_up) cb_flush();
    plat_mutex_unlock(&g_lock);
    // 0: the replay reproduces the frame (PSNR 30 dB or better); 1: it differs; 2: it failed
    return !ok ? 2 : psnr >= 30.0 ? 0 : 1;
}
#else
int diag_gfx_replay(const char *dir) {
    rt_log("diag: captures are replayed on Linux (tools/ffrl_capture_replay.sh), not here: %s", dir);
    return 2;
}
#endif
