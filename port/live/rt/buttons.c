// The game's button pictures as PS4 buttons.
//
// The Switch build shows its buttons with small textures of their own packages (A, B, ZL, + ...). The package carries a
// PS4 picture for each (buttons.bin: tools/ps4_buttons/make_buttons.py, drawn with PromptFont, SIL Open Font License),
// as the whole package it belongs in. The game finds a package through the block table of its container
// (FFRS-Switch.utoc: 12 bytes a block, where it lies in the .ucas, its sizes and how it is packed). fs.c serves the
// pictures behind the end of the .ucas, and while the game reads the table, the entries of these packages name that
// place, unpacked. Nothing on the disk changes, and the game does no other work than for its own pictures.
// Every entry is compared with what it was made from first: with any other game data the game keeps its own pictures.
//
// Setting button_icons (settings.h, quick menu "Button icons"): ps4 (default) | switch. FF_BUTTONS: another buttons.bin.
#include "buttons.h"

#include <stdlib.h>
#include <string.h>

#include "ff_cfg.h"
#include "platform.h"
#include "rt.h"
#include "services_host.h"

typedef struct {
    uint64_t toc;        // where the entry stands in the .utoc
    uint8_t old[12];
    uint32_t when;       // 0 always, 1 Cross confirms, 2 Circle confirms
    uint32_t data, size; // in the file
    uint32_t zero[2];
} FileEntry;
_Static_assert(sizeof(FileEntry) == 40, "as make_buttons.py writes it");
typedef struct { char magic[4]; uint32_t version; uint64_t ucas, utoc; uint32_t count, zero; } FileHead;

static struct { uint64_t toc; uint8_t bytes[12]; } g_swap[64];
static int g_nswap;

uint64_t buttons_init(uint64_t toc_size, uint64_t ucas_size, uint64_t at, void (*toc_read)(uint64_t, uint8_t *, uint64_t),
                      uint8_t **data) {
    const char *want = ff_cfg("button_icons", "ps4");
    if (!strcmp(want, "switch") || !strcmp(want, "off")) {
        rt_log("buttons: the game's own pictures (button_icons=%s)", want);
        return 0;
    }
    const char *path = plat_getenv("FF_BUTTONS");
#ifdef FF_PS4
    if (!path || !*path) path = "/app0/buttons.bin";
#else
    if (!path || !*path) path = "build/ffrl_buttons.bin";
#endif
    const char *why = NULL;
    uint8_t *d = NULL;
    PlatFile *f = plat_open(path, 0);
    int64_t n = f ? plat_file_size(f) : -1;
    FileHead h;
    if (!f) why = "no such file";
    else if (n < (int64_t)sizeof h || n > 4 << 20 || !(d = malloc((size_t)n)) || plat_pread(f, d, (uint64_t)n, 0) != n)
        why = "cannot be read";
    if (f) plat_close(f);
    int circle = host_input_confirm_is_circle() == 1, count = 0;
    if (!why) {
        memcpy(&h, d, sizeof h);
        if (memcmp(h.magic, "FFBT", 4) || h.version != 1 || h.count > (uint64_t)(n - sizeof h) / sizeof(FileEntry))
            why = "not a file of pictures";
        else if (h.ucas != ucas_size || h.utoc != toc_size) why = "made for other game data";
    }
    for (uint32_t i = 0; !why && i < h.count; i++) {
        FileEntry e;
        memcpy(&e, d + sizeof h + i * sizeof e, sizeof e);
        if (e.when && e.when != (circle ? 2u : 1u)) continue;
        uint8_t now[12];
        uint64_t where = at + e.data;
        if (count == (int)(sizeof g_swap / sizeof *g_swap) || e.toc > toc_size - 12 || e.data % 16 || !e.size ||
            e.size > 65536 || e.data > n || e.size > (uint64_t)n - e.data || (where + e.size) >> 40) {
            why = "not a file of pictures";
            break;
        }
        toc_read(e.toc, now, sizeof now);
        if (memcmp(now, e.old, sizeof now)) {
            why = "made for other game data";
            break;
        }
        uint8_t *b = g_swap[count].bytes;   // offset (5 bytes), bytes stored (3), bytes unpacked (3), method (0: none)
        for (int k = 0; k < 5; k++) b[k] = (uint8_t)(where >> 8 * k);
        for (int k = 0; k < 3; k++) b[5 + k] = b[8 + k] = (uint8_t)(e.size >> 8 * k);
        b[11] = 0;
        g_swap[count++].toc = e.toc;
    }
    if (why) {
        rt_log("buttons: %s: %s; the game's own pictures stay", path, why);
        free(d);
        return 0;
    }
    g_nswap = count;
    *data = d;
    rt_log("buttons: %d pictures show PS4 buttons, %s confirms (%s, %lld bytes at %#llx of the container)", count,
           circle ? "Circle" : "Cross", path, (long long)n, (unsigned long long)at);
    return (uint64_t)n;
}

void buttons_toc(uint64_t off, uint8_t *out, uint64_t n) {
    for (int i = 0; i < g_nswap; i++) {
        uint64_t t = g_swap[i].toc, a = t > off ? t : off, b = t + 12 < off + n ? t + 12 : off + n;
        if (a < b) memcpy(out + (a - off), g_swap[i].bytes + (a - t), b - a);
    }
}
