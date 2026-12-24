// Loads lifted game code (an x86-64 ELF shared object) into PS4 direct memory.
//
// Measured on the console: direct memory runs code only when
// it is mapped read/write, written, and then made read/execute with sceKernelMprotect.
// RWX mappings and simultaneous RW + RX views of the same memory are refused. The loader
// therefore copies every segment, applies all relocations, and only then makes the
// executable segments read/execute. Nothing writes to them afterwards.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

// Returns the address of an import (a function or object in the eboot), or NULL.
typedef void *(*ff_resolver)(const char *name, void *context);

struct FfModule {
    unsigned char *base;   // load address; p_vaddr 0 maps here
    size_t span;           // bytes of direct memory reserved for the image
    off_t phys;            // direct memory offset
    const void *dynsym;    // Elf64_Sym table
    const char *dynstr;
    uint32_t symbols;      // number of dynsym entries (DT_HASH nchain)
    const uint32_t *hash;  // DT_HASH table
    size_t relocations, imports, exec_bytes;
};

// 0 on success; otherwise a negative step code, with a short reason in `error`.
int ff_load_module(const char *path, ff_resolver resolve, void *context,
                   struct FfModule *module, char *error, size_t error_size);
// The same at a fixed load address `at` (2 MiB aligned; 0: wherever the kernel puts it). The range is mapped with
// MAP_FIXED: the caller has reserved it (the live runtime: port/live/rt/platform_ps4.c) or knows it is free. The live
// runtime needs this because its dispatch table holds 32-bit offsets from one anchor: the library's code must lie
// within 4 GiB of the eboot's (port/live/rt/dispatch.c).
int ff_load_module_at(const char *path, uintptr_t at, ff_resolver resolve, void *context,
                      struct FfModule *module, char *error, size_t error_size);
// The same with the file read through `read` (1 on success): size bytes at offset of the ELF file to dst. The live
// runtime reads a compressed copy this way (port/live/rt/ffz.h). Reads go straight into the mapped image; when every
// PT_LOAD lies at the same file offset as its address (lld's layout), all of them are read with one call.
typedef int (*ff_reader)(void *read_context, void *dst, size_t size, uint64_t offset);
int ff_load_module_from(ff_reader read, void *read_context, uintptr_t at, ff_resolver resolve, void *context,
                        struct FfModule *module, char *error, size_t error_size);
// Address of an exported (defined, global) symbol, or NULL.
void *ff_module_symbol(const struct FfModule *module, const char *name);
