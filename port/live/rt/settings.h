// Persistent player settings (settings.c): one INI-like file of "key = value" lines, read at boot before the services
// start and written only by settings_save (the quick menu's "Save settings", rt/quickmenu.c).
//   PS4:   /data/FFRL00001/settings.ini
//   Linux: $FF_SETTINGS, else build/live-linux/settings.ini
// Precedence for a key: a value set at run time (settings_set, the quick menu) > the environment variable
// FF_<KEY in upper case> (env.txt on the PS4) > the file > the caller's default. settings_save writes the values set
// at run time and those read from the file, never an environment-only one.
//
// Keys (owner in brackets; a key only stores its value until its owner reads it):
//   fps_counter      off | fps | detailed                        [overlay.c, live]
//   fps_position     top_left | top_right | bottom_left | bottom_right   [overlay.c, live]
//   upscaler         bilinear | fsr1 | nearest                   [overlay.c / fsr1.c, live]
//   sharpness        off | 0.0 .. 2.0 (RCAS stops, 0 = strongest; with upscaler fsr1)   [fsr1.c, live]
//   fps_cap          30 | 60 | unlocked                          [overlay.c present pacing, live]
//   vsync            on | off (PS4: FIFO / IMMEDIATE swapchain)  [gfx_platform_ps4.c, restart]
//   motion           on | off: the game gets the controller's motion   [services_hid.c, live]
//   menu_combo       buttons joined by '+' (L3+R3 default), or off   [quickmenu.c, live]
//   render_mode      docked | handheld                           [performance work, see quickmenu.c's table]
//   gfx_preset       quality | balanced | performance | ultra_performance
//   screen_percentage  int
//   ue_cvars         text
//   occlusion_queries  on | off
//   hle_native       on | off: libc routines of the game code run natively (port/live/full/hle)   [hle_ctl.c, live]
//   hle_plt          on | off: PLT stubs call their targets directly                              [hle_ctl.c, live]
//   hle_dispatch     on | off: indirect branches looked up at each branch site                    [hle_ctl.c, live]
// Every function is thread-safe. A string settings_get returns stays valid for the life of the process (values are
// never freed), so callers may keep it.
#pragma once
#include <stddef.h>
#include <stdint.h>

const char *settings_get(const char *key, const char *def);
int settings_get_int(const char *key, int def);
float settings_get_float(const char *key, float def);
void settings_set(const char *key, const char *value);
void settings_save(void);

// Reads the file (once; later calls do nothing). settings_get loads it on first use too.
void settings_load(void);
// Bumped by every settings_set that changes a value: a reader that caches what it derived from settings compares it.
uint32_t settings_generation(void);
// Called after every change, from the thread of settings_set, without the settings lock held (at most 16).
void settings_on_change(void (*fn)(const char *key, const char *value, void *ctx), void *ctx);
// 1 when the key's value now differs from the one it had at boot (environment or file, else def): the quick menu's
// "restart needed" marker for keys read only at start.
int settings_changed_since_boot(const char *key, const char *def);
// The file's path, for the log and the menu.
const char *settings_path(void);
// 1 if the last settings_save succeeded (0 before any).
int settings_saved_ok(void);
