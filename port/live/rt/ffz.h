// FFZ1: a big read-only file (game_full.so, the module images) stored as independently compressed LZ4 blocks, so the
// PS4 reads about a third of the bytes from its disk and decompresses them on several cores while it reads the next
// ones (the console's internal disk gives ~70 MB/s: reading 600 MB took 8.4 s of the boot). tools/ffz_pack.py writes
// it; port/live/ps4/upload_manifest.sh lists the packed files for /data/FFRL.
//
// Layout (little endian): "FFZ1", u32 header bytes (where the data starts), u64 raw size, u32 chunk size, u32 chunk
// count, u8[32] SHA-256 of the raw file, then per chunk {u64 file offset, u32 stored bytes, u32 kind} (kind 0: an LZ4
// block decoding to the chunk's raw bytes, 1: stored as is, 2: all zero, nothing stored). Chunk i holds raw bytes
// [i * chunk size, min((i + 1) * chunk size, raw size)).
#pragma once
#include <stdint.h>

typedef struct FfzFile FfzFile;
typedef struct {
    uint64_t file_bytes, raw_bytes, zero_bytes;   // read from the disk, produced, of zero chunks
    uint64_t read_ns, wait_ns, decode_ns;         // in pread, waiting for the decoders, decoding (all threads)
    uint32_t threads;
} FfzStats;

enum { FFZ_DST_ZEROED = 1 };   // the destination reads as zero already (fresh committed memory): zero chunks are skipped

// NULL when path cannot be opened or is not an FFZ1 file (`why` says which; may be NULL).
FfzFile *ffz_open(const char *path, const char **why);
uint64_t ffz_size(const FfzFile *z);
const uint8_t *ffz_sha256(const FfzFile *z);
// Raw bytes [off, off+n) to dst. 1 on success, 0 on a read error or a damaged block. Adds to *stats (may be NULL).
int ffz_read(FfzFile *z, void *dst, uint64_t n, uint64_t off, int flags, FfzStats *stats);
void ffz_close(FfzFile *z);
// LZ4 block format decoder: the number of bytes written (== cap on success for a block of exactly cap bytes), or -1.
int64_t ffz_lz4_decode(const uint8_t *src, uint64_t n, uint8_t *dst, uint64_t cap);
