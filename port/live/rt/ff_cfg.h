// Runtime switches by key: the quick menu's settings (settings_get of settings.c, when the build has it: a value set
// in the menu, else the environment FF_<KEY>, e.g. FF_RENDER_MODE for "render_mode", env.txt on the PS4, else the
// settings file), else the environment alone, else the default.
// Keys and what reads them: docs in ff_cfg.c.
#pragma once

const char *ff_cfg(const char *key, const char *def);
int ff_cfg_int(const char *key, int def);
int ff_cfg_on(const char *key, int def);   // on/off, 1/0, true/false, yes/no; anything else: def
// render_mode=handheld (read once: the applet, the display and the game's device profile are set at start)
int ff_handheld(void);
// gfx_preset (read once; restart): 0 quality, 1 balanced, 2 performance, 3 ultra_performance. A preset only changes
// the defaults of the keys below; a key set on its own wins.
//   quality            docked 1920x1080, the device profile the game picks (Switch_Console_Deferred)
//   balanced           docked 1920x1080 display, device profile Switch_Handheld_Deferred
//   performance        render_mode handheld: 1280x720 display, handheld profile
//   ultra_performance  as performance (no further lever found yet)
int ff_preset(void);
// The -DeviceProfile= appended to UECommandLine.txt (fs.c), NULL for the game's own choice: ue_device_profile
// (auto = none), else Switch_Handheld_Deferred when handheld or gfx_preset >= balanced (handheld_profile=off: none).
const char *ff_device_profile(void);
// The display size the game is told (vi, applet): 1920x1080 docked, 1280x720 handheld.
void ff_display_size(int *w, int *h);
