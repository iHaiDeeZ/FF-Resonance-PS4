// FFZ1 reader check (port/live/rt/ffz.c) against the raw file: the whole file with and without decoder threads, into
// zeroed and into dirty memory, and random ranges that start and end inside blocks. Prints the read and decode times.
//   test_ffz FILE.ffz RAW_FILE [random ranges]      (port/live/ps4/check_ffz_linux.sh builds and runs it)
// (_linux.c: not part of the eboot, port/live/ps4/CMakeLists.txt)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ffz.h"
#include "platform.h"

static int check(FfzFile *z, const uint8_t *raw, uint64_t off, uint64_t n, int flags, const char *what) {
    uint8_t *buf = malloc(n ? n : 1);
    memset(buf, flags & FFZ_DST_ZEROED ? 0 : 0xA5, n);
    FfzStats st = {0};
    uint64_t t0 = plat_now_ns();
    int ok = ffz_read(z, buf, n, off, flags, &st) && !memcmp(buf, raw + off, n);
    double s = (plat_now_ns() - t0) / 1e9;
    if (what || !ok)
        printf("%-28s %s: %.1f MiB from %.1f MiB stored in %.3f s (pread %.3f s, decode %.3f s thread time, %u "
               "threads, waited %.3f s, %.1f MiB zero)\n", what ? what : "range", ok ? "ok" : "MISMATCH",
               n / 1048576.0, st.file_bytes / 1048576.0, s, st.read_ns / 1e9, st.decode_ns / 1e9, st.threads,
               st.wait_ns / 1e9, st.zero_bytes / 1048576.0);
    free(buf);
    return ok;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 3) return fprintf(stderr, "usage: test_ffz FILE.ffz RAW [ranges]\n"), 2;
    const char *why = "";
    FfzFile *z = ffz_open(argv[1], &why);
    if (!z) return fprintf(stderr, "%s: %s\n", argv[1], why), 1;
    FILE *f = fopen(argv[2], "rb");
    if (!f) return perror(argv[2]), 1;
    fseek(f, 0, SEEK_END);
    uint64_t size = (uint64_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *raw = malloc(size);
    if (fread(raw, 1, size, f) != size) return fprintf(stderr, "short read\n"), 1;
    fclose(f);
    if (size != ffz_size(z)) return fprintf(stderr, "size %llu, FFZ1 says %llu\n", (unsigned long long)size,
                                            (unsigned long long)ffz_size(z)), 1;
    int ok = 1;
    setenv("FF_LOAD_THREADS", "0", 1);
    ok &= check(z, raw, 0, size, 0, "whole, 0 decoder threads");
    setenv("FF_LOAD_THREADS", "4", 1);
    ok &= check(z, raw, 0, size, 0, "whole, 4 decoder threads");
    ok &= check(z, raw, 0, size, FFZ_DST_ZEROED, "whole, 4 threads, zeroed dst");
    unsetenv("FF_LOAD_THREADS");
    ok &= check(z, raw, 0, size, 0, "whole, default threads");
    int ranges = argc > 3 ? atoi(argv[3]) : 200;
    srand(1);
    for (int i = 0; i < ranges; i++) {
        uint64_t a = ((uint64_t)rand() << 31 ^ (uint64_t)rand()) % size;
        uint64_t n = ((uint64_t)rand() << 31 ^ (uint64_t)rand()) % (i % 4 == 0 ? size - a : (5u << 20)) % (size - a);
        ok &= check(z, raw, a, n, 0, NULL);
    }
    // Damaged blocks must be refused or decode to something, never write outside the output (run under ASan).
    uint8_t bad[3] = {0xF0, 0xFF, 0xFF}, *out = malloc(4096), *junk = malloc(512);
    ok &= ffz_lz4_decode(bad, sizeof bad, out, 4096) < 0;
    int refused = 0;
    for (int i = 0; i < 200000; i++) {
        uint64_t n = 1 + (uint64_t)rand() % 512, cap = (uint64_t)rand() % 4096;
        for (uint64_t k = 0; k < n; k++) junk[k] = (uint8_t)(rand() % 7 ? rand() : (rand() & 1 ? 0xFF : 0));
        uint8_t *o = malloc(cap ? cap : 1);   // exact size: ASan sees any write past cap
        refused += ffz_lz4_decode(junk, n, o, cap) < 0;
        free(o);
    }
    printf("200000 random blocks decoded without a stray write (%d refused)\n", refused);
    free(out);
    free(junk);
    printf("%d random ranges: %s\n", ranges, ok ? "PASS" : "FAIL");
    ffz_close(z);
    free(raw);
    return ok ? 0 : 1;
}
