// Linux stand-ins for the PS4 direct-memory calls port/live/elf_loader.c makes, for check_full_linux.sh (the PS4
// runtime's game_full.so path, run on Linux). As port/live/host_direct_shim.c, plus MAP_FIXED (ff_load_module_at): a
// fixed load address is mapped with MAP_FIXED_NOREPLACE, so a clash fails instead of replacing what is there.
#define _GNU_SOURCE
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/types.h>

int32_t sceKernelAllocateDirectMemory(off_t lo, off_t hi, size_t size, size_t align, int32_t type, off_t *phys) {
    (void)lo, (void)hi, (void)align, (void)type;
    static off_t next = 0x10000000;
    *phys = next;
    next += (off_t)size;
    return 0;
}
size_t sceKernelGetDirectMemorySize(void) { return 4608ull << 20; }
int32_t sceKernelMapDirectMemory(void **addr, size_t size, int32_t prot, int32_t flags, off_t phys, size_t align) {
    (void)phys, (void)align;
    if (prot & 4) return (int32_t)0x80020016;   // the PS4 refuses RWX direct memory
    int fixed = (flags & 0x10) && *addr;
    void *p = mmap(fixed ? *addr : NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | (fixed ? MAP_FIXED_NOREPLACE : 0), -1, 0);
    if (p == MAP_FAILED) return -1;
    *addr = p;
    return 0;
}
int32_t sceKernelReleaseDirectMemory(off_t phys, size_t size) { (void)phys, (void)size; return 0; }
int32_t sceKernelMunmap(void *p, size_t size) { return munmap(p, size); }
int32_t sceKernelMprotect(const void *p, size_t size, int prot) {
    if (((uintptr_t)p | size) & 0x3fff) return (int32_t)0x80020016;   // 16 KiB pages, as on the console
    return mprotect((void *)p, size, (prot & 1 ? PROT_READ : 0) | (prot & 2 ? PROT_WRITE : 0) | (prot & 4 ? PROT_EXEC : 0));
}
