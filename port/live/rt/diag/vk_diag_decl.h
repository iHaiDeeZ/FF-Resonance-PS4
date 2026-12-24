// Diagnostics hooks of the Vulkan back end (port/live/rt/diag/vk_diag.inc, included at the end of gfx/vk_backend.c).
// Included once near the top of vk_backend.c: the hook functions are static there (they read the back end's own
// state), so they are declared before the code that calls them. Every hook is one line marked "diag:" in
// vk_backend.c, behind dg_on / dg_rec (0 unless the draw inspector, the pass timing or a capture is active).
#pragma once
#include "diag.h"

static int dg_on;    // per-pass and per-draw hooks wanted (inspector, GPU pass timing, capture, the menu's live labels)
static int dg_rec;   // a capture is on: warm-up frame (texture uses) or the captured frame (memory, records, passes)
struct VTex;
static void dg_mem_read(uint64_t addr, uint64_t size);           // guest_src: the GPU side reads guest memory
static void dg_tex_touch(struct VTex *v, int fresh);              // tex_get: an image is used (fresh: made just now)
static void dg_pass_begin(void);                                  // begin_rendering, before vkCmdBeginRendering
static void dg_pass_end(void);                                    // end_rendering, after vkCmdEndRendering
static int dg_draw(const GfxShader *vs, const GfxShader *fs, int indexed, int count, int instances, int prim);   // 1: hide
static void dg_skip(int why);                                     // fallback(): a draw is skipped
static int dg_markers(void);                                      // skipped draws drawn by the debug shaders
static void dg_submit_begin(const uint64_t *handles, int n);      // be_submit, before the replay
static void dg_submit_end(void);                                  // be_submit, after it ran
static void dg_present(const tex_t *t, const int crop[4]);        // be_present, every frame
static void dg_tex_release(const tex_t *t);                       // be_texture_release
static int dg_astc_force_cpu(void);                               // vk_astc_native: diag_astc=cpu
static int dg_astc_upload(struct VTex *v);                        // tex_upload_storage: 1 when decoded on the CPU
static uint32_t *dg_spirv_guard(const uint32_t *w, uint64_t n, uint64_t *out_n);   // module_for: diag_nan_guard (NULL: as is)
static void dg_read_staged(void *dst, const void *src, uint64_t n);   // read_rgba8: a copy recorded just before, read now
static void dg_upload_clean(VkFormat f, uint8_t *p, uint64_t n);   // tex_upload_storage: NaN / Inf of float storage -> 0
