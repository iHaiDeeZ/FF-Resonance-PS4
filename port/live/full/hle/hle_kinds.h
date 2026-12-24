// Kinds of guest function the game library can run natively (port/live/full/hle/hle_native.c), each with the contract
// its native implementation meets. tools/hle/hle_scan.py reads the X(...) lines: a signature in tools/hle/hle_db.json
// names one of these kinds. Registers are the guest's (AAPCS64); every kind returns in x0 and leaves every other
// register, the flags and the vector registers as they were, which callers compiled for AAPCS64 cannot tell from the
// guest routine's own clobbers. Memory: exactly the bytes the routine writes, with the values it writes; reads never
// fault where the guest routine's reads do not (the native code reads no further than the guest's own aligned reads).
// Results of the comparisons are the guest's exact values, not only their signs: tools/hle/check_hle.sh compares
// every kind with the lifted guest routine on random inputs, x0 and memory.
//
//   memmove    x0 dst, x1 src, x2 n: copies n bytes as if through a temporary buffer (memcpy routines of the nn SDK,
//              ARM's __memcpy_aarch64 and musl's memmove all handle overlap); x0 = dst
//   memset     x0 dst, w1 byte, x2 n; x0 = dst
//   memcmp     x0 a, x1 b, x2 n; x0 = (uint32_t)(a[i] - b[i]) at the first differing byte below n, else 0
//   strlen     x0 s; x0 = length
//   strcmp     x0 a, x1 b; x0 = (uint32_t)(a[i] - b[i]) at the first i where they differ or a[i] is 0
//   strncmp    x0 a, x1 b, x2 n; as strcmp within the first n bytes, else 0
//   memchr     x0 s, w1 byte, x2 n; x0 = address of the first byte equal to (uint8_t)w1 below n, else 0
//   strchr     x0 s, w1 byte; x0 = address of the first (uint8_t)w1 before or at the terminator, else 0
//   strchrnul  x0 s, w1 byte; x0 = address of the first (uint8_t)w1 or of the terminator
//   wcslen     x0 s (32-bit wchar_t); x0 = number of units before the first 0 unit
#pragma once

#define FF_HLE_KINDS(X) \
    X(memmove)          \
    X(memset)           \
    X(memcmp)           \
    X(strlen)           \
    X(strcmp)           \
    X(strncmp)          \
    X(memchr)           \
    X(strchr)           \
    X(strchrnul)        \
    X(wcslen)
