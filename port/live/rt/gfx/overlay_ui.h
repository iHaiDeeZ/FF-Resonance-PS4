// The quick menu's, the frame counter's and the "Settings saved" note's pictures (overlay_ui.c) as a list of shapes
// and glyphs for shaders/ui.vert and ui.frag. No Vulkan and no runtime: overlay.c draws them over the game's frame; a
// test can rasterize them on the CPU.
#pragma once
#include <stdint.h>

#include "quickmenu.h"

typedef struct {   // ui.vert's instance, 64 bytes (its comment describes the fields)
    float rect[4];
    float uv[4];
    uint32_t c0, c1;
    float mode, radius, stroke, angle;
    float soft, grad;
} OvInst;

typedef struct {
    int mode;                  // 0 off, 1 fps, 2 detailed
    int corner;                // 0 top left, 1 top right, 2 bottom left, 3 bottom right
    float fps, ms, ms_min, ms_max;
    const uint64_t *times;     // present times in ns, a ring of `ring` entries
    uint64_t n;                // presents so far: times[(n - 1) % ring] is the last
    unsigned ring;
    const char *perf;          // the detailed lines (perf_stats_text), or NULL
} OvCounter;

// This frame's shapes into out (at most max): the menu while v->slide > 0, the counter when c->mode, the note while
// v->toast > 0, for a W x H screen; dt: seconds since the last call (the highlight's motion). Returns the count;
// *overflow is set when more did not fit.
uint32_t ovui_build(OvInst *out, uint32_t max, const QmView *v, const OvCounter *c, float W, float H, float dt,
                    int *overflow);
// The font atlas: R8 texels (distance field), w x h
void ovui_font(uint32_t *w, uint32_t *h);
void ovui_font_texels(uint8_t *dst);
