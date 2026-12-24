#include "elf_loader.h"
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

int32_t ffl_alloc_direct(off_t, off_t, size_t, size_t, int32_t, off_t *) __asm__("sceKernelAllocateDirectMemory");
size_t ffl_direct_size(void) __asm__("sceKernelGetDirectMemorySize");
int32_t ffl_map_direct(void **, size_t, int32_t, int32_t, off_t, size_t) __asm__("sceKernelMapDirectMemory");
int32_t ffl_release_direct(off_t, size_t) __asm__("sceKernelReleaseDirectMemory");
int32_t ffl_munmap(void *, size_t) __asm__("sceKernelMunmap");
int32_t ffl_mprotect(const void *, size_t, int) __asm__("sceKernelMprotect");

// The ELF64 structures used here (no <elf.h> dependency).
typedef struct { unsigned char ident[16]; uint16_t type, machine; uint32_t version; uint64_t entry, phoff, shoff;
                 uint32_t flags; uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx; } Ehdr;
typedef struct { uint32_t type, flags; uint64_t offset, vaddr, paddr, filesz, memsz, align; } Phdr;
typedef struct { int64_t tag; uint64_t val; } Dyn;
typedef struct { uint32_t name; unsigned char info, other; uint16_t shndx; uint64_t value, size; } Sym;
typedef struct { uint64_t offset, info; int64_t addend; } Rela;

enum { PT_LOAD = 1, PT_DYNAMIC = 2, PF_X = 1, ET_DYN = 3, EM_X86_64 = 62 };
enum { DT_NULL = 0, DT_PLTRELSZ = 2, DT_HASH = 4, DT_STRTAB = 5, DT_SYMTAB = 6, DT_RELA = 7, DT_RELASZ = 8,
       DT_JMPREL = 23 };
enum { R_NONE = 0, R_64 = 1, R_GLOB_DAT = 6, R_JUMP_SLOT = 7, R_RELATIVE = 8 };
enum { PROT_R = 1, PROT_RW = 3, PROT_RX = 5 };
#define PAGE 0x4000ull         // PS4 direct-memory page granularity
#define DIRECT_ALIGN 0x200000ull
#define MAP_FIXED_FLAG 0x10    // FreeBSD MAP_FIXED

static int fail(char *error, size_t size, const char *why, int code) {
    if (error && size) {
        size_t n = 0;
        for (; why[n] && n + 1 < size; ++n) error[n] = why[n];
        error[n] = 0;
    }
    return code;
}

static int unload(struct FfModule *m, int code) {
    ffl_munmap(m->base, m->span);
    ffl_release_direct(m->phys, m->span);
    m->base = NULL;
    return code;
}

static int read_fd(void *context, void *dst, size_t size, uint64_t offset) {
    int fd = *(const int *)context;
    unsigned char *p = dst;
    while (size) {
        size_t want = size < (16u << 20) ? size : (16u << 20);  // the console's reads stay bounded
        ssize_t got = pread(fd, p, want, (off_t)offset);
        if (got <= 0) return 0;
        p += got; size -= (size_t)got; offset += (uint64_t)got;
    }
    return 1;
}

static int apply(struct FfModule *m, const Rela *r, size_t count, ff_resolver resolve, void *context,
                 char *error, size_t error_size) {
    const Sym *symbols = m->dynsym;
    for (size_t i = 0; i < count; ++i) {
        uint32_t type = (uint32_t)r[i].info, index = (uint32_t)(r[i].info >> 32);
        uint64_t *where = (uint64_t *)(m->base + r[i].offset);
        if (r[i].offset + 8 > m->span) return fail(error, error_size, "relocation outside image", -20);
        if (type == R_NONE) continue;
        if (type == R_RELATIVE) { *where = (uint64_t)m->base + (uint64_t)r[i].addend; continue; }
        if (type != R_64 && type != R_GLOB_DAT && type != R_JUMP_SLOT)
            return fail(error, error_size, "unsupported relocation type", -21);
        if (!symbols || index >= m->symbols) return fail(error, error_size, "relocation symbol index", -22);
        const Sym *s = &symbols[index];
        uint64_t value;
        if (s->shndx) {
            value = (uint64_t)m->base + s->value;
        } else {
            const char *name = m->dynstr + s->name;
            void *found = resolve ? resolve(name, context) : NULL;
            if (!found && (s->info >> 4) != 2 /* STB_WEAK */)
                return fail(error, error_size, name, -23);  // the error names the missing import
            value = (uint64_t)found;
            m->imports++;
        }
        *where = type == R_64 ? value + (uint64_t)r[i].addend : value;
    }
    m->relocations += count;
    return 0;
}

int ff_load_module(const char *path, ff_resolver resolve, void *context,
                   struct FfModule *m, char *error, size_t error_size) {
    return ff_load_module_at(path, 0, resolve, context, m, error, error_size);
}

int ff_load_module_at(const char *path, uintptr_t at, ff_resolver resolve, void *context,
                      struct FfModule *m, char *error, size_t error_size) {
    memset(m, 0, sizeof(*m));
    int fd = open(path, O_RDONLY);
    if (fd < 0) return fail(error, error_size, "open", -1);
    int rc = ff_load_module_from(read_fd, &fd, at, resolve, context, m, error, error_size);
    close(fd);
    return rc;
}

int ff_load_module_from(ff_reader read_at, void *rctx, uintptr_t at, ff_resolver resolve, void *context,
                        struct FfModule *m, char *error, size_t error_size) {
    memset(m, 0, sizeof(*m));
    if (at & (DIRECT_ALIGN - 1)) return fail(error, error_size, "load address not 2 MiB aligned", -10);
    Ehdr eh;
    if (!read_at(rctx, &eh, sizeof(eh), 0) || memcmp(eh.ident, "\177ELF", 4) || eh.ident[4] != 2 ||
        eh.type != ET_DYN || eh.machine != EM_X86_64 || eh.phentsize != sizeof(Phdr) || eh.phnum > 32)
        return fail(error, error_size, "not an x86-64 shared object", -2);
    Phdr ph[32];
    if (!read_at(rctx, ph, eh.phnum * sizeof(Phdr), eh.phoff)) return fail(error, error_size, "headers", -3);
    uint64_t end = 0, file_end = 0;
    int same_layout = 1;   // every PT_LOAD at file offset == address, in order: one read for all of them
    for (unsigned i = 0; i < eh.phnum; ++i) {
        if (ph[i].type != PT_LOAD) continue;
        if (ph[i].vaddr + ph[i].memsz > end) end = ph[i].vaddr + ph[i].memsz;
        if (ph[i].offset != ph[i].vaddr || ph[i].vaddr < file_end || ph[i].filesz > ph[i].memsz) same_layout = 0;
        file_end = ph[i].vaddr + ph[i].memsz;
    }
    m->span = (end + DIRECT_ALIGN - 1) & ~(DIRECT_ALIGN - 1);
    if (!m->span) return fail(error, error_size, "no loadable segments", -4);
    if (ffl_alloc_direct(0, ffl_direct_size(), m->span, DIRECT_ALIGN, 0, &m->phys) != 0)
        return fail(error, error_size, "direct memory allocation", -5);
    void *base = (void *)at;
    if (ffl_map_direct(&base, m->span, PROT_RW, at ? MAP_FIXED_FLAG : 0, m->phys, DIRECT_ALIGN) != 0 ||
        (at && base != (void *)at)) {
        if (at && base && base != (void *)at) ffl_munmap(base, m->span);
        ffl_release_direct(m->phys, m->span);
        return fail(error, error_size, at ? "direct memory mapping at the load address" : "direct memory mapping", -6);
    }
    m->base = base;
    // Segments, with their zero-filled tails. Gaps between segments are never read (with one read for all
    // segments they get the file's padding there, which nothing uses).
    const Dyn *dynamic = NULL;
    uint64_t file_bytes = 0;
    for (unsigned i = 0; i < eh.phnum; ++i)
        if (ph[i].type == PT_LOAD && ph[i].filesz && ph[i].offset + ph[i].filesz > file_bytes)
            file_bytes = ph[i].offset + ph[i].filesz;
    if (same_layout && !read_at(rctx, m->base, file_bytes, 0))
        return unload(m, fail(error, error_size, "segment read", -7));
    for (unsigned i = 0; i < eh.phnum; ++i) {
        if (ph[i].type == PT_DYNAMIC) dynamic = (const Dyn *)(m->base + ph[i].vaddr);
        if (ph[i].type != PT_LOAD) continue;
        if (ph[i].filesz > ph[i].memsz || ph[i].vaddr + ph[i].memsz > m->span ||
            (!same_layout && !read_at(rctx, m->base + ph[i].vaddr, ph[i].filesz, ph[i].offset)))
            return unload(m, fail(error, error_size, "segment read", -7));
        memset(m->base + ph[i].vaddr + ph[i].filesz, 0, ph[i].memsz - ph[i].filesz);
    }
    if (!dynamic) return unload(m, fail(error, error_size, "no dynamic section", -9));
    const Rela *rela = NULL, *jmprel = NULL;
    size_t rela_size = 0, jmprel_size = 0;
    for (const Dyn *d = dynamic; d->tag != DT_NULL; ++d) {
        switch (d->tag) {
        case DT_SYMTAB: m->dynsym = m->base + d->val; break;
        case DT_STRTAB: m->dynstr = (const char *)(m->base + d->val); break;
        case DT_HASH: m->hash = (const uint32_t *)(m->base + d->val); break;
        case DT_RELA: rela = (const Rela *)(m->base + d->val); break;
        case DT_RELASZ: rela_size = d->val; break;
        case DT_JMPREL: jmprel = (const Rela *)(m->base + d->val); break;
        case DT_PLTRELSZ: jmprel_size = d->val; break;
        }
    }
    if (m->hash) m->symbols = m->hash[1];  // nchain = number of symbols
    int rc = 0;
    if (rela) rc = apply(m, rela, rela_size / sizeof(Rela), resolve, context, error, error_size);
    if (!rc && jmprel) rc = apply(m, jmprel, jmprel_size / sizeof(Rela), resolve, context, error, error_size);
    if (rc) return unload(m, rc);
    // Write then execute: code pages become read/execute only now. The link uses
    // -z separate-code with 16 KiB pages, so no page holds both code and data.
    for (unsigned i = 0; i < eh.phnum; ++i) {
        if (ph[i].type != PT_LOAD || !(ph[i].flags & PF_X)) continue;
        uint64_t lo = ph[i].vaddr & ~(PAGE - 1), hi = (ph[i].vaddr + ph[i].memsz + PAGE - 1) & ~(PAGE - 1);
        int32_t prc = ffl_mprotect(m->base + lo, hi - lo, PROT_RX);
        if (prc != 0) return unload(m, fail(error, error_size, "mprotect to read/execute", -8));
        m->exec_bytes += hi - lo;
    }
    return 0;
}

static uint32_t sysv_hash(const char *name) {
    uint32_t h = 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
        h = (h << 4) + *p;
        uint32_t g = h & 0xf0000000u;
        if (g) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

void *ff_module_symbol(const struct FfModule *m, const char *name) {
    if (!m->base || !m->hash || !m->dynsym) return NULL;
    const Sym *symbols = m->dynsym;
    uint32_t buckets = m->hash[0];
    const uint32_t *bucket = m->hash + 2, *chain = bucket + buckets;
    for (uint32_t i = bucket[sysv_hash(name) % buckets]; i; i = chain[i]) {
        const Sym *s = &symbols[i];
        if (s->shndx && !strcmp(m->dynstr + s->name, name)) return m->base + s->value;
    }
    return NULL;
}
