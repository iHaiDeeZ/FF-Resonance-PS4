// fsp-srv: the RomFS as IStorage (OpenDataStorageByCurrentProcess) and save data as an IFileSystem on a host
// directory. The RomFS image is the one port/romfs.py lays out from the extracted tree (the offsets the recorded
// startup read); make_romfs_index.py describes it as extents, and file extents are read from the tree on demand.
// Interfaces and command ids are Horizon's public ones (switchbrew "Filesystem services"); recorded replies in
// build/live-linux/ipc_ref/services.md.
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "buttons.h"
#include "ff_cfg.h"
#include "ipc.h"

#define FS_PATH_NOT_FOUND RT_RESULT(2, 1)
#define FS_PATH_EXISTS RT_RESULT(2, 2)
#define FS_NOT_EMPTY RT_RESULT(2, 8)
#define FS_OUT_OF_RANGE RT_RESULT(2, 3005)
#define FS_INVALID_PATH RT_RESULT(2, 6001)
#define FS_UNSUPPORTED RT_RESULT(2, 6300)

// ---------------------------------------------------------------- RomFS image
typedef struct {
    uint64_t off, size;
    int kind;            // 0 bytes, 1 file
    uint8_t *bytes;
    char *path;
    PlatFile *f;
} Extent;

static Extent *g_ext;
static uint32_t g_next;
static uint32_t g_ucas = 0xffffffffu;   // the extent of FFRS-Switch.ucas
static uint32_t g_utoc = 0xffffffffu;   // and of FFRS-Switch.utoc
static uint64_t g_rom_size, g_rom_key;   // key: the size without the button pictures (warm_sum)
static PlatMutex g_rom_lock;
static uint64_t g_rom_reads, g_rom_bytes, g_rom_ns;      // the game's reads
static uint64_t g_disk_reads, g_disk_bytes, g_disk_ns;   // what they and the read-ahead took from the disk

static void rom_read(uint64_t off, uint8_t *out, uint64_t n);
static void ue_cmdline_patch(void);
static void buttons_patch(void);
static void rc_init(void);
static void warm_thread(void *arg);

static void rom_load(void) {
    const RtConfig *cfg = rt_config();
    char path[1024];
    snprintf(path, sizeof path, "%s/romfs_index.bin", cfg->romfs);
    PlatFile *f = plat_open(path, 0);
    if (!f) rt_fatal("fs: no RomFS index %s (run port/live/rt/make_romfs_index.py)", path);
    int64_t n = plat_file_size(f);
    uint8_t *d = malloc((size_t)n);
    if (!d || plat_pread(f, d, (uint64_t)n, 0) != n) rt_fatal("fs: cannot read %s", path);
    plat_close(f);
    if (memcmp(d, "FFRI", 4)) rt_fatal("fs: %s is not a RomFS index", path);
    memcpy(&g_rom_size, d + 8, 8);
    memcpy(&g_next, d + 16, 4);
    g_ext = calloc(g_next, sizeof *g_ext);
    uint64_t p = 20;
    for (uint32_t i = 0; i < g_next; i++) {
        Extent *e = &g_ext[i];
        uint32_t kind, len;
        memcpy(&e->off, d + p, 8);
        memcpy(&e->size, d + p + 8, 8);
        memcpy(&kind, d + p + 16, 4);
        memcpy(&len, d + p + 20, 4);
        p += 24;
        e->kind = (int)kind;
        if (kind == 0) {
            e->bytes = malloc(len);
            memcpy(e->bytes, d + p, len);
        } else {
            e->path = malloc(strlen(cfg->romfs_root) + len + 2);
            sprintf(e->path, "%s/%.*s", cfg->romfs_root, (int)len, (const char *)d + p);
            if (strstr(e->path, "/FFRS-Switch.ucas")) g_ucas = i;
            if (strstr(e->path, "/FFRS-Switch.utoc")) g_utoc = i;
        }
        p += len;
    }
    free(d);
    plat_mutex_init(&g_rom_lock);
    rt_log("fs: RomFS image %#llx bytes, %u extents, tree %s", (unsigned long long)g_rom_size, g_next, cfg->romfs_root);
    ue_cmdline_patch();
    g_rom_key = g_rom_size;
    buttons_patch();
    rc_init();   // (after the patches, which may move g_ext)
}

static PlatFile *extent_file(Extent *e) {
    plat_mutex_lock(&g_rom_lock);
    if (!e->f) {
        e->f = plat_open(e->path, 0);
        if (!e->f) rt_fatal("fs: cannot open RomFS file %s", e->path);
        if (rt_trace & RT_TRACE_FS) rt_log("fs: opened %s", e->path);
    }
    PlatFile *f = e->f;
    plat_mutex_unlock(&g_rom_lock);
    return f;
}

// Read-ahead for small sequential reads: the game's loader threads read the paks in pieces of a few KiB, one after
// another; each was a pread of its own. A small read (up to RA_SMALL) that continues where an earlier read of the same
// file ended reads RA_WINDOW bytes from there instead and keeps them; later small reads inside a kept window are copies.
// Random small reads stay single preads, large reads always are. The RomFS is read-only, so kept bytes never go stale.
#define RA_SMALL (64u << 10)
#define RA_WINDOW (512u << 10)
#define RA_SLOTS 8
#define RA_TRACK 16
static struct { const Extent *e; uint64_t off, len, used; uint8_t *buf; } g_ra[RA_SLOTS];
static struct { const Extent *e; uint64_t end; } g_ra_end[RA_TRACK];   // where recent reads ended, per file
static uint64_t g_ra_clock, g_ra_hits, g_ra_fills;
static unsigned g_ra_next_end;

// The RomFS cache: the game streams from FFRS-Switch.ucas in blocks of 256 KiB, one after another, and keeps none of
// them: every battle reads about 40 MiB again (map, enemies, effects), in 160 to 170 blocks strewn over 5.5 GB. On the
// console's hard disk that is about 1 s, and the game thread waits for it. The blocks read last stay in RAM: in traces of
// 16 battles 128 MiB held all but a few blocks of every battle after the first; long walks go round in more than that,
// 160 MiB held those too. The memory is the upper end of the
// direct memory, in segments that go back one at a time when it runs low (fs_cache_give: vk_backend.c tex_trim, the
// replay thread) and may return later (fs_cache_grow). Copies are made without the lock on pinned blocks: a copy can
// stop in a page fault that waits for the very memory fs_cache_give frees.
#define RC_BLOCK (256u << 10)
#define RC_SEG (32u << 20)
#define RC_PER_SEG (RC_SEG / RC_BLOCK)
#define RC_SEGS 8
typedef struct { const Extent *e; uint64_t block, used; int pins, ready; } RcSlot;
static struct { uint8_t *p; int pins, dying; RcSlot s[RC_PER_SEG]; } g_rc[RC_SEGS];
static PlatMutex g_rc_lock;
static int g_rc_want;   // segments wished for (romfs_cache_mib)
static uint64_t g_rc_new;   // blocks put in so far
static uint64_t g_rc_clock, g_rc_hits, g_rc_misses, g_rc_bytes, g_rc_given;

static int rc_take(int i) {   // holding g_rc_lock
    uint8_t *p = plat_high_take((uint64_t)(g_rc_want - 1 - i) * RC_SEG, RC_SEG);   // (segment 0 is the lowest: it goes first)
    if (!p) return 0;
    memset(g_rc[i].s, 0, sizeof g_rc[i].s);
    g_rc[i].pins = g_rc[i].dying = 0;
    g_rc[i].p = p;
    __atomic_fetch_add(&g_rc_bytes, RC_SEG, __ATOMIC_RELAXED);
    return 1;
}
static void rc_drop(int i) {   // holding g_rc_lock, nothing pinned
    plat_high_give(g_rc[i].p, (uint64_t)(g_rc_want - 1 - i) * RC_SEG, RC_SEG);
    g_rc[i].p = NULL;
    g_rc[i].dying = 0;
    g_rc_given++;
}
static void rc_init(void) {
    plat_mutex_init(&g_rc_lock);
    g_rc_want = ff_cfg_int("romfs_cache_mib", 160) / (int)(RC_SEG >> 20);
    if (g_rc_want > RC_SEGS) g_rc_want = RC_SEGS;
    for (int i = 0; i < g_rc_want; i++) rc_take(i);
    int ahead = ff_cfg_on("romfs_read_ahead", 1) && fs_cache_bytes();
    if (ahead) ahead = plat_thread_start(warm_thread, NULL, "romfs-ahead", 256u << 10) != NULL;
    rt_log("fs: RomFS cache: %llu MiB, the last session's blocks read ahead: %s", (unsigned long long)(fs_cache_bytes() >> 20),
           ahead ? "yes" : "no");
}
uint64_t fs_cache_bytes(void) { return __atomic_load_n(&g_rc_bytes, __ATOMIC_RELAXED); }

// At least `want` bytes less cache, as far as there is any: the bytes that are free now.
uint64_t fs_cache_give(uint64_t want) {
    if (!fs_cache_bytes()) return 0;
    uint64_t got = 0;
    plat_mutex_lock(&g_rc_lock);
    for (int i = 0; i < g_rc_want && got < want; i++) {
        if (!g_rc[i].p || g_rc[i].dying) continue;
        __atomic_fetch_sub(&g_rc_bytes, RC_SEG, __ATOMIC_RELAXED);
        if (g_rc[i].pins) g_rc[i].dying = 1;   // (goes when the copy ends)
        else rc_drop(i), got += RC_SEG;
    }
    plat_mutex_unlock(&g_rc_lock);
    return got;
}
// One segment back in its place, if that is still free.
int fs_cache_grow(void) {
    int ok = 0;
    if (fs_cache_bytes() >= (uint64_t)(g_rc_want > 0 ? g_rc_want : 0) * RC_SEG) return 0;
    plat_mutex_lock(&g_rc_lock);
    for (int i = g_rc_want - 1; i >= 0 && !ok; i--)
        if (!g_rc[i].p) ok = rc_take(i);
    plat_mutex_unlock(&g_rc_lock);
    return ok;
}
void fs_cache_text(char *buf, size_t n) {
    if (n) buf[0] = 0;
    if (!g_rc_want) return;
    plat_mutex_lock(&g_rc_lock);
    uint64_t hits = g_rc_hits, all = hits + g_rc_misses, given = g_rc_given;
    plat_mutex_unlock(&g_rc_lock);
    snprintf(buf, n, "RomFS cache %llu MiB, %llu of %llu blocks from it, %llu segments given back",
             (unsigned long long)(fs_cache_bytes() >> 20), (unsigned long long)hits, (unsigned long long)all, (unsigned long long)given);
}

static void rc_unpin(int i, RcSlot *s) {   // a copy out of the block, or the one into it, ended
    plat_mutex_lock(&g_rc_lock);
    s->ready = 1;
    s->pins--;
    if (!--g_rc[i].pins && g_rc[i].dying) rc_drop(i);
    plat_mutex_unlock(&g_rc_lock);
}

// [o, o+n) of e, inside block b, from the cache: 1 when it was there.
static int rc_get(const Extent *e, uint64_t b, uint8_t *out, uint64_t o, uint64_t n, int count) {
    if (!fs_cache_bytes()) return 0;
    plat_mutex_lock(&g_rc_lock);
    for (int i = 0; i < g_rc_want; i++) {
        if (!g_rc[i].p || g_rc[i].dying) continue;
        for (int k = 0; k < (int)RC_PER_SEG; k++) {
            RcSlot *s = &g_rc[i].s[k];
            if (s->block != b || s->e != e || !s->ready) continue;
            s->used = ++g_rc_clock;
            s->pins++, g_rc[i].pins++;
            g_rc_hits += count;
            plat_mutex_unlock(&g_rc_lock);
            memcpy(out, g_rc[i].p + (uint64_t)k * RC_BLOCK + (o - b * RC_BLOCK), n);
            rc_unpin(i, s);
            return 1;
        }
    }
    g_rc_misses += count;
    plat_mutex_unlock(&g_rc_lock);
    return 0;
}

// Block b of e, just read from the disk, in place of the block not used for the longest time.
static void rc_put(const Extent *e, uint64_t b, const uint8_t *data, uint64_t n) {
    if (!fs_cache_bytes()) return;
    int vi = -1, vk = 0;
    plat_mutex_lock(&g_rc_lock);
    for (int i = 0; i < g_rc_want; i++) {
        if (!g_rc[i].p || g_rc[i].dying) continue;
        for (int k = 0; k < (int)RC_PER_SEG; k++) {
            RcSlot *s = &g_rc[i].s[k];
            if (s->block == b && s->e == e) {   // (two threads read it at once)
                plat_mutex_unlock(&g_rc_lock);
                return;
            }
            if (!s->pins && (vi < 0 || s->used < g_rc[vi].s[vk].used)) vi = i, vk = k;
        }
    }
    if (vi >= 0) {
        RcSlot *s = &g_rc[vi].s[vk];
        *s = (RcSlot){.e = e, .block = b, .used = ++g_rc_clock, .pins = 1};
        g_rc[vi].pins++;
        g_rc_new++;
    }
    plat_mutex_unlock(&g_rc_lock);
    if (vi < 0) return;
    memcpy(g_rc[vi].p + (uint64_t)vk * RC_BLOCK, data, n);
    rc_unpin(vi, &g_rc[vi].s[vk]);
}

// A read of the RomFS file, retried when it comes back short: a host file system under load (WSL's /mnt drives with
// two game instances) has returned 0 bytes in the middle of a file. Fatal only when it stays short.
static void extent_read_all(Extent *e, uint8_t *out, uint64_t o, uint64_t n) {
    uint64_t done = 0;
    for (int tries = 0; done < n; tries++) {
        uint64_t t0 = plat_now_ns();
        int64_t r = plat_pread(extent_file(e), out + done, n - done, o + done);
        __atomic_fetch_add(&g_disk_ns, plat_now_ns() - t0, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_disk_reads, 1, __ATOMIC_RELAXED);
        if (r > 0) __atomic_fetch_add(&g_disk_bytes, (uint64_t)r, __ATOMIC_RELAXED);
        if (r > 0) { done += (uint64_t)r; tries = -1; continue; }
        if (tries >= 8)
            rt_fatal("fs: short read of %s at %#llx (%llu of %llu bytes after %d tries)", e->path,
                     (unsigned long long)o, (unsigned long long)done, (unsigned long long)n, tries + 1);
        rt_log("fs: short read of %s at %#llx (%llu of %llu bytes): trying again", e->path,
               (unsigned long long)(o + done), (unsigned long long)done, (unsigned long long)n);
        plat_sleep_ns(20000000ull << (tries < 4 ? tries : 4));
    }
}

// ---- the cache's contents of the session before (romfs_cache.bin beside the save folder): the area where the player
// left off, its battles included. As soon as the game has loaded that area again (WARM_MIN of the last WARM_WIN blocks
// it read are on the list; while the game starts up to 70 are) the rest is read ahead into the cache, one block at a
// time and only while the game reads nothing, so that the session's first battle finds its blocks as the later ones do.
// Once a session.
#define WARM_MAX 512u          // blocks on the list (128 of the cache's 160 MiB)
#define WARM_WIN 128u
#define WARM_MIN 96u
#define WARM_QUIET 300000000ull   // ns without a read of the game
#define WARM_SAVE_FIRST 240000000000ull   // the list is written from then on (not by a look at the title screen)
#define WARM_SAVE_EVERY 60000000000ull
typedef struct { uint32_t ext, block; } WarmId;
static WarmId g_warm[WARM_MAX];   // (under g_rc_lock, as the next two lines)
static uint32_t g_nwarm, g_warm_hits, g_warm_at;
static uint8_t g_warm_hit[WARM_WIN];               // the last blocks the game read: on the list?
static _Atomic uint64_t g_rom_last;                // when the game's last read ended
static _Atomic int g_rom_busy;                     // reads under way
int fs_romfs_idle(uint64_t ns) {                  // the game has read nothing for that long (vk_backend.c ahead_step)
    return !atomic_load(&g_rom_busy) && (int64_t)(plat_now_ns() - atomic_load(&g_rom_last)) >= (int64_t)ns;
}

static void warm_note(const Extent *e, uint64_t b) {   // the game reads block b of e
    uint32_t x = (uint32_t)(e - g_ext);
    uint8_t hit = 0;
    plat_mutex_lock(&g_rc_lock);
    for (uint32_t i = 0; i < g_nwarm && !hit; i++) hit = g_warm[i].block == b && g_warm[i].ext == x;
    uint8_t *w = &g_warm_hit[g_warm_at++ % WARM_WIN];
    g_warm_hits += hit - *w, *w = hit;
    plat_mutex_unlock(&g_rc_lock);
}

static int rc_has(const Extent *e, uint64_t b) {
    int has = 0;
    plat_mutex_lock(&g_rc_lock);
    for (int i = 0; i < g_rc_want && !has; i++)
        for (int k = 0; g_rc[i].p && !g_rc[i].dying && k < (int)RC_PER_SEG && !has; k++)
            has = g_rc[i].s[k].block == b && g_rc[i].s[k].e == e;
    plat_mutex_unlock(&g_rc_lock);
    return has;
}

static int warm_cmp(const void *a, const void *b) {
    const WarmId *x = a, *y = b;
    return x->ext != y->ext ? (x->ext < y->ext ? -1 : 1) : x->block != y->block ? (x->block < y->block ? -1 : 1) : 0;
}
static uint64_t warm_sum(const WarmId *v, uint32_t n) {
    uint64_t h = 0xcbf29ce484222325ull ^ g_rom_key;
    for (uint32_t i = 0; i < n; i++) h = (h ^ ((uint64_t)v[i].ext << 32 | v[i].block)) * 0x100000001b3ull;
    return h;
}
typedef struct { char magic[4]; uint32_t n; uint64_t sum; } WarmHead;

static void warm_load(const char *path, WarmId *v) {
    PlatFile *f = plat_open(path, 0);
    if (!f) return;
    WarmHead h;
    int ok = plat_pread(f, &h, sizeof h, 0) == sizeof h && !memcmp(h.magic, "FFRC", 4) && h.n <= WARM_MAX &&
             plat_pread(f, v, h.n * sizeof *v, sizeof h) == (int64_t)(h.n * sizeof *v) && h.sum == warm_sum(v, h.n);
    for (uint32_t i = 0; ok && i < h.n; i++)
        ok = v[i].ext < g_next && g_ext[v[i].ext].kind && (uint64_t)v[i].block * RC_BLOCK < g_ext[v[i].ext].size;
    plat_close(f);
    if (!ok) {
        rt_log("fs: %s is not usable: ignored", path);
        return;
    }
    plat_mutex_lock(&g_rc_lock);
    memcpy(g_warm, v, h.n * sizeof *v);
    g_nwarm = h.n;
    plat_mutex_unlock(&g_rc_lock);
    rt_log("fs: %u RomFS blocks of the last session listed", h.n);
}

typedef struct { uint64_t used; WarmId id; } WarmUse;
static int warm_newer(const void *a, const void *b) {
    const WarmUse *x = a, *y = b;
    return x->used > y->used ? -1 : x->used < y->used;
}
static void warm_save(const char *path, WarmId *v) {   // the WARM_MAX blocks used last, in the order of the file
    static WarmUse u[RC_SEGS * RC_PER_SEG];
    uint32_t n = 0;
    plat_mutex_lock(&g_rc_lock);
    for (int i = 0; i < g_rc_want; i++)
        for (int k = 0; g_rc[i].p && k < (int)RC_PER_SEG; k++) {
            const RcSlot *s = &g_rc[i].s[k];
            if (s->ready) u[n++] = (WarmUse){s->used, {(uint32_t)(s->e - g_ext), (uint32_t)s->block}};
        }
    plat_mutex_unlock(&g_rc_lock);
    qsort(u, n, sizeof *u, warm_newer);
    if (n > WARM_MAX) n = WARM_MAX;
    for (uint32_t i = 0; i < n; i++) v[i] = u[i].id;
    qsort(v, n, sizeof *v, warm_cmp);
    PlatFile *f = n ? plat_open(path, 1) : NULL;
    if (!f) return;
    WarmHead h = {{'F', 'F', 'R', 'C'}, n, warm_sum(v, n)};
    if (plat_pwrite(f, v, n * sizeof *v, sizeof h) == (int64_t)(n * sizeof *v)) plat_pwrite(f, &h, sizeof h, 0);
    plat_close(f);
}

static void warm_thread(void *arg) {
    static char path[1024];
    static WarmId v[WARM_MAX];
    (void)arg;
    plat_thread_name("romfs-ahead");
    plat_thread_background();
    const char *p = plat_getenv("FF_ROMFS_LIST");
    if (p) snprintf(path, sizeof path, "%s", p);
    else snprintf(path, sizeof path, "%s/../romfs_cache.bin", rt_config()->save);
    warm_load(path, v);
    uint8_t *buf = NULL;
    uint32_t next = 0, done = 0;
    int warming = 0;
    uint64_t saved_at = plat_now_ns() + WARM_SAVE_FIRST - WARM_SAVE_EVERY, saved_new = 0, t0 = 0;
    for (;;) {
        uint64_t now = plat_now_ns(), last = atomic_load(&g_rom_last);
        if (atomic_load(&g_rom_busy) || (int64_t)(now - last) < (int64_t)WARM_QUIET) {
            plat_sleep_ns(50000000ull);
            continue;
        }
        plat_mutex_lock(&g_rc_lock);
        if (!warming && g_nwarm && g_warm_hits >= WARM_MIN) warming = 1, next = done = 0, t0 = now;
        WarmId id = warming && next < g_nwarm ? g_warm[next] : (WarmId){0, 0};
        int more = warming && next < g_nwarm;
        uint64_t fresh = g_rc_new;
        plat_mutex_unlock(&g_rc_lock);
        if (more && fs_cache_bytes() >= (uint64_t)WARM_MAX * RC_BLOCK && (buf || (buf = malloc(RC_BLOCK)))) {
            Extent *e = &g_ext[id.ext];
            next++;
            if (rc_has(e, id.block)) continue;
            uint64_t o = (uint64_t)id.block * RC_BLOCK, n = e->size - o < RC_BLOCK ? e->size - o : RC_BLOCK;
            if (plat_pread(extent_file(e), buf, n, o) == (int64_t)n) rc_put(e, id.block, buf, n), done++;
            continue;
        }
        if (warming) {
            if (done) rt_log("fs: %u RomFS blocks of the last session read ahead in %.1f s", done, (now - t0) / 1e9);
            warming = 0;
            free(buf), buf = NULL;
            plat_mutex_lock(&g_rc_lock);
            g_nwarm = 0;   // once: from here on the cache holds what this session uses
            plat_mutex_unlock(&g_rc_lock);
        }
        if ((int64_t)(now - saved_at) >= (int64_t)WARM_SAVE_EVERY && fresh >= saved_new + 32) {
            warm_save(path, v);
            saved_at = now, saved_new = fresh;
        }
        plat_sleep_ns(100000000ull);
    }
}

// A read above RA_SMALL: what the cache has as copies, each run of missing blocks in one read as before.
static void extent_read_cached(Extent *e, uint8_t *out, uint64_t o, uint64_t n) {
    uint64_t end = o + n, from = o;   // [from, at) is still to be read
    for (uint64_t at = o, next; at < end; at = next) {
        uint64_t b = at / RC_BLOCK;
        next = (b + 1) * RC_BLOCK < end ? (b + 1) * RC_BLOCK : end;
        warm_note(e, b);
        int hit = rc_get(e, b, out + (at - o), at, next - at, 1);
        if (hit && from < at) extent_read_all(e, out + (from - o), from, at - from);
        if (!hit && next == end) extent_read_all(e, out + (from - o), from, end - from);
        if (!hit && next < end) continue;
        for (uint64_t k = from / RC_BLOCK; k * RC_BLOCK < (hit ? at : end); k++) {   // whole blocks (or the file's end)
            uint64_t a = k * RC_BLOCK, z = a + RC_BLOCK < e->size ? a + RC_BLOCK : e->size;
            if (a >= from && z <= end) rc_put(e, k, out + (a - o), z - a);
        }
        from = next;
    }
}

static void extent_pread(Extent *e, uint8_t *out, uint64_t o, uint64_t n) {
    if (n > RA_SMALL && fs_cache_bytes()) {
        extent_read_cached(e, out, o, n);
        return;
    }
    if (n <= RA_SMALL) {
        int seq = 0;
        if (n && o / RC_BLOCK == (o + n - 1) / RC_BLOCK && rc_get(e, o / RC_BLOCK, out, o, n, 0)) return;
        plat_mutex_lock(&g_rom_lock);
        for (int i = 0; i < RA_SLOTS; i++)
            if (g_ra[i].e == e && o >= g_ra[i].off && o + n <= g_ra[i].off + g_ra[i].len) {
                memcpy(out, g_ra[i].buf + (o - g_ra[i].off), n);
                g_ra[i].used = ++g_ra_clock;
                g_ra_hits++;
                plat_mutex_unlock(&g_rom_lock);
                return;
            }
        for (int i = 0; i < RA_SLOTS && !seq; i++)   // runs past the end of a kept window
            seq = g_ra[i].e == e && o >= g_ra[i].off && o - g_ra[i].off <= g_ra[i].len;
        for (int i = 0; i < RA_TRACK && !seq; i++)
            seq = g_ra_end[i].e == e && o >= g_ra_end[i].end && o - g_ra_end[i].end <= RA_SMALL;
        if (!seq) {
            g_ra_end[g_ra_next_end].e = e, g_ra_end[g_ra_next_end].end = o + n;
            g_ra_next_end = (g_ra_next_end + 1) % RA_TRACK;
        }
        plat_mutex_unlock(&g_rom_lock);
        uint64_t len = e->size - o < RA_WINDOW ? e->size - o : RA_WINDOW;
        uint8_t *w = seq && len > n ? malloc(len) : NULL;
        if (w) {
            extent_read_all(e, w, o, len);
            memcpy(out, w, n);
            plat_mutex_lock(&g_rom_lock);
            int v = 0;
            for (int i = 1; i < RA_SLOTS; i++)
                if (g_ra[i].used < g_ra[v].used) v = i;
            free(g_ra[v].buf);
            g_ra[v].e = e, g_ra[v].off = o, g_ra[v].len = len, g_ra[v].buf = w, g_ra[v].used = ++g_ra_clock;
            g_ra_fills++;
            plat_mutex_unlock(&g_rom_lock);
            return;
        }
    }
    extent_read_all(e, out, o, n);
}

static const char *extent_name(uint64_t off) {
    for (uint32_t i = 0; i < g_next; i++)
        if (off >= g_ext[i].off && off < g_ext[i].off + g_ext[i].size)
            return g_ext[i].kind ? g_ext[i].path + strlen(rt_config()->romfs_root) + 1 : "(romfs tables)";
    return "(gap)";
}

// gfx/pipe_ahead.c (not in a build without graphics): the shader code the game loads names the pipelines it needs soon
__attribute__((weak)) void ahead_rom_read(uint64_t off, uint64_t n);

static void rom_read(uint64_t off, uint8_t *out, uint64_t n) {
    uint64_t end = off + n, pos = off;   // bytes below pos are written; gaps between extents read as zero
    // binary search for the first extent ending after off
    uint32_t lo = 0, hi = g_next;
    while (lo < hi) {
        uint32_t m = (lo + hi) / 2;
        if (g_ext[m].off + g_ext[m].size <= off) lo = m + 1;
        else hi = m;
    }
    for (uint32_t i = lo; i < g_next && g_ext[i].off < end; i++) {
        Extent *e = &g_ext[i];
        uint64_t a = off > e->off ? off : e->off, b = end < e->off + e->size ? end : e->off + e->size;
        if (a >= b) continue;
        if (a > pos) memset(out + (pos - off), 0, a - pos);
        if (i == g_ucas && ahead_rom_read) ahead_rom_read(a - e->off, b - a);
        if (e->kind == 0) memcpy(out + (a - off), e->bytes + (a - e->off), b - a);
        else extent_pread(e, out + (a - off), a - e->off, b - a);
        if (i == g_utoc) buttons_toc(a - e->off, out + (a - off), b - a);
        pos = b;
    }
    if (pos < end) memset(out + (pos - off), 0, end - pos);
}

// ---- UE's command line. UE on the Switch reads its command line from the RomFS file
// /UECommandLine.txt (-project=...). The settings ue_args (free text) and render_mode=handheld (UE's handheld device
// profile, -DeviceProfile=Switch_Handheld_Deferred) are appended: the file's entry in the RomFS file table (kept in
// memory, a "bytes" extent of the index) is pointed at a new extent past the end of the image that holds the longer
// text. This shipping build parses -DeviceProfile= (and -dp=) but has no -ini: / -dpcvars / -ExecCmds overrides
// (their strings are not in main), so single cvars cannot be set this way. Read once, at the first RomFS access:
// changes need a restart.
static void ue_cmdline_extra(char *out, size_t n) {
    out[0] = 0;
    const char *dp = ff_device_profile();
    if (dp) snprintf(out + strlen(out), n - strlen(out), " -DeviceProfile=%s", dp);
    const char *a = ff_cfg("ue_args", NULL);
    if (a && *a) snprintf(out + strlen(out), n - strlen(out), " %s", a);
}

static Extent *ext_bytes_at(uint64_t off, uint64_t n) {   // the in-memory extent holding [off, off+n)
    for (uint32_t i = 0; i < g_next; i++)
        if (g_ext[i].kind == 0 && off >= g_ext[i].off && off + n <= g_ext[i].off + g_ext[i].size) return &g_ext[i];
    return NULL;
}

static void ue_cmdline_patch(void) {
    char extra[1024];
    ue_cmdline_extra(extra, sizeof extra);
    if (!extra[0]) return;
    uint64_t h[10];   // RomFS header: size, dir hash, dir meta, file hash, file meta (offset, size each), data offset
    rom_read(0, (uint8_t *)h, sizeof h);
    if (h[0] != 0x50 || h[8] > 1u << 24) {
        rt_log("fs: UECommandLine.txt not patched: unexpected RomFS header");
        return;
    }
    uint8_t *meta = malloc(h[8]);
    rom_read(h[7], meta, h[8]);
    static const char name[] = "UECommandLine.txt";
    for (uint64_t p = 0; p + 0x20 <= h[8];) {
        uint32_t parent, nlen;
        uint64_t doff, dsize;
        memcpy(&parent, meta + p, 4);
        memcpy(&doff, meta + p + 8, 8);
        memcpy(&dsize, meta + p + 16, 8);
        memcpy(&nlen, meta + p + 28, 4);
        if (parent == 0 && nlen == sizeof name - 1 && p + 0x20 + nlen <= h[8] && !memcmp(meta + p + 0x20, name, nlen) &&
            dsize < 4096) {
            char *text = malloc(dsize + strlen(extra) + 1);
            rom_read(h[9] + doff, (uint8_t *)text, dsize);
            uint64_t len = dsize;
            while (len && (text[len - 1] == '\n' || text[len - 1] == '\r' || text[len - 1] == 0 || text[len - 1] == ' ')) len--;
            memcpy(text + len, extra, strlen(extra) + 1);
            len += strlen(extra);
            Extent *t = ext_bytes_at(h[7] + p, 0x20);
            uint64_t at = (g_rom_size + 15) & ~15ull;
            if (!t) {
                rt_log("fs: UECommandLine.txt not patched: its table entry is not in memory");
                free(text);
                break;
            }
            uint64_t nd = at - h[9];
            memcpy(t->bytes + (h[7] + p - t->off) + 8, &nd, 8);
            memcpy(t->bytes + (h[7] + p - t->off) + 16, &len, 8);
            g_ext = realloc(g_ext, sizeof *g_ext * (g_next + 1));
            g_ext[g_next++] = (Extent){at, len, 0, (uint8_t *)text, NULL, NULL};
            g_rom_size = at + len;
            rt_log("fs: UECommandLine.txt is now \"%.*s\" (%llu bytes)", (int)len, text, (unsigned long long)len);
            free(meta);
            return;
        }
        p += (0x20 + nlen + 3) & ~3ull;
    }
    free(meta);
    rt_log("fs: UECommandLine.txt not found in the RomFS file table: not patched");
}

// ---- PS4 button pictures (buttons.c): they lie past the end of the image, in an extent of their own, and the entry of
// FFRS-Switch.ucas in the file table is made long enough to reach them. No other offset of the image changes; the files
// between the container's end and the pictures are never named by its block table.
static void utoc_read(uint64_t off, uint8_t *out, uint64_t n) { rom_read(g_ext[g_utoc].off + off, out, n); }

static void buttons_patch(void) {
    if (g_ucas == 0xffffffffu || g_utoc == 0xffffffffu) return;
    uint64_t h[10], ucas = g_ext[g_ucas].off, size = g_ext[g_ucas].size;
    rom_read(0, (uint8_t *)h, sizeof h);
    if (h[0] != 0x50 || h[8] > 1u << 24) return;
    uint8_t *meta = malloc(h[8]), *entry = NULL;
    rom_read(h[7], meta, h[8]);
    for (uint64_t p = 0; p + 0x20 <= h[8] && !entry;) {   // the file entry with this data offset and size
        uint64_t v[2];
        uint32_t nlen;
        memcpy(v, meta + p + 8, 16);
        memcpy(&nlen, meta + p + 28, 4);
        if (h[9] + v[0] == ucas && v[1] == size) {
            Extent *t = ext_bytes_at(h[7] + p, 0x20);
            if (!t) break;
            entry = t->bytes + (h[7] + p - t->off);
        }
        p += (0x20 + (uint64_t)nlen + 3) & ~3ull;
    }
    free(meta);
    uint64_t at = (g_rom_size + 0xffff) & ~0xffffull;
    at += (ucas - at) & 15;   // a multiple of 16 in the container
    uint8_t *data = NULL;
    uint64_t n = entry ? buttons_init(g_ext[g_utoc].size, size, at - ucas, utoc_read, &data) : 0;
    if (!entry) rt_log("buttons: the container is not in the RomFS file table; the game's own pictures stay");
    if (!n) return;
    uint64_t longer = at + n - ucas;
    memcpy(entry + 16, &longer, 8);
    g_ext = realloc(g_ext, sizeof *g_ext * (g_next + 1));
    g_ext[g_next++] = (Extent){at, n, 0, data, NULL, NULL};
    g_rom_size = at + n;
}

static void storage_romfs(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: {   // Read(s64 offset, s64 size, B buffer)
        uint64_t off = ipc_u64(rq, 0), size = ipc_u64(rq, 8);
        IpcBuffer b = ipc_out_buf(rq, 0);
        if (size > b.size) size = b.size;
        if (off > g_rom_size || size > g_rom_size - off) {
            rs->result = FS_OUT_OF_RANGE;
            return;
        }
        uint64_t t0 = plat_now_ns();
        atomic_fetch_add(&g_rom_busy, 1);
        rom_read(off, ipc_guest(b.addr, size), size);
        uint64_t t1 = plat_now_ns(), dt = t1 - t0;
        atomic_store(&g_rom_last, t1);
        atomic_fetch_sub(&g_rom_busy, 1);
        uint64_t ns = __atomic_add_fetch(&g_rom_ns, dt, __ATOMIC_RELAXED);
        uint64_t k = __atomic_add_fetch(&g_rom_reads, 1, __ATOMIC_RELAXED);
        uint64_t bytes = __atomic_add_fetch(&g_rom_bytes, size, __ATOMIC_RELAXED);
        if (k <= 40 || (rt_trace & RT_TRACE_FS) || (k & (k - 1)) == 0)
            rt_log("fs: RomFS read #%llu %#llx+%#llx %s in %.2f ms (so far %.1f MiB, %.2f s in reads; read-ahead %llu "
                   "windows, %llu reads from them)", (unsigned long long)k, (unsigned long long)off, (unsigned long long)size,
                   extent_name(off), dt / 1e6, bytes / 1048576.0, ns / 1e9, (unsigned long long)g_ra_fills,
                   (unsigned long long)g_ra_hits);
        return;
    }
    case 1: case 3: rs->result = FS_UNSUPPORTED; return;   // Write, SetSize: read-only
    case 2: return;                                          // Flush
    case 4: ipc_out_u64(rs, g_rom_size); return;            // GetSize
    case 5: {                                                // OperateRange(u32 op, s64 off, s64 size) -> RangeInfo
        uint8_t info[0x40] = {0};
        ipc_out(rs, info, sizeof info);
        return;
    }
    default: ipc_unimplemented(o, rq, rs);
    }
}

void fs_romfs_stats(FsStats *s) {
    s->reads = __atomic_load_n(&g_rom_reads, __ATOMIC_RELAXED), s->bytes = __atomic_load_n(&g_rom_bytes, __ATOMIC_RELAXED);
    s->ns = __atomic_load_n(&g_rom_ns, __ATOMIC_RELAXED);
    s->disk = __atomic_load_n(&g_disk_reads, __ATOMIC_RELAXED), s->disk_bytes = __atomic_load_n(&g_disk_bytes, __ATOMIC_RELAXED);
    s->disk_ns = __atomic_load_n(&g_disk_ns, __ATOMIC_RELAXED);
}
uint64_t fs_romfs_reads(void) { return __atomic_load_n(&g_rom_reads, __ATOMIC_RELAXED); }

// ---------------------------------------------------------------- host directory file systems (save data)
typedef struct { char root[768]; } HostFs;
typedef struct { PlatFile *f; uint32_t mode; char path[1024]; } HostFile;
typedef struct { uint8_t *entries; uint64_t n, pos; } HostDir;

// The guest path from the X buffer: "/a/b". Rejects "..". Writes root + path to out.
static int fs_path(const HostFs *fs, const IpcRequest *rq, char *out, size_t n, char *guest, size_t gn) {
    IpcBuffer b = ipc_in_buf(rq, 0);
    size_t len = 0;
    if (b.size) {
        const char *p = ipc_guest(b.addr, b.size);
        while (len < b.size && len < gn - 1 && p[len]) len++;
        memcpy(guest, p, len);
    }
    guest[len] = 0;
    if (strstr(guest, "..")) return 0;
    const char *g = guest;
    while (*g == '/') g++;
    snprintf(out, n, "%s/%s", fs->root, g);
    size_t l = strlen(out);
    while (l > 1 && out[l - 1] == '/') out[--l] = 0;
    return 1;
}

static void file_close(void *s) {
    HostFile *h = s;
    plat_close(h->f);
    free(h);
}

static void host_file(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    HostFile *h = o->state;
    switch (rq->cmd) {
    case 0: {   // Read(u32 option, pad, s64 offset, s64 size, B buffer) -> s64 bytes
        uint64_t off = ipc_u64(rq, 8), size = ipc_u64(rq, 16);
        IpcBuffer b = ipc_out_buf(rq, 0);
        if (size > b.size) size = b.size;
        int64_t r = size ? plat_pread(h->f, ipc_guest(b.addr, size), size, off) : 0;
        if (r < 0) rt_fatal("fs: read error on %s", h->path);
        if (rt_trace & RT_TRACE_FS) rt_log("fs: read %s %#llx+%#llx -> %lld", h->path, (unsigned long long)off,
                                           (unsigned long long)size, (long long)r);
        ipc_out_u64(rs, (uint64_t)r);
        return;
    }
    case 1: {   // Write(u32 option, pad, s64 offset, s64 size, A buffer)
        uint64_t off = ipc_u64(rq, 8), size = ipc_u64(rq, 16);
        IpcBuffer b = ipc_in_buf(rq, 0);
        if (size > b.size) size = b.size;
        if (size && plat_pwrite(h->f, ipc_guest(b.addr, size), size, off) != (int64_t)size)
            rt_fatal("fs: write error on %s", h->path);
        if (rt_trace & RT_TRACE_FS) rt_log("fs: write %s %#llx+%#llx", h->path, (unsigned long long)off,
                                           (unsigned long long)size);
        return;
    }
    case 2: return;   // Flush
    case 3: if (plat_truncate(h->f, ipc_u64(rq, 0))) rs->result = FS_UNSUPPORTED; return;   // SetSize
    case 4: ipc_out_u64(rs, (uint64_t)plat_file_size(h->f)); return;                        // GetSize
    case 5: {   // OperateRange
        uint8_t info[0x40] = {0};
        ipc_out(rs, info, sizeof info);
        return;
    }
    default: ipc_unimplemented(o, rq, rs);
    }
}

typedef struct { HostDir *d; uint32_t mode; } DirCtx;
static void dir_add(void *ctx, const char *name, int is_dir, uint64_t size) {
    DirCtx *c = ctx;
    if (!((is_dir && (c->mode & 1)) || (!is_dir && (c->mode & 2)))) return;
    c->d->entries = realloc(c->d->entries, (c->d->n + 1) * 0x310);
    uint8_t *e = c->d->entries + c->d->n++ * 0x310;
    memset(e, 0, 0x310);
    snprintf((char *)e, 0x301, "%s", name);
    e[0x304] = is_dir ? 0 : 1;
    memcpy(e + 0x308, &size, 8);
}

static void dir_close(void *s) {
    HostDir *d = s;
    free(d->entries);
    free(d);
}

static void host_dir(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    HostDir *d = o->state;
    switch (rq->cmd) {
    case 0: {   // Read(B buffer of DirectoryEntry) -> s64 count
        IpcBuffer b = ipc_out_buf(rq, 0);
        uint64_t k = b.size / 0x310, left = d->n - d->pos;
        if (k > left) k = left;
        if (k) memcpy(ipc_guest(b.addr, k * 0x310), d->entries + d->pos * 0x310, k * 0x310);
        d->pos += k;
        ipc_out_u64(rs, k);
        return;
    }
    case 1: ipc_out_u64(rs, d->n); return;   // GetEntryCount
    default: ipc_unimplemented(o, rq, rs);
    }
}

typedef struct { int empty; } EmptyCtx;
static void dir_any(void *ctx, const char *name, int is_dir, uint64_t size) {
    (void)name, (void)is_dir, (void)size;
    ((EmptyCtx *)ctx)->empty = 0;
}

static int remove_tree(const char *path, int keep_root);
typedef struct { const char *base; int fail; } TreeCtx;
static void tree_rm(void *ctx, const char *name, int is_dir, uint64_t size) {
    (void)size;
    TreeCtx *t = ctx;
    char p[1280];
    snprintf(p, sizeof p, "%s/%s", t->base, name);
    if (is_dir ? remove_tree(p, 0) : plat_remove(p)) t->fail = 1;
}
static int remove_tree(const char *path, int keep_root) {
    TreeCtx t = {path, 0};
    if (plat_dir_list(path, tree_rm, &t)) return -1;
    if (t.fail) return -1;
    return keep_root ? 0 : plat_remove(path);
}

static void host_fs(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    HostFs *fs = o->state;
    char path[1024], guest[0x301], path2[1024], guest2[0x301];
    switch (rq->cmd) {
    case 10: return;   // Commit
    case 11: ipc_out_u64(rs, 0x40000000ull); return;   // GetFreeSpaceSize
    case 12: ipc_out_u64(rs, 0x80000000ull); return;   // GetTotalSpaceSize
    }
    if (!fs_path(fs, rq, path, sizeof path, guest, sizeof guest)) {
        rs->result = FS_INVALID_PATH;
        return;
    }
    int ex = plat_exists(path);
    if (rt_trace & RT_TRACE_FS) rt_log("fs: %s cmd %u %s (exists %d)", o->name, rq->cmd, guest, ex);
    switch (rq->cmd) {
    case 0: {   // CreateFile(u32 option, pad, s64 size, X path)
        if (ex) {
            rs->result = FS_PATH_EXISTS;
            return;
        }
        PlatFile *f = plat_open(path, 1);
        if (!f) {
            rs->result = FS_PATH_NOT_FOUND;
            return;
        }
        plat_truncate(f, ipc_u64(rq, 8));
        plat_close(f);
        rt_log("fs: created %s:%s", o->name, guest);
        return;
    }
    case 1:   // DeleteFile
        rs->result = ex != 1 ? FS_PATH_NOT_FOUND : plat_remove(path) ? FS_UNSUPPORTED : 0;
        return;
    case 2:   // CreateDirectory
        rs->result = ex ? FS_PATH_EXISTS : plat_mkdir(path) ? FS_PATH_NOT_FOUND : 0;
        return;
    case 3: {   // DeleteDirectory
        if (ex != 2) {
            rs->result = FS_PATH_NOT_FOUND;
            return;
        }
        EmptyCtx e = {1};
        plat_dir_list(path, dir_any, &e);
        rs->result = !e.empty ? FS_NOT_EMPTY : plat_remove(path) ? FS_UNSUPPORTED : 0;
        return;
    }
    case 4: case 13:   // DeleteDirectoryRecursively, CleanDirectoryRecursively
        rs->result = ex != 2 ? FS_PATH_NOT_FOUND : remove_tree(path, rq->cmd == 13) ? FS_UNSUPPORTED : 0;
        return;
    case 5: case 6: {   // RenameFile, RenameDirectory (X0 old, X1 new)
        IpcRequest r2 = *rq;
        r2.x[0] = rq->x[1];
        r2.a[0] = rq->nx > 1 ? rq->x[1] : rq->a[0];
        r2.na = 0;
        if (!fs_path(fs, &r2, path2, sizeof path2, guest2, sizeof guest2)) {
            rs->result = FS_INVALID_PATH;
            return;
        }
        rs->result = !ex ? FS_PATH_NOT_FOUND : plat_exists(path2) ? FS_PATH_EXISTS : plat_rename(path, path2) ? FS_UNSUPPORTED : 0;
        return;
    }
    case 7:   // GetEntryType -> u32 (0 directory, 1 file)
        if (!ex) rs->result = FS_PATH_NOT_FOUND;
        else ipc_out_u32(rs, ex == 2 ? 0 : 1);
        return;
    case 8: {   // OpenFile(u32 mode, X path)
        uint32_t mode = ipc_u32(rq, 0);
        if (ex != 1) {
            rs->result = FS_PATH_NOT_FOUND;
            return;
        }
        HostFile *h = calloc(1, sizeof *h);
        h->f = plat_open(path, (mode & 6) != 0);
        h->mode = mode;
        snprintf(h->path, sizeof h->path, "%s:%s", o->name, guest);
        if (!h->f) rt_fatal("fs: cannot open %s", path);
        rt_log("fs: open %s mode %u", h->path, mode);
        ipc_out_object(rs, ipc_object_new("fs>IFile", host_file, h, file_close));
        return;
    }
    case 9: {   // OpenDirectory(u32 mode, X path)
        if (ex != 2) {
            rs->result = FS_PATH_NOT_FOUND;
            return;
        }
        HostDir *d = calloc(1, sizeof *d);
        DirCtx c = {d, ipc_u32(rq, 0)};
        plat_dir_list(path, dir_add, &c);
        ipc_out_object(rs, ipc_object_new("fs>IDirectory", host_dir, d, dir_close));
        return;
    }
    case 14: {   // GetFileTimeStampRaw -> created, accessed, modified, u8 valid
        uint64_t t[4] = {0, 0, 0, 0};
        if (!ex) {
            rs->result = FS_PATH_NOT_FOUND;
            return;
        }
        ipc_out(rs, t, sizeof t);
        return;
    }
    case 15: rs->result = FS_UNSUPPORTED; return;   // QueryEntry
    default: ipc_unimplemented(o, rq, rs);
    }
}

static IpcObject *host_fs_open(const char *name, const char *sub) {
    HostFs *fs = calloc(1, sizeof *fs);
    snprintf(fs->root, sizeof fs->root, "%s/%s", rt_config()->save, sub);
    plat_mkdir_p(fs->root);
    rt_log("fs: %s on %s", name, fs->root);
    return ipc_object_new(name, host_fs, fs, free);
}

static void save_info_reader(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: ipc_out_u64(rs, 0); return;   // ReadSaveDataInfo -> count 0
    default: ipc_unimplemented(o, rq, rs);
    }
}

// ---------------------------------------------------------------- fsp-srv
static void fsp_srv(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 1: return;   // SetCurrentProcess(pid)
    case 18: ipc_out_object(rs, host_fs_open("fs>sdcard", "sdcard")); return;   // OpenSdCardFileSystem
    case 22: case 23: return;   // CreateSaveDataFileSystem(BySystemSaveDataId)
    case 51: case 53: {         // Open(ReadOnly)SaveDataFileSystem(u8 space, SaveDataAttribute)
        const uint8_t *a = ipc_arg(rq, 8, 0x40);
        uint8_t type = a[0x20];   // SaveDataType: 0 system, 1 account, 2 bcat, 3 device, 4 temporary, 5 cache
        char sub[32];
        snprintf(sub, sizeof sub, "save%u", type);
        rt_log("fs: OpenSaveDataFileSystem space %u type %u", ((const uint8_t *)ipc_arg(rq, 0, 1))[0], type);
        ipc_out_object(rs, host_fs_open("fs>save", sub));
        return;
    }
    case 61: ipc_out_object(rs, ipc_object_new("fs>ISaveDataInfoReader", save_info_reader, NULL, NULL)); return;
    case 200: {   // OpenDataStorageByCurrentProcess
        if (!g_ext) rom_load();
        ipc_out_object(rs, ipc_object_new("fs>IStorage(RomFS)", storage_romfs, NULL, NULL));
        rt_log("fs: OpenDataStorageByCurrentProcess");
        return;
    }
    case 203: rs->result = RT_RESULT(2, 1001); return;   // OpenPatchDataStorageByCurrentProcess: no patch
    case 620: return;              // SetSdCardEncryptionSeed
    case 1003: case 1004: case 1006: return;   // DisableAutoSaveDataCreation, SetGlobalAccessLogMode, OutputAccessLog
    case 1005: ipc_out_u32(rs, 0); return;     // GetGlobalAccessLogMode (recorded 0)
    case 1011: {                               // GetProgramIndexForAccessLog -> index 0 of 1
        uint32_t v[2] = {0, 1};
        ipc_out(rs, v, 8);
        return;
    }
    default: ipc_unimplemented(o, rq, rs);
    }
}

IpcObject *fs_open_service(void) {
    static int once;
    if (!once++) {
        if (!g_ext) rom_load();
    }
    return ipc_object_new("fsp-srv", fsp_srv, NULL, NULL);
}
