// Frame generation on the present path (framegen.c): one frame interpolated between each pair of real frames, after
// the design of AMD FSR 3.1 frame interpolation, from the game's own motion vectors and depth (captured from its render
// passes in vk_backend.c) plus optical flow (AMD's FSR 3.1 optical flow passes, MIT: LICENSE-FidelityFX.txt).
//
// Flow of one real frame B (A = the real frame before it):
//   - while the game's frame is replayed, framegen_pass_end (called by vk_backend.c when a render pass ends) copies
//     UE's velocity target (R16G16 UNORM) and the depth bound with it, and the window texture as it is after the first
//     pass that drew into it (before the game's UI passes draw over it);
//   - the platform's window present calls framegen_record first: it captures B and, when A is there, records the
//     passes that make the frame at t = 1/2 into the command buffer; the platform composes that frame (overlay.h: the
//     upscaler, our menu and counter) into a window image and presents it, then presents B as before.
// FIFO presents land one vertical blank apart: the generated frame shows for one, B until the next generated one.
// That adds about one frame (16.7 ms at 60 Hz) of latency, plus the passes' GPU time.
//
// Settings (settings.h), read when settings_generation moves (all live):
//   framegen        off | fsr3                      (default off)
//   framegen_ui     auto | mask | none             auto: the image before the game's UI when captured, else mask
//   framegen_debug  off | vectors | ui | flow | rules | generated_only
//   framegen_flow   half | quarter                 optical flow's finest level: 1/2 or 1/4 of the game's frame
//   framegen_motion game | game_unchecked | flow   game: the game's motion vectors, checked against the pictures (an
//                                                  object whose vector explains them worse than none moves by optical
//                                                  flow), + optical flow; game_unchecked: the vectors as they are;
//                                                  flow: optical flow only
//   framegen_max_gap  milliseconds (80): no generated frame across a longer gap between real frames
// Debug views: vectors (the vector each pixel took), ui (red: B's UI pixel; orange: translucent UI over the moving
// scene), flow (the optical flow), rules (magenta / red: game vector seen in both / B only; untinted: still surface
// in both; green / yellow: B / A only; cyan: neither). The 10-second log line counts generated frames, scene cuts, GPU time, frames with game motion and
// the share of moving texels whose game vectors were refused (see fg_check.comp).
// Analysis dumps (environment, Linux and tests): FF_FRAMEGEN_DUMP=<dir> FF_FRAMEGEN_DUMP_AT=n,n,... writes for those
// presents the frame, the image before the UI, the velocity, the depth and the motion as raw files (framegen.c).
// Everything runs on the presenting / replaying thread with the back end's lock held.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "overlay.h"
#include "vkb.h"

typedef struct {
    VkImage img;   // VK_NULL_HANDLE: none, or not a plain 2D single-level single-sample image
    VkFormat fmt;
    uint32_t w, h;
} FgImage;

typedef struct {
    FgImage color[8];
    int ncolor;
    FgImage depth;
    uint32_t draws;   // draws recorded in the pass
    uint32_t w, h;    // the pass's size
    float vp[4];      // the viewport of its last draw: x, y (from the top left), width, height (width 0: unknown)
} FgPass;

// ---- the platform's window present (gfx_platform_ps4.c, gfx_platform_linux.c)
// 1 when the setting framegen is on: the present calls framegen_record before composing the real frame.
int framegen_active(void);
// Records into cb (begun, outside a render pass; slot < OV_SLOTS, its previous submission finished) the capture of the
// real frame `real` and, when a generated frame can be made, the passes that make it. Returns 1 and fills *gen (an
// image in VK_IMAGE_LAYOUT_GENERAL, real's size and crop) when there is a generated frame to present before real;
// 0 otherwise (cb must still be submitted: the capture is in it).
int framegen_record(VkCommandBuffer cb, unsigned slot, const OvSource *real, OvSource *gen);
// framegen_debug=generated_only: replaces the real frame's source by the generated one (1), so the screen shows only
// generated frames. 0 (and *s unchanged) otherwise.
int framegen_replace_real(OvSource *s);

// ---- the back end (vk_backend.c end_rendering): a render pass just ended in cb (its writes made visible to later
// commands by the back end's barrier). Captures what frame generation needs from the game's own passes.
int framegen_capturing(void);   // 0: framegen_pass_end need not be called
void framegen_pass_end(VkCommandBuffer cb, const FgPass *p);

// ---- for the frame counter / the quick menu: one line, e.g. "FG 2x: 29.8 -> 59.6 fps, GPU 1.4 ms" (empty when off)
void framegen_status(char *buf, size_t n);
