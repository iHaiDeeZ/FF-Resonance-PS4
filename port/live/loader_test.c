// PS4 check of port/live/elf_loader.c: loads /app0/modules/blobtest.so into direct memory,
// resolves its import from the eboot, and runs it. The result must equal the value
// gen_blobtest.py computed.
#include <stdint.h>
#include <string.h>
#include "elf_loader.h"
#include "blobtest_expected.h"

extern int record_status(const char *, int);
int32_t flt_avail_flex(size_t *) __asm__("sceKernelAvailableFlexibleMemorySize");

#ifndef BLOB_PATH
#define BLOB_PATH "/app0/modules/blobtest.so"
#endif

static void *resolve(const char *name, void *context) {
    (void)context;
    if (!strcmp(name, "record_status")) return (void *)record_status;
    return NULL;
}

void ff_loader_test(char *text) {
    size_t flex = 0;
    record_status("loader flexible available MiB", flt_avail_flex(&flex) == 0 ? (int)(flex >> 20) : -1);
    struct FfModule module;
    char error[64];
    int rc = ff_load_module(BLOB_PATH, resolve, NULL, &module, error, sizeof(error));
    if (rc) {
        record_status(error, rc);
        strcpy(text, "FAIL: loader");
        return;
    }
    record_status("loader image KiB", (int)(module.span >> 10));
    record_status("loader executable KiB", (int)(module.exec_bytes >> 10));
    record_status("loader relocations", (int)module.relocations);
    record_status("loader imports", (int)module.imports);
    uint32_t (*entry)(uint32_t) = (uint32_t (*)(uint32_t))ff_module_symbol(&module, "blob_entry");
    if (!entry) {
        strcpy(text, "FAIL: blob_entry missing");
        return;
    }
    uint32_t result = entry(BLOB_ARG);
    record_status("blob result", (int)result);
    record_status("blob expected", (int)BLOB_EXPECT);
    record_status("loader flexible after MiB", flt_avail_flex(&flex) == 0 ? (int)(flex >> 20) : -1);
    strcpy(text, result == BLOB_EXPECT ? "PASS: loader ran blob" : "FAIL: blob result");
}
