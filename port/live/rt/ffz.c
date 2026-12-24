// FFZ1 reader (ffz.h): one thread reads the stored blocks in large sequential batches (the disk sees one stream of
// 8 MiB reads), worker threads decode the previous batch meanwhile. Two batch buffers; a batch buffer is reused only
// when every block in it is decoded.
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "ffz.h"
#include "platform.h"

#define BATCH (8u << 20)   // stored bytes per read
#define MAX_WORKERS 8

typedef struct { uint64_t off; uint32_t size, kind; } Entry;
enum { K_LZ4 = 0, K_STORED = 1, K_ZERO = 2 };

struct FfzFile {
    PlatFile *f;
    uint64_t raw, chunk, file_size;
    uint32_t count;
    uint8_t sha[32];
    Entry *e;
};

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

FfzFile *ffz_open(const char *path, const char **why) {
    const char *dummy;
    if (!why) why = &dummy;
    PlatFile *f = plat_open(path, 0);
    if (!f) return *why = "cannot open", NULL;
    uint8_t h[56];
    int64_t fsize = plat_file_size(f);
    if (fsize < (int64_t)sizeof h || plat_pread(f, h, sizeof h, 0) != (int64_t)sizeof h || memcmp(h, "FFZ1", 4)) {
        plat_close(f);
        return *why = "not an FFZ1 file", NULL;
    }
    FfzFile *z = calloc(1, sizeof *z);
    uint32_t hdr = rd32(h + 4);
    z->f = f;
    z->raw = rd64(h + 8);
    z->chunk = rd32(h + 16);
    z->count = rd32(h + 20);
    z->file_size = (uint64_t)fsize;
    memcpy(z->sha, h + 24, 32);
    *why = "damaged header";
    if (z->chunk < 0x1000 || z->chunk > (16u << 20) || (z->chunk & (z->chunk - 1)) ||
        z->count != (z->raw + z->chunk - 1) / z->chunk || hdr != sizeof h + (uint64_t)z->count * 16 ||
        hdr > z->file_size)
        goto bad;
    uint8_t *t = malloc((size_t)z->count * 16 + 1);
    z->e = calloc(z->count + 1, sizeof *z->e);
    if (!t || !z->e || plat_pread(f, t, (uint64_t)z->count * 16, sizeof h) != (int64_t)z->count * 16) {
        free(t);
        goto bad;
    }
    uint64_t at = hdr;
    for (uint32_t i = 0; i < z->count; i++) {
        Entry *e = &z->e[i];
        e->off = rd64(t + i * 16);
        e->size = rd32(t + i * 16 + 8);
        e->kind = rd32(t + i * 16 + 12);
        uint64_t raw = (i + 1 == z->count ? z->raw - (uint64_t)i * z->chunk : z->chunk);
        int ok = e->kind == K_ZERO ? e->size == 0
               : e->kind == K_STORED ? e->size == raw
               : e->kind == K_LZ4 && e->size > 0;
        // Blocks are stored in order, back to back: a batch is one contiguous read.
        if (!ok || (e->size && (e->off != at || e->size > z->file_size - e->off))) {
            free(t);
            goto bad;
        }
        if (e->size) at = e->off + e->size;
    }
    free(t);
    return z;
bad:
    plat_close(f);
    free(z->e);
    free(z);
    return NULL;
}

uint64_t ffz_size(const FfzFile *z) { return z->raw; }
const uint8_t *ffz_sha256(const FfzFile *z) { return z->sha; }

void ffz_close(FfzFile *z) {
    if (!z) return;
    plat_close(z->f);
    free(z->e);
    free(z);
}

int64_t ffz_lz4_decode(const uint8_t *src, uint64_t n, uint8_t *dst, uint64_t cap) {
    const uint8_t *ip = src, *iend = src + n;
    uint8_t *op = dst, *oend = dst + cap;
    for (;;) {
        if (ip >= iend) return -1;
        unsigned tok = *ip++;
        uint64_t lit = tok >> 4;
        if (lit == 15) {
            unsigned b;
            do {
                if (ip >= iend) return -1;
                lit += b = *ip++;
            } while (b == 255);
        }
        if (lit > (uint64_t)(iend - ip) || lit > (uint64_t)(oend - op)) return -1;
        memcpy(op, ip, lit);
        op += lit;
        ip += lit;
        if (ip == iend) break;   // the last sequence has literals only
        if (iend - ip < 2) return -1;
        uint64_t offset = (uint64_t)ip[0] | (uint64_t)ip[1] << 8;
        ip += 2;
        if (!offset || offset > (uint64_t)(op - dst)) return -1;
        uint64_t len = tok & 15;
        if (len == 15) {
            unsigned b;
            do {
                if (ip >= iend) return -1;
                len += b = *ip++;
            } while (b == 255);
        }
        len += 4;
        if (len > (uint64_t)(oend - op)) return -1;
        const uint8_t *m = op - offset;
        uint8_t *e = op + len;
        if (offset >= 16 && (uint64_t)(oend - op) >= len + 16) {
            // 16 bytes a step: source and destination of one step never overlap; the overrun past e lies inside dst
            // and is overwritten by what follows.
            do {
                memcpy(op, m, 16);
                op += 16;
                m += 16;
            } while (op < e);
            op = e;
        } else if (offset >= 8 && (uint64_t)(oend - op) >= len + 8) {
            do {
                memcpy(op, m, 8);
                op += 8;
                m += 8;
            } while (op < e);
            op = e;
        } else {
            while (op < e) *op++ = *m++;
        }
    }
    return op - dst;
}

// ---- one ffz_read: the batches, the two buffers and the workers
typedef struct {
    uint8_t *buf;
    uint64_t base;          // file offset of buf[0]
    uint32_t first, end;    // chunks [first, end)
    _Atomic uint32_t left;  // not yet decoded
} Slot;

typedef struct {
    FfzFile *z;
    uint8_t *dst;
    uint64_t off, n;
    int flags;
    Slot slot[2];
    uint32_t next, limit;   // next chunk to take; chunks below limit are published (under m)
    uint32_t pub_first;     // first chunk of the newest published batch, which is in slot[pub_slot] (under m);
    int pub_slot;           // older pending chunks are the batch before it, in the other slot
    int quit;
    _Atomic int failed;
    _Atomic uint64_t decode_ns, zero_bytes;
    PlatMutex m;
    PlatCond go, done;
} Job;

static int decode_chunk(Job *j, uint32_t i, const Slot *s, uint8_t **tmp) {
    FfzFile *z = j->z;
    const Entry *e = &z->e[i];
    uint64_t cs = (uint64_t)i * z->chunk, ce = cs + z->chunk < z->raw ? cs + z->chunk : z->raw;
    uint64_t a = cs > j->off ? cs : j->off, b = ce < j->off + j->n ? ce : j->off + j->n;
    if (a >= b) return 1;
    uint8_t *out = j->dst + (a - j->off);
    if (e->kind == K_ZERO) {
        if (!(j->flags & FFZ_DST_ZEROED)) memset(out, 0, b - a);
        atomic_fetch_add_explicit(&j->zero_bytes, b - a, memory_order_relaxed);
        return 1;
    }
    const uint8_t *src = s->buf + (e->off - s->base);
    if (e->kind == K_STORED) {
        memcpy(out, src + (a - cs), b - a);
        return 1;
    }
    if (a == cs && b == ce) return ffz_lz4_decode(src, e->size, out, ce - cs) == (int64_t)(ce - cs);
    if (!*tmp && !(*tmp = malloc(z->chunk))) return 0;
    if (ffz_lz4_decode(src, e->size, *tmp, ce - cs) != (int64_t)(ce - cs)) return 0;
    memcpy(out, *tmp + (a - cs), b - a);
    return 1;
}

static void finish_chunk(Job *j, uint32_t i, Slot *s, uint8_t **tmp) {
    uint64_t t0 = plat_now_ns();
    if (!decode_chunk(j, i, s, tmp)) atomic_store(&j->failed, 1);
    atomic_fetch_add_explicit(&j->decode_ns, plat_now_ns() - t0, memory_order_relaxed);
    if (atomic_fetch_sub(&s->left, 1) == 1) {
        plat_mutex_lock(&j->m);
        plat_cond_broadcast(&j->done);
        plat_mutex_unlock(&j->m);
    }
}

// The next published chunk and the slot holding its stored bytes (holding m; j->next < j->limit).
static uint32_t take(Job *j, Slot **s) {
    uint32_t i = j->next++;
    *s = &j->slot[i >= j->pub_first ? j->pub_slot : !j->pub_slot];
    return i;
}

static void worker(void *p) {
    Job *j = p;
    uint8_t *tmp = NULL;
    for (;;) {
        plat_mutex_lock(&j->m);
        while (j->next >= j->limit && !j->quit) plat_cond_wait(&j->go, &j->m);
        if (j->next >= j->limit) {
            plat_mutex_unlock(&j->m);
            break;
        }
        Slot *s;
        uint32_t i = take(j, &s);
        plat_mutex_unlock(&j->m);
        finish_chunk(j, i, s, &tmp);
    }
    free(tmp);
}

// The end of the batch starting at chunk c (stored bytes up to BATCH, at least one chunk).
static uint32_t batch_end(const FfzFile *z, uint32_t c, uint32_t last) {
    uint64_t lo = 0, bytes = 0;
    uint32_t i = c;
    for (; i < last; i++) {
        const Entry *e = &z->e[i];
        if (!e->size) continue;
        if (!bytes) lo = e->off;
        if (bytes && e->off + e->size - lo > BATCH) break;
        bytes = e->off + e->size - lo;
    }
    return i > c ? i : c + 1;
}

static int read_batch(Job *j, Slot *s, uint32_t first, uint32_t end, FfzStats *st) {
    FfzFile *z = j->z;
    uint64_t lo = 0, hi = 0;
    for (uint32_t i = first; i < end; i++)
        if (z->e[i].size) {
            if (!hi) lo = z->e[i].off;
            hi = z->e[i].off + z->e[i].size;
        }
    s->first = first, s->end = end, s->base = lo;
    atomic_store(&s->left, end - first);
    if (hi == lo) return 1;
    uint64_t t0 = plat_now_ns();
    int ok = plat_pread(z->f, s->buf, hi - lo, lo) == (int64_t)(hi - lo);
    if (st) st->read_ns += plat_now_ns() - t0, st->file_bytes += hi - lo;
    return ok;
}

static void wait_slot(Job *j, Slot *s, FfzStats *st) {
    uint64_t t0 = plat_now_ns();
    plat_mutex_lock(&j->m);
    while (atomic_load(&s->left)) plat_cond_wait(&j->done, &j->m);
    plat_mutex_unlock(&j->m);
    if (st) st->wait_ns += plat_now_ns() - t0;
}

static int workers_wanted(void) {
    const char *v = plat_getenv("FF_LOAD_THREADS");   // decoder threads (0: the reading thread decodes)
    int n = v && *v ? atoi(v) : (int)plat_cpu_count() - 2;
    return n < 0 ? 0 : n > MAX_WORKERS ? MAX_WORKERS : n;
}

int ffz_read(FfzFile *z, void *dst, uint64_t n, uint64_t off, int flags, FfzStats *st) {
    if (!n) return 1;
    if (off > z->raw || n > z->raw - off) return 0;
    Job *j = calloc(1, sizeof *j);
    if (!j) return 0;
    j->z = z, j->dst = dst, j->off = off, j->n = n, j->flags = flags;
    uint32_t c0 = (uint32_t)(off / z->chunk), c1 = (uint32_t)((off + n - 1) / z->chunk) + 1;
    int nw = c1 - c0 > 2 ? workers_wanted() : 0;
    uint64_t need = BATCH > z->chunk ? BATCH : z->chunk;
    if (c1 - c0 <= 2) {   // a page the fault handler fills (loader.c text_fill): only the stored bytes of its chunks
        uint64_t lo = 0, hi = 0;
        for (uint32_t i = c0; i < c1; i++)
            if (z->e[i].size) {
                if (!hi) lo = z->e[i].off;
                hi = z->e[i].off + z->e[i].size;
            }
        need = hi > lo ? hi - lo : 1;
    }
    for (int k = 0; k < (nw ? 2 : 1); k++) j->slot[k].buf = malloc(need);
    int ok = j->slot[0].buf && (!nw || j->slot[1].buf);
    uint8_t *tmp = NULL;
    if (ok && !nw) {   // decode on this thread, batch by batch
        for (uint32_t c = c0; ok && c < c1;) {
            uint32_t e = batch_end(z, c, c1);
            ok = read_batch(j, &j->slot[0], c, e, st);
            for (uint32_t i = c; ok && i < e; i++) finish_chunk(j, i, &j->slot[0], &tmp);
            ok = ok && !j->failed;
            c = e;
        }
    } else if (ok) {
        plat_mutex_init(&j->m);
        plat_cond_init(&j->go);
        plat_cond_init(&j->done);
        j->next = j->limit = c0;
        PlatThread *t[MAX_WORKERS];
        int started = 0;
        for (; started < nw; started++)
            if (!(t[started] = plat_thread_start(worker, j, "ffz decode", 256u << 10))) break;
        uint32_t k = 0;
        for (uint32_t c = c0; c < c1; k++) {
            Slot *s = &j->slot[k & 1];
            if (k >= 2) wait_slot(j, s, st);   // the batch before the previous one is decoded: its buffer is free
            uint32_t e = batch_end(z, c, c1);
            if (!read_batch(j, s, c, e, st)) {
                ok = 0;
                break;
            }
            plat_mutex_lock(&j->m);
            j->limit = e;
            j->pub_first = c;
            j->pub_slot = (int)(k & 1);
            plat_cond_broadcast(&j->go);
            plat_mutex_unlock(&j->m);
            c = e;
            if (!started) {   // no thread could be started: decode here
                while (j->next < j->limit) {
                    Slot *ts;
                    uint32_t i = take(j, &ts);
                    finish_chunk(j, i, ts, &tmp);
                }
            }
        }
        // All read: this thread decodes too until nothing is left, then everyone stops.
        for (;;) {
            plat_mutex_lock(&j->m);
            if (j->next >= j->limit || !ok) {
                j->quit = 1;
                plat_cond_broadcast(&j->go);
                plat_mutex_unlock(&j->m);
                break;
            }
            Slot *ts;
            uint32_t i = take(j, &ts);
            plat_mutex_unlock(&j->m);
            finish_chunk(j, i, ts, &tmp);
        }
        for (int i = 0; i < started; i++) plat_thread_join(t[i]);
        ok = ok && !j->failed;
        if (st) st->threads = (uint32_t)started + 1;
    }
    if (st) {
        st->decode_ns += j->decode_ns;
        st->zero_bytes += j->zero_bytes;
        if (ok) st->raw_bytes += n;
    }
    free(tmp);
    free(j->slot[0].buf);
    free(j->slot[1].buf);
    free(j);
    return ok;
}
