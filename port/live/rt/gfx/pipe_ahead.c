// See pipe_ahead.h. The file (little endian, tools/nx2jaguar_ahead.py):
//   "FFAHEAD1", u32 version 1, groups G, shaders S, links L, states T, records R, state size, 0
//   G x {u64 offset in FFRS-Switch.ucas, u32 bytes, u32 first link}, by offset   (a shader group: one compressed chunk)
//   L x u32 shader                                                               (the shaders of the groups)
//   S x {u8 pack key[32], u8 code hash[32]}, by code hash
//   R x {u32 vertex (or compute) shader, u32 fragment shader or ~0, u32 state or ~0 (compute), u32 class}
//   T x state
// A record is announced once the game has read a group with each of its shaders. The newest announcement goes first
// within a class: what a battle has just loaded comes before what is left from the boot.
#include <stdlib.h>
#include <string.h>

#include "gfx.h"
#include "gfx_platform.h"
#include "host.h"
#include "pipe_ahead.h"

#define NONE 0xffffffffu
#define CLASSES 4u
typedef struct { uint64_t off; uint32_t len, link; } Group;
typedef struct { uint8_t key[32], code[32]; } Shader;
typedef struct { uint32_t vs, fs, state, cls; } Rec;
enum { R_IDLE, R_WAITS, R_TAKEN };

static PlatMutex m = PLAT_MUTEX_INIT;
static int ready;                         // 0 not tried, 1 there, -1 none (set last)
static uint8_t *file;
static uint32_t ng, ns, nl, nt, nr, state_bytes;
static const Group *groups;
static const uint32_t *links;
static const Shader *shaders;
static const Rec *recs;
static const uint8_t *states;
static uint8_t *group_read, *shader_there, *rec_state;
static uint32_t *uses_at, *uses;          // the records of shader i: uses[uses_at[i] .. uses_at[i + 1])
static uint32_t *stack[CLASSES], depth[CLASSES], room[CLASSES];
static uint32_t n_read, n_announced, n_taken, n_waiting;

static int table_ok(uint64_t size) {
    uint32_t h[8];
    if (size < 40 || memcmp(file, "FFAHEAD1", 8)) return 0;
    memcpy(h, file + 8, sizeof h);
    ng = h[1], ns = h[2], nl = h[3], nt = h[4], nr = h[5], state_bytes = h[6];
    if (h[0] != 1 || !state_bytes || state_bytes % 8 || state_bytes > 65536 || ng > 1u << 20 || ns > 1u << 20 || nl > 1u << 24 || nt > 1u << 16 || nr > 1u << 20)
        return 0;
    uint64_t at = 40;
    groups = (const Group *)(file + at), at += (uint64_t)ng * sizeof(Group);
    links = (const uint32_t *)(file + at), at += (uint64_t)nl * 4;
    at = (at + 7) & ~7ull;
    shaders = (const Shader *)(file + at), at += (uint64_t)ns * sizeof(Shader);
    recs = (const Rec *)(file + at), at += (uint64_t)nr * sizeof(Rec);
    states = file + at, at += (uint64_t)nt * state_bytes;
    if (at != size) return 0;
    for (uint32_t i = 0; i < ng; i++)
        if (groups[i].link > nl || (i && (groups[i].off < groups[i - 1].off || groups[i].link < groups[i - 1].link))) return 0;
    for (uint32_t i = 0; i < nl; i++) if (links[i] >= ns) return 0;
    for (uint32_t i = 0; i < nr; i++)
        if (recs[i].vs >= ns || (recs[i].fs != NONE && recs[i].fs >= ns) || (recs[i].state != NONE && recs[i].state >= nt)) return 0;
    return 1;
}

static void table_load(void) {
    const char *path = plat_getenv("FF_PIPELINE_AHEAD");
#ifdef FF_PS4
    if (!path) path = "/app0/pipelines.nxa";
#endif
    PlatFile *f = path && *path && strcmp(path, "0") ? plat_open(path, 0) : NULL;
    int64_t size = f ? plat_file_size(f) : 0;
    int ok = 0;
    if (f && size > 0 && size < 64 << 20 && (file = malloc((size_t)size))) {
        ok = plat_pread(f, file, (uint64_t)size, 0) == size && table_ok((uint64_t)size);
        if (!ok) rt_log("ahead: %s is not a table this version reads: not used", path);
    }
    if (f) plat_close(f);
    if (ok) {
        group_read = calloc(ng + 1, 1), shader_there = calloc(ns + 1, 1), rec_state = calloc(nr + 1, 1);
        uses_at = calloc((size_t)ns + 2, 4), uses = malloc(((size_t)nr * 2 + 1) * 4);
        ok = group_read && shader_there && rec_state && uses_at && uses;
    }
    if (!ok) {
        free(file);
        file = NULL;
        ng = ns = nr = 0;
        __atomic_store_n(&ready, -1, __ATOMIC_RELEASE);
        return;
    }
    // counts at i + 2, summed to starts at i + 1, which become the ends while filling
    for (uint32_t i = 0; i < nr; i++) {
        uses_at[recs[i].vs + 2]++;
        if (recs[i].fs != NONE && recs[i].fs != recs[i].vs) uses_at[recs[i].fs + 2]++;
    }
    for (uint32_t i = 2; i < ns + 2; i++) uses_at[i] += uses_at[i - 1];
    for (uint32_t i = 0; i < nr; i++) {
        uses[uses_at[recs[i].vs + 1]++] = i;
        if (recs[i].fs != NONE && recs[i].fs != recs[i].vs) uses[uses_at[recs[i].fs + 1]++] = i;
    }
    rt_log("ahead: %s: %u pipelines of %u shaders, by the %u shader groups of the game's container", path, nr, ns, ng);
    __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
}

static int there(void) {   // the first caller reads it (the game's first read of the container, before there is a device)
    int r = __atomic_load_n(&ready, __ATOMIC_ACQUIRE);
    if (r) return r > 0;
    plat_mutex_lock(&m);
    if (!ready) table_load();
    r = ready;
    plat_mutex_unlock(&m);
    return r > 0;
}
int ahead_init(uint32_t state_size) {
    if (!there()) return 0;
    if (state_bytes == state_size) return 1;
    rt_log("ahead: the table's pipeline states have %u bytes, this version's %u: not used", state_bytes, state_size);
    __atomic_store_n(&ready, -1, __ATOMIC_RELEASE);
    return 0;
}

// ---- under m
static void push(uint32_t r, uint32_t cls) {
    if (depth[cls] == room[cls]) {
        uint32_t cap = room[cls] ? room[cls] * 2 : 256;
        uint32_t *v = realloc(stack[cls], cap * sizeof *v);
        if (!v) return;
        stack[cls] = v, room[cls] = cap;
    }
    stack[cls][depth[cls]++] = r;
}
static void shader_mark(uint32_t s, int made) {   // made: the game has created a program of it, it draws any moment
    if (shader_there[s] && !made) return;
    shader_there[s] = 1;
    for (uint32_t i = uses_at[s]; i < uses_at[s + 1]; i++) {
        const Rec *r = &recs[uses[i]];
        uint32_t other = r->vs == s ? r->fs : r->vs;
        if (rec_state[uses[i]] == R_TAKEN || (other != NONE && !shader_there[other])) continue;
        if (rec_state[uses[i]] == R_IDLE) rec_state[uses[i]] = R_WAITS, n_announced++, n_waiting++;
        else if (!made) continue;
        push(uses[i], made ? 0 : r->cls < CLASSES ? r->cls : CLASSES - 1);   // (pushed twice: taken once)
    }
}

void ahead_rom_read(uint64_t off, uint64_t n) {
    if (!n || !there()) return;
    uint32_t lo = 0, hi = ng;   // the first group that ends after off
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (groups[mid].off + groups[mid].len <= off) lo = mid + 1;
        else hi = mid;
    }
    for (uint32_t g = lo; g < ng && groups[g].off < off + n; g++) {
        if (__atomic_load_n(&group_read[g], __ATOMIC_RELAXED)) continue;
        plat_mutex_lock(&m);
        if (!group_read[g]) {
            group_read[g] = 1;
            n_read++;
            uint32_t end = g + 1 < ng ? groups[g + 1].link : nl;
            for (uint32_t i = groups[g].link; i < end; i++) shader_mark(links[i], 0);
        }
        plat_mutex_unlock(&m);
    }
}

int ahead_program(const uint8_t code[32], uint8_t key[32]) {
    if (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) <= 0) return 0;
    uint32_t lo = 0, hi = ns;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (memcmp(shaders[mid].code, code, 32) < 0) lo = mid + 1;
        else hi = mid;
    }
    if (lo == ns || memcmp(shaders[lo].code, code, 32)) return 0;
    memcpy(key, shaders[lo].key, 32);
    plat_mutex_lock(&m);
    for (; lo < ns && !memcmp(shaders[lo].code, code, 32); lo++) shader_mark(lo, 1);   // (one code, other answers)
    plat_mutex_unlock(&m);
    return 1;
}

int ahead_next(AheadPipe *p, int made_only) {
    if (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) <= 0 || !__atomic_load_n(&n_waiting, __ATOMIC_RELAXED)) return 0;
    int got = 0;
    plat_mutex_lock(&m);
    for (uint32_t c = 0; c < (made_only ? 1u : CLASSES) && !got; c++)
        while (depth[c] && !got) {
            uint32_t i = stack[c][--depth[c]];
            if (rec_state[i] != R_WAITS) continue;
            rec_state[i] = R_TAKEN;
            n_waiting--;
            n_taken++;
            const Rec *r = &recs[i];
            *p = (AheadPipe){shaders[r->vs].key, r->fs == NONE ? NULL : shaders[r->fs].key,
                             r->state == NONE ? NULL : states + (uint64_t)r->state * state_bytes, i};
            got = 1;
        }
    plat_mutex_unlock(&m);
    return got;
}

void ahead_stats(uint32_t v[6]) {
    v[0] = ng, v[1] = n_read, v[2] = nr, v[3] = n_announced, v[4] = n_taken, v[5] = n_waiting;
}
