// Native x86-64 versions of guest routines (the kinds of hle_kinds.h), linked into game_full.so with hidden visibility
// so lifted code calls them directly (port/live/full/full_prelude.h FN_ENTER, tools/hle/hle_scan.py). Tuned for the
// PS4's Jaguar: 128-bit SSE2 only (its 256-bit AVX ops are split in two), unaligned 16-byte loads, no rep movs/stos
// (no fast-string microcode on family 16h), short straight paths for the small sizes that dominate the game's calls.
//
// Exactness (hle_kinds.h): every routine writes exactly the guest routine's bytes and returns its exact x0. Reads stay
// inside what the guest routine reads or inside the same aligned 16 bytes, so they never cross into a page the guest
// does not touch. tools/hle/check_hle.sh compares each kind with the game's own lifted routine.
//
// Built with -ffreestanding -fno-builtin: clang must not turn these loops back into calls of memcpy or memset, which
// the library does not import.
#include <emmintrin.h>
#include <stddef.h>
#include <stdint.h>

#include "cpu.h"
#include "hle_abi.h"
#include "hle_kinds.h"

#define HLE_FN __attribute__((visibility("hidden")))
#define EXPORT __attribute__((visibility("default")))
#define INLINE static inline __attribute__((always_inline))

typedef __m128i v16;
typedef uint64_t __attribute__((aligned(1), may_alias)) u64u_;
typedef uint32_t __attribute__((aligned(1), may_alias)) u32u_;

INLINE v16 ld(const uint8_t *p) { return _mm_loadu_si128((const v16 *)p); }
INLINE v16 lda(uintptr_t p) { return _mm_load_si128((const v16 *)p); }
INLINE void st(uint8_t *p, v16 v) { _mm_storeu_si128((v16 *)p, v); }
INLINE void sta(uint8_t *p, v16 v) { _mm_store_si128((v16 *)p, v); }
INLINE uint64_t ld64(const uint8_t *p) { return *(const u64u_ *)p; }
INLINE void st64(uint8_t *p, uint64_t v) { *(u64u_ *)p = v; }
INLINE uint32_t ld32(const uint8_t *p) { return *(const u32u_ *)p; }
INLINE void st32(uint8_t *p, uint32_t v) { *(u32u_ *)p = v; }
INLINE unsigned eqmask(v16 a, v16 b) { return (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(a, b)); }
INLINE uint64_t diff32(const uint8_t *a, const uint8_t *b, size_t i) {   // (uint32_t)(a[i] - b[i]) in x0
    return (uint64_t)(uint32_t)((int32_t)a[i] - (int32_t)b[i]);
}
#define PAGE_SAFE16(p) (((uintptr_t)(p) & 4095) <= 4096 - 16)

// ---- memmove
// n <= 64: every source byte is loaded before the first store, so any overlap is handled.
INLINE void copy_upto64(uint8_t *d, const uint8_t *s, size_t n) {
    if (n >= 16) {
        if (n <= 32) {
            v16 a = ld(s), z = ld(s + n - 16);
            st(d, a), st(d + n - 16, z);
            return;
        }
        v16 a = ld(s), b = ld(s + 16), y = ld(s + n - 32), z = ld(s + n - 16);
        st(d, a), st(d + 16, b), st(d + n - 32, y), st(d + n - 16, z);
        return;
    }
    if (n >= 8) {
        uint64_t a = ld64(s), z = ld64(s + n - 8);
        st64(d, a), st64(d + n - 8, z);
        return;
    }
    if (n >= 4) {
        uint32_t a = ld32(s), z = ld32(s + n - 4);
        st32(d, a), st32(d + n - 4, z);
        return;
    }
    if (n) {
        uint8_t a = s[0], m = s[n >> 1], z = s[n - 1];
        d[0] = a, d[n >> 1] = m, d[n - 1] = z;
    }
}

__attribute__((noinline)) static void copy_large(uint8_t *d, const uint8_t *s, size_t n) {
    uintptr_t dd = (uintptr_t)d, ss = (uintptr_t)s;
    if (dd - ss >= n && ss - dd >= n) {
        // No overlap: the first 16 and the last 64 bytes unaligned, the rest with 16-byte aligned stores.
        v16 h = ld(s), t0 = ld(s + n - 64), t1 = ld(s + n - 48), t2 = ld(s + n - 32), t3 = ld(s + n - 16);
        st(d, h);
        size_t k = 16 - (dd & 15);
        uint8_t *p = d + k, *end = d + n - 64;
        const uint8_t *q = s + k;
        while (p < end) {
            v16 a = ld(q), b = ld(q + 16), e = ld(q + 32), f = ld(q + 48);
            sta(p, a), sta(p + 16, b), sta(p + 32, e), sta(p + 48, f);
            p += 64, q += 64;
        }
        st(end, t0), st(end + 16, t1), st(end + 32, t2), st(end + 48, t3);
        return;
    }
    if (dd == ss) return;
    if (dd < ss) {
        // Overlap, destination below: 64-byte blocks upwards, each loaded whole before it is stored. A block's stores
        // end at or below the next block's source, so no load sees a byte this copy wrote.
        while (n > 64) {
            v16 a = ld(s), b = ld(s + 16), e = ld(s + 32), f = ld(s + 48);
            st(d, a), st(d + 16, b), st(d + 32, e), st(d + 48, f);
            d += 64, s += 64, n -= 64;
        }
        copy_upto64(d, s, n);
        return;
    }
    // Overlap, destination above: the same downwards.
    while (n > 64) {
        n -= 64;
        v16 a = ld(s + n), b = ld(s + n + 16), e = ld(s + n + 32), f = ld(s + n + 48);
        st(d + n, a), st(d + n + 16, b), st(d + n + 32, e), st(d + n + 48, f);
    }
    copy_upto64(d, s, n);
}

INLINE void hle_memmove(uint8_t *d, const uint8_t *s, size_t n) {
    if (__builtin_expect(n <= 64, 1)) copy_upto64(d, s, n);
    else copy_large(d, s, n);
}

// ---- memset
__attribute__((noinline)) static void set_large(uint8_t *d, v16 v, size_t n) {
    st(d, v);
    uint8_t *p = (uint8_t *)(((uintptr_t)d + 16) & ~(uintptr_t)15), *end = d + n - 64;
    while (p < end) {
        sta(p, v), sta(p + 16, v), sta(p + 32, v), sta(p + 48, v);
        p += 64;
    }
    st(end, v), st(end + 16, v), st(end + 32, v), st(end + 48, v);
}

INLINE void hle_memset(uint8_t *d, uint8_t c, size_t n) {
    if (n < 16) {
        uint64_t w = 0x0101010101010101ull * c;
        if (n >= 8) st64(d, w), st64(d + n - 8, w);
        else if (n >= 4) st32(d, (uint32_t)w), st32(d + n - 4, (uint32_t)w);
        else if (n) d[0] = c, d[n >> 1] = c, d[n - 1] = c;
        return;
    }
    v16 v = _mm_set1_epi8((char)c);
    if (n <= 32) st(d, v), st(d + n - 16, v);
    else if (n <= 64) st(d, v), st(d + 16, v), st(d + n - 32, v), st(d + n - 16, v);
    else set_large(d, v, n);
}

// ---- memcmp
INLINE uint64_t hle_memcmp(const uint8_t *a, const uint8_t *b, size_t n) {
    size_t i = 0;
    if (n >= 16) {
        for (; n - i >= 16; i += 16) {
            unsigned m = eqmask(ld(a + i), ld(b + i)) ^ 0xFFFFu;
            if (m) return diff32(a, b, i + (unsigned)__builtin_ctz(m));
        }
        if (i == n) return 0;
        i = n - 16;   // the last 16 bytes; the ones before i are equal
        unsigned m = eqmask(ld(a + i), ld(b + i)) ^ 0xFFFFu;
        return m ? diff32(a, b, i + (unsigned)__builtin_ctz(m)) : 0;
    }
    if (n >= 8) {
        uint64_t x = ld64(a) ^ ld64(b);
        if (x) return diff32(a, b, (size_t)__builtin_ctzll(x) >> 3);
        x = ld64(a + n - 8) ^ ld64(b + n - 8);
        return x ? diff32(a, b, n - 8 + ((size_t)__builtin_ctzll(x) >> 3)) : 0;
    }
    if (n >= 4) {
        uint32_t x = ld32(a) ^ ld32(b);
        if (x) return diff32(a, b, (size_t)__builtin_ctz(x) >> 3);
        x = ld32(a + n - 4) ^ ld32(b + n - 4);
        return x ? diff32(a, b, n - 4 + ((size_t)__builtin_ctz(x) >> 3)) : 0;
    }
    for (; i < n; i++)
        if (a[i] != b[i]) return diff32(a, b, i);
    return 0;
}

// ---- strings: aligned 16-byte loads (never across a page; the guest reads aligned words of the same blocks)
INLINE uint64_t hle_strlen(const uint8_t *s) {
    uintptr_t p = (uintptr_t)s, a = p & ~(uintptr_t)15;
    v16 z = _mm_setzero_si128();
    unsigned m = eqmask(lda(a), z) >> (p & 15);
    if (m) return (uint64_t)__builtin_ctz(m);
    for (;;) {
        a += 16;
        m = eqmask(lda(a), z);
        if (m) return a + (unsigned)__builtin_ctz(m) - p;
    }
}

INLINE uint64_t hle_strchrnul(const uint8_t *s, uint8_t c) {
    uintptr_t p = (uintptr_t)s, a = p & ~(uintptr_t)15;
    v16 z = _mm_setzero_si128(), vc = _mm_set1_epi8((char)c);
    v16 x = lda(a);
    unsigned m = (eqmask(x, z) | eqmask(x, vc)) >> (p & 15);
    if (m) return p + (unsigned)__builtin_ctz(m);
    for (;;) {
        a += 16;
        x = lda(a);
        m = eqmask(x, z) | eqmask(x, vc);
        if (m) return a + (unsigned)__builtin_ctz(m);
    }
}

INLINE uint64_t hle_memchr(const uint8_t *s, uint8_t c, size_t n) {
    if (!n) return 0;
    uintptr_t p = (uintptr_t)s, a = p & ~(uintptr_t)15;
    v16 vc = _mm_set1_epi8((char)c);
    unsigned off = (unsigned)(p & 15), avail = 16 - off;
    unsigned m = eqmask(lda(a), vc) >> off;
    if (n <= avail) {
        m &= (1u << n) - 1;
        return m ? p + (unsigned)__builtin_ctz(m) : 0;
    }
    if (m) return p + (unsigned)__builtin_ctz(m);
    n -= avail;
    for (a += 16; n >= 16; a += 16, n -= 16) {
        m = eqmask(lda(a), vc);
        if (m) return a + (unsigned)__builtin_ctz(m);
    }
    if (n) {
        m = eqmask(lda(a), vc) & ((1u << n) - 1);
        if (m) return a + (unsigned)__builtin_ctz(m);
    }
    return 0;
}

INLINE uint64_t hle_strcmp(const uint8_t *a, const uint8_t *b) {
    v16 z = _mm_setzero_si128();
    for (;;) {
        if (PAGE_SAFE16(a) && PAGE_SAFE16(b)) {
            v16 x = ld(a), y = ld(b);
            unsigned m = (eqmask(x, y) ^ 0xFFFFu) | eqmask(x, z);
            if (m) return diff32(a, b, (unsigned)__builtin_ctz(m));
            a += 16, b += 16;
        } else {
            uint8_t ca = *a, cb = *b;
            if (ca != cb || !ca) return (uint64_t)(uint32_t)((int32_t)ca - (int32_t)cb);
            a++, b++;
        }
    }
}

INLINE uint64_t hle_strncmp(const uint8_t *a, const uint8_t *b, size_t n) {
    v16 z = _mm_setzero_si128();
    while (n) {
        if (PAGE_SAFE16(a) && PAGE_SAFE16(b)) {
            // 16 bytes, of which the first min(n, 16) count (the rest lie on the same pages, so reading them is safe)
            v16 x = ld(a), y = ld(b);
            unsigned m = (eqmask(x, y) ^ 0xFFFFu) | eqmask(x, z);
            if (n < 16) m &= (1u << n) - 1;
            if (m) return diff32(a, b, (unsigned)__builtin_ctz(m));
            if (n <= 16) return 0;
            a += 16, b += 16, n -= 16;
        } else {
            uint8_t ca = *a, cb = *b;
            if (ca != cb || !ca) return (uint64_t)(uint32_t)((int32_t)ca - (int32_t)cb);
            a++, b++, n--;
        }
    }
    return 0;
}

INLINE uint64_t hle_wcslen(const uint8_t *s) {
    uintptr_t p = (uintptr_t)s;
    if (p & 3) {   // not 4-byte aligned: unit by unit, as the guest's 32-bit loads go
        uint64_t k = 0;
        while (ld32(s + 4 * k)) k++;
        return k;
    }
    uintptr_t a = p & ~(uintptr_t)15;
    v16 z = _mm_setzero_si128();
    unsigned m = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi32(lda(a), z)) >> (p & 15);
    if (m) return (uint64_t)__builtin_ctz(m) >> 2;
    for (;;) {
        a += 16;
        m = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi32(lda(a), z));
        if (m) return (a + (unsigned)__builtin_ctz(m) - p) >> 2;
    }
}

// ---- entries: the guest's registers in, x0 out (hle_kinds.h)
#define U8(r) ((uint8_t *)(uintptr_t)c->x[r])
HLE_FN void ff_hle_memmove(Cpu *c) { hle_memmove(U8(0), U8(1), c->x[2]); }
HLE_FN void ff_hle_memset(Cpu *c) { hle_memset(U8(0), (uint8_t)c->x[1], c->x[2]); }
HLE_FN void ff_hle_memcmp(Cpu *c) { c->x[0] = hle_memcmp(U8(0), U8(1), c->x[2]); }
HLE_FN void ff_hle_strlen(Cpu *c) { c->x[0] = hle_strlen(U8(0)); }
HLE_FN void ff_hle_strcmp(Cpu *c) { c->x[0] = hle_strcmp(U8(0), U8(1)); }
HLE_FN void ff_hle_strncmp(Cpu *c) { c->x[0] = hle_strncmp(U8(0), U8(1), c->x[2]); }
HLE_FN void ff_hle_memchr(Cpu *c) { c->x[0] = hle_memchr(U8(0), (uint8_t)c->x[1], c->x[2]); }
HLE_FN void ff_hle_strchrnul(Cpu *c) { c->x[0] = hle_strchrnul(U8(0), (uint8_t)c->x[1]); }
HLE_FN void ff_hle_strchr(Cpu *c) {
    uint8_t ch = (uint8_t)c->x[1];
    uint64_t r = hle_strchrnul(U8(0), ch);
    c->x[0] = *(const uint8_t *)(uintptr_t)r == ch ? r : 0;
}
HLE_FN void ff_hle_wcslen(Cpu *c) { c->x[0] = hle_wcslen(U8(0)); }

// ---- the runtime's view (hle_abi.h): the generated table (tools/hle/hle_scan.py: <out>/table.c)
extern HLE_FN const FfHleSite ff_hle_sites[];
extern HLE_FN const uint32_t ff_hle_site_count;
extern HLE_FN volatile uint8_t ff_hle_site_on[];

EXPORT const FfHleSite *ff_full_hle_sites(uint32_t *count, volatile uint8_t **on, uint32_t *abi) {
    *count = ff_hle_site_count;
    *on = ff_hle_site_on;
    *abi = FF_HLE_ABI;
    return ff_hle_site_count ? ff_hle_sites : 0;
}

EXPORT const char *ff_full_hle_kind_name(uint32_t kind) {
    static const char *const names[] = {
#define X(k) #k,
        FF_HLE_KINDS(X)
#undef X
    };
    return kind < sizeof names / sizeof *names ? names[kind] : "?";
}

// The dispatch view the prelude's per-site lookup reads (hle_abi.h FfDispatchView). Zero until the runtime sets it.
HLE_FN FfDispatchView ff_disp;

EXPORT uint32_t ff_full_set_dispatch(const FfDispatchView *view) {
    if (!view || !view->slots) {
        __atomic_store_n(&ff_disp.slots, 0, __ATOMIC_RELEASE);
        return FF_HLE_ABI;
    }
    __atomic_store_n(&ff_disp.slots, 0, __ATOMIC_RELEASE);   // readers miss while the other fields change
    ff_disp.slot = view->slot, ff_disp.anchor = view->anchor, ff_disp.lo = view->lo;
    __atomic_store_n(&ff_disp.slots, view->slots, __ATOMIC_RELEASE);
    return FF_HLE_ABI;
}
