// The present compositor (overlay.c, fsr1.c): what the window shows. The platform's window present
// (gfx_platform_ps4.c on VideoOut, gfx_platform_linux.c's virtual window) records overlay_record instead of a plain
// blit; it
//   1. scales the game's window texture to the window: vkCmdBlitImage (bilinear / nearest), or AMD FSR 1 (EASU, RCAS;
//      fsr1.c) when the setting upscaler is fsr1;
//   2. draws the quick menu (rt/quickmenu.c), the "Settings saved" note and the frame counter on top: one instanced
//      draw of the shapes and glyphs overlay_ui.c lays out (shaders/ui.vert/frag, the Lato distance field font of
//      overlay_lato.h), only when one of them is visible.
// overlay_frame_pace, before the window acquires an image, applies the frame rate cap and measures frame times.
// Settings (settings.h): fps_counter, fps_position, upscaler, sharpness, fps_cap; read when settings_generation moves.
// Everything runs on the presenting thread (the back end's lock held); nothing here touches the game's work.
#pragma once
#include <stdint.h>

#include "vkb.h"

#define OV_SLOTS 4   // frames in flight the caller may have: slot = frame % OV_SLOTS, its last use finished

typedef struct {
    VkImage img;        // the window texture, VK_IMAGE_LAYOUT_GENERAL, its writes submitted earlier on the queue
    VkFormat fmt;
    uint32_t w, h;
    int crop[4];        // x, y, width, height of the part shown (all of it when width or height is 0)
} OvSource;

typedef struct {
    VkImage img;                 // the window's image; its old contents are not kept
    VkFormat fmt;                // B8G8R8A8_UNORM or R8G8B8A8_UNORM (COLOR_ATTACHMENT and TRANSFER_DST usage)
    uint32_t w, h;
    VkImageLayout final_layout;  // where the image is left (PRESENT_SRC_KHR, or TRANSFER_SRC_OPTIMAL for a readback)
    VkAccessFlags final_access;  // and for what (0 for a present)
} OvTarget;

// Before acquiring the window's image: sleeps for the frame rate cap (fps_cap 30 / 60 / unlocked; with vsync on, 60
// is the display's own pace and nothing is added), and counts the frame for the frame counter.
void overlay_frame_pace(int vsync_on);
// Records the composition into cb (begun, outside a render pass) for slot (< OV_SLOTS; the caller waited for that
// slot's previous submission). Returns 1; 0 if nothing could be recorded (then the caller blits as before).
int overlay_record(VkCommandBuffer cb, unsigned slot, const OvSource *s, const OvTarget *t);

// Tests (gfx_platform_linux.c FF_GFX_VWINDOW_COMPARE): 0 bilinear, 1 FSR 1, 2 nearest in place of the setting; -1 the
// setting again.
void overlay_debug_upscaler(int u);

// ---- shared with fsr1.c
// A device-local image (usage, format) with memory and a 2D view of mip 0; 1 on success.
int ov_image(VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage, VkImage *img, VkDeviceMemory *mem,
             VkImageView *view);
void ov_image_free(VkImage *img, VkDeviceMemory *mem, VkImageView *view);
void ov_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags ss,
                VkAccessFlags sa, VkPipelineStageFlags ds, VkAccessFlags da);
// fsr1.c: EASU (when the crop is smaller than w x h) then RCAS (sharp >= 0: stops, 0 = most) from src_view into an
// RGBA8 image of w x h, left in GENERAL for a transfer read: *out. 0 when FSR cannot run (then the caller blits).
int fsr1_record(VkCommandBuffer cb, unsigned slot, VkImageView src_view, uint32_t sw, uint32_t sh, const int crop[4],
                uint32_t w, uint32_t h, float sharp, VkImage *out);
