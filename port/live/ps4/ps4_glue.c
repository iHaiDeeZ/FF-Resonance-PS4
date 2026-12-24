// ps4-kit settings of the live runtime's eboot that must be in place before main (port/live/rt/platform_ps4.c does the
// rest from a constructor that runs after the kit's own).
#include <stdint.h>

#include "ps4_kit.h"

// The kit creates its heap at the first allocation, before any constructor of ours, and would put it at the first
// free address above 0x1000000000: inside the guest window [0x1000000000, 0x8000000000) that platform_ps4.c reserves
// for the identity-mapped guest address space. Above the window instead (free on the console: memprobe P2 reserved
// 496 GiB from 0x8000000000).
void ps4_kit_configure_heap(ps4_kit_heap_options *o) {
    o->log_tag = "ffrl";
    o->fixed_address = 0x9000000000ull;
    // A full main heap (256 MiB) maps overflow heaps of direct memory, whole and at once: up to 512 MiB each, which this
    // game does not have (it stopped for want of direct memory, 01.17). platform_ps4.c plat_housekeep gives empty ones back.
    o->overflow_direct_max = 64u << 20;
}
