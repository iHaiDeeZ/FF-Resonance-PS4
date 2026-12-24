// Interface between the game library's native sites (port/live/full/hle, tools/hle/hle_scan.py) and the runtime that
// switches them (port/live/rt/hle_ctl.c). Plain C, no runtime types, so the eboot and game_full.so agree on it
// without sharing headers beyond this one.
//
// A site is a guest function start that the library can leave early (port/live/full/full_prelude.h FN_ENTER):
//   FF_HLE_NATIVE  the function's kind (hle_kinds.h) runs as native x86-64 code (hle_native.c) instead of its lift
//   FF_HLE_PLT     a PLT stub calls its target's lift directly instead of loading the GOT and going through rt_dispatch
// Each site has one byte in `on` (the library's ff_hle_site_on[]): 0 runs the lift as before. The library starts with
// the native sites on and the PLT sites off; the runtime turns a PLT site on only when the dispatch table still sends
// its target to the lifted function the site would call (a target the runtime reroutes, such as a boot.c hook, keeps
// its stub on rt_dispatch). The bytes may change at any time (the quick menu): a site reads its byte on every entry.
#pragma once
#include <stdint.h>

#define FF_HLE_ABI 1
enum { FF_HLE_NATIVE = 0, FF_HLE_PLT = 1 };

typedef struct FfHleSite {
    uint64_t addr;          // guest address of the function (site)
    uint64_t got;           // FF_HLE_PLT: the GOT slot the stub reads; 0 otherwise
    uint64_t target;        // FF_HLE_PLT: the guest function the GOT slot holds; 0 otherwise
    const void *lifted;     // FF_HLE_PLT: host address of the target's lift; FF_HLE_NATIVE: the site's own lift
    uint8_t type;           // FF_HLE_NATIVE or FF_HLE_PLT
    uint8_t kind;           // FF_HLE_NATIVE: index in FF_HLE_KINDS (hle_kinds.h)
    uint8_t pad[6];
} FfHleSite;

// Exported by game_full.so (default visibility): the sites, their count and the switch bytes; NULL when the library
// has none. `abi` receives FF_HLE_ABI.
typedef const FfHleSite *(*FfHleSitesFn)(uint32_t *count, volatile uint8_t **on, uint32_t *abi);
#define FF_HLE_SITES_SYMBOL "ff_full_hle_sites"
// Name of kind k (hle_kinds.h), for the log.
typedef const char *(*FfHleKindNameFn)(uint32_t kind);
#define FF_HLE_KIND_NAME_SYMBOL "ff_full_hle_kind_name"

// Per-call-site dispatch. Every indirect branch of the lifted code (blr, br, ret through the dispatch table) calls
// rt_dispatch, so they share one host indirect jump, which the CPU predicts poorly when the call sites are many and
// their targets differ (Jaguar has a small indirect predictor). The library's prelude (port/live/full/full_prelude.h)
// instead looks the address up in the runtime's table at each site and calls the function from there: each site gets
// its own indirect call, predicted from its own history. The runtime hands the library a view of its table
// (dispatch.c); an address the view does not cover, or a library the runtime never gave one (slots 0), goes to
// rt_dispatch as before. The table is the one rt_dispatch reads, reroutes included, so both send a branch to the
// same function.
typedef struct FfDispatchView {
    const uint32_t *slot;   // slot (pc - lo) >> 2 (as a rotate, so misaligned pcs miss): offset from anchor, 0 none
    uintptr_t anchor;
    uint64_t lo;
    uint64_t slots;         // 0: no view, every branch through rt_dispatch
} FfDispatchView;
// Exported by game_full.so: copies the view (NULL: clears it, back to rt_dispatch everywhere). Returns FF_HLE_ABI.
typedef uint32_t (*FfSetDispatchFn)(const FfDispatchView *view);
#define FF_SET_DISPATCH_SYMBOL "ff_full_set_dispatch"
