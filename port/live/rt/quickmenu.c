// The quick menu (quickmenu.h): tabs of rows over settings.h keys, the pad handling of the hid sampling thread, and
// the snapshot the present path draws. Values are stored with settings_set at once and written to the settings file
// when the menu closes; the owner of a key reads it (live keys through settings_generation, the others at start: their
// rows carry the NEXT START tag).
//
// Keys other modules read: framegen* (gfx/framegen/framegen.h), diag_* (rt/diag/diag.h), hle_native, hle_plt,
// hle_dispatch (hle_ctl.c, live), render_mode, fps_cap, vsync, occlusion_queries, gfx_write_flush, perf_gpu_time,
// perf_log (ff_cfg.c, perf work);
// gfx_placed (vk_backend.c, through ff_cfg: the menu's value, else FF_GFX_PLACED, which the PS4 package sets to 0).
// The diagnostics' functions are weak references and framegen_status a weak definition (the PS4's FSELF tool refuses
// an import no module provides): a runtime built without them shows "not in this build".
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "diag/diag.h"
#include "quickmenu.h"
#include "rt.h"
#include "settings.h"

#ifndef FFRL_VERSION
#define FFRL_VERSION "dev"
#endif

// ---- other modules' functions (weak: a runtime without them still links; diag.h checks the prototypes)
extern void diag_capture_request(void) __attribute__((weak));
extern void diag_profile_start(int seconds) __attribute__((weak));
extern void diag_freeze_report_now(void) __attribute__((weak));
extern const char *diag_status(char *buf, size_t n) __attribute__((weak));
extern int diag_busy(void) __attribute__((weak));
extern void diag_row_value(const char *key, char *buf, size_t n) __attribute__((weak));
// framegen_status: gfx/framegen/framegen.h in gfx builds. A weak definition, not a weak reference: the PS4's FSELF
// tool refuses an import no module provides, and the nogfx eboot has no frame generation.
__attribute__((weak)) void framegen_status(char *buf, size_t n) { snprintf(buf, n, "Not in this build"); }

enum { T_CHOICE, T_SWITCH, T_ACTION, T_INFO, T_NUMBER };
enum { A_CAPTURE = 1, A_PROFILE, A_DUMP, A_DEFAULTS };
enum { I_OUTPUT = 1, I_CPU, I_FRAMEGEN, I_DIAG, I_BUILD, I_GAME, I_PRO, I_GPU, I_RENDER, I_SHADERS, I_MENU, I_SETTINGS };
enum { TAB_VIDEO, TAB_PERF, TAB_FRAMEGEN, TAB_OVERLAY, TAB_DIAG, TAB_ABOUT };

static const char *const TAB_NAMES[QM_TABS] = {"VIDEO", "PERFORMANCE", "FRAME GEN", "OVERLAY", "DIAGNOSTICS", "ABOUT"};

typedef struct {
    int tab;
    const char *label;
    const char *key;
    int type;
    const char *def;              // T_SWITCH: "on" or "off"
    const char *const *values;    // T_CHOICE: stored values, NULL-terminated
    const char *const *names;     // T_CHOICE: what the menu shows for each
    int restart;                  // read at start
    int what;                     // T_ACTION: A_*; T_INFO: I_*
    const char *help;
    int hi;                       // T_NUMBER: 0 (off) .. hi
} Item;

#define V(...) (const char *const[]){__VA_ARGS__, NULL}

// The rows, by tab. render_mode, fps_cap, vsync, occlusion_queries, gfx_write_flush, perf_gpu_time and perf_log
// belong to the performance work (ff_cfg.c); their defaults and restart flags here are this menu's view of them:
// change both here if the owner applies one live or uses another default.
static const Item ITEMS[] = {
    // VIDEO
    {TAB_VIDEO, "Render mode", "render_mode", T_CHOICE, "handheld", V("handheld", "docked"),
     V("Handheld \xc2\xb7 720p", "Docked \xc2\xb7 1080p"), 1, 0,
     "The size the game draws its frames at, as a Switch in handheld or docked mode. 720p is far lighter on the "
     "PS4's GPU; the upscaler brings it to the 1080p screen."},
    {TAB_VIDEO, "Upscaler", "upscaler", T_CHOICE, "bilinear", V("bilinear", "fsr1", "nearest"),
     V("Bilinear", "AMD FSR 1", "Nearest"), 0, 0,
     "How the game's frame is scaled to the screen. AMD FSR 1 upscales with edge reconstruction (EASU) and sharpens "
     "(RCAS); Nearest keeps hard pixels."},
    {TAB_VIDEO, "FSR 1 sharpening", "sharpness", T_CHOICE, "0.2", V("off", "2.0", "1.5", "1.0", "0.5", "0.3", "0.2", "0.1", "0.0"),
     V("Off", "2.0 \xc2\xb7 soft", "1.5", "1.0", "0.5", "0.3", "0.2", "0.1", "0.0 \xc2\xb7 sharpest"), 0, 0,
     "RCAS strength in stops: 0 is the strongest. Used with AMD FSR 1, also when the frame is already 1080p."},
    {TAB_VIDEO, "Output", NULL, T_INFO, NULL, NULL, NULL, 0, I_OUTPUT,
     "The PS4's video output: 1080p at 60 Hz. Smaller frames are scaled up to it."},
    // PERFORMANCE
    {TAB_PERF, "Frame rate cap", "fps_cap", T_CHOICE, "60", V("30", "60", "unlocked"), V("30 FPS", "60 FPS", "Unlocked"),
     0, 0, "Paces the frames shown. 30 gives even frame times when 60 is out of reach; the game may cap itself too."},
    {TAB_PERF, "V-sync", "vsync", T_SWITCH, "on", NULL, NULL, 1, 0,
     "Waits for the screen's refresh before showing a frame. Off shows it at once: lower latency, with tearing."},
    {TAB_PERF, "Replay thread", "gfx_async", T_SWITCH, "on", NULL, NULL, 1, 0,
     "Turns the game's graphics commands into GPU work on a thread of its own while the game prepares the next frame. "
     "Off if a scene flickers with it."},
    {TAB_PERF, "Early GPU start", "gfx_early_submit", T_CHOICE, "1500", V("0", "1000", "1500", "3000"),
     V("Off", "Every 1 ms", "Every 1.5 ms", "Every 3 ms"), 1, 0,
     "Hands finished parts of a frame to the GPU while the rest is still being prepared, instead of all at the end. "
     "Off if a scene flickers with it."},
    {TAB_PERF, "New shaders", "gfx_pipeline_skip", T_CHOICE, "1", V("1", "0", "2"), V("Effects late", "Wait", "Objects late"), 1, 0,
     "While a new shader is not ready. Effects late: a new particle or glow appears a few frames later, all else waits. "
     "Wait: the frame is held (a short hitch). Objects late: new objects too, as a dark shape for a moment."},
    {TAB_PERF, "Occlusion queries", "occlusion_queries", T_SWITCH, "on", NULL, NULL, 1, 0,
     "The GPU's visibility tests for the game. Off answers \"visible\" at once and draws everything; characters "
     "may need them on."},
    {TAB_PERF, "GPU write flush", "gfx_write_flush", T_CHOICE, "lazy", V("lazy", "eager"), V("Lazy \xc2\xb7 fast", "Eager \xc2\xb7 01.03"),
     1, 0, "Lazy reads data written by shaders back once per GPU run; Eager is the slower behaviour of 01.03, for "
     "problems."},
    {TAB_PERF, "Placed GPU memory", "gfx_placed", T_CHOICE, "0", V("0", "map"), V("Off \xc2\xb7 copies", "Map \xc2\xb7 testing"),
     1, 0,
     "Map lets the GPU use the game's memory pools in place, without copying them every frame. Off copies them, as "
     "every build so far. Map has not been tried on a console yet: if the game stops, set it back to Off."},
    {TAB_PERF, "Native HLE code", "hle_native", T_SWITCH, "on", NULL, NULL, 0, 0,
     "Runs native x86-64 versions of the game's hottest library functions instead of their recompiled code."},
    {TAB_PERF, "Direct library calls", "hle_plt", T_SWITCH, "on", NULL, NULL, 0, 0,
     "Calls between the game's modules jump straight to their target instead of looking it up on every call."},
    {TAB_PERF, "Branch lookup at each site", "hle_dispatch", T_SWITCH, "on", NULL, NULL, 0, 0,
     "Each indirect jump of the game code finds its target in place rather than through one shared lookup. Not "
     "measured on a console yet: compare the frame time with it Off."},
    {TAB_PERF, "CPU clock", NULL, T_INFO, NULL, NULL, NULL, 0, I_CPU,
     "The clock the cores run at, measured. A PS4 Pro in Boost Mode (Settings > System) runs them at 2.13 GHz "
     "instead of 1.6."},
    // FRAME GEN (gfx/framegen/framegen.h: every key live)
    {TAB_FRAMEGEN, "Frame generation", "framegen", T_CHOICE, "off", V("off", "fsr3"), V("Off", "AMD FSR 3"), 0, 0,
     "Makes a frame between each two of the game's from its motion vectors and optical flow (after AMD FSR 3.1): "
     "smoother motion when the GPU has time to spare, about one frame more latency."},
    {TAB_FRAMEGEN, "Motion source", "framegen_motion", T_CHOICE, "game", V("game", "game_unchecked", "flow"),
     V("Game, checked", "Game as is", "Flow only"), 0, 0,
     "Game, checked uses the game's motion vectors where they explain the pictures (cutscene characters often have "
     "wrong ones) and optical flow elsewhere. Game as is trusts every vector. Flow only ignores them."},
    {TAB_FRAMEGEN, "Flow detail", "framegen_flow", T_CHOICE, "half", V("half", "quarter"),
     V("Half", "Quarter \xc2\xb7 faster"), 0, 0,
     "The optical flow's finest level: half the game's frame size, or a quarter: less GPU time, coarser motion."},
    {TAB_FRAMEGEN, "Interface handling", "framegen_ui", T_CHOICE, "auto", V("auto", "mask", "none"),
     V("Auto", "Mask", "None"), 0, 0,
     "How generated frames keep menus and text sharp. Auto uses the frame from before the game drew its interface "
     "when it can, else Mask: they come from the real frame. None interpolates everything."},
    {TAB_FRAMEGEN, "Debug view", "framegen_debug", T_CHOICE, "off",
     V("off", "vectors", "ui", "flow", "rules", "generated_only"),
     V("Off", "Motion vectors", "Interface mask", "Optical flow", "Rules", "Generated only"), 0, 0,
     "Shows what frame generation works from, to send with a report. Generated only shows nothing but the made "
     "frames."},
    {TAB_FRAMEGEN, "Status", NULL, T_INFO, NULL, NULL, NULL, 0, I_FRAMEGEN, NULL},
    // OVERLAY
    {TAB_OVERLAY, "Frame counter", "fps_counter", T_CHOICE, "off", V("off", "fps", "detailed"), V("Off", "FPS", "Detailed"),
     0, 0, "Frames a second in a corner. Detailed adds the frame times, a graph of the last 120 frames and the GPU's "
     "work."},
    {TAB_OVERLAY, "Position", "fps_position", T_CHOICE, "top_left", V("top_left", "top_right", "bottom_left", "bottom_right"),
     V("Top left", "Top right", "Bottom left", "Bottom right"), 0, 0,
     "The counter's corner. While this menu covers the left side, a counter there moves to the right."},
    {TAB_OVERLAY, "Button icons", "button_icons", T_CHOICE, "ps4", V("ps4", "switch"), V("PlayStation", "Nintendo Switch"),
     1, 0, "The buttons the game shows in its menus and hints. PlayStation: as they are on this controller."},
    {TAB_OVERLAY, "Motion controls", "motion", T_SWITCH, "on", NULL, NULL, 0, 0,
     "The controller's motion sensors, for games that react to a shake or a turn. Off keeps the controller still for "
     "the game."},
    // DIAGNOSTICS (rt/diag/diag.h: every diag_ key live; files go to the data folder, /data/FFRL00001 on the PS4)
    {TAB_DIAG, "Capture a frame", NULL, T_ACTION, "Capture", NULL, NULL, 0, A_CAPTURE,
     "Closes the menu and saves the next frame completely: its passes, draws, shaders and what it takes to replay "
     "it, in diag/. What to send when something looks wrong on screen."},
    {TAB_DIAG, "Capture shortcut", "diag_capture_combo", T_CHOICE, "touchpad_r3", V("touchpad_r3", "l1_r1_r3", "off"),
     V("Touchpad + R3", "L1 + R1 + R3", "Off"), 0, 0,
     "Press together to capture the next frame. For Touchpad + R3, hold R3 and click the left half of the pad."},
    {TAB_DIAG, "Record a CPU profile", NULL, T_ACTION, "Record", NULL, NULL, 0, A_PROFILE,
     "Closes the menu, then samples every game thread for the profile length: where the CPU's time goes when the "
     "game is slow. Saved in profiles/."},
    {TAB_DIAG, "Profile length", "diag_profile_seconds", T_CHOICE, "10", V("5", "10", "20", "30"),
     V("5 s", "10 s", "20 s", "30 s"), 0, 0, "How long a CPU profile records."},
    {TAB_DIAG, "Thread report", NULL, T_ACTION, "Write", NULL, NULL, 0, A_DUMP,
     "Writes every game thread's state now (what it waits on, its last system call, its calls) to hang.log."},
    {TAB_DIAG, "Freeze report", "diag_freeze_report", T_SWITCH, "on", NULL, NULL, 0, 0,
     "When no frame is shown for the time below, writes the thread report to hang.log, and again at three times "
     "it: what to send after a freeze."},
    {TAB_DIAG, "Freeze after", "diag_freeze_seconds", T_CHOICE, "10", V("10", "20", "30"), V("10 s", "20 s", "30 s"),
     0, 0, "How long without a new frame counts as a freeze."},
    {TAB_DIAG, "Long-wait log", "diag_long_wait_ms", T_CHOICE, "2000", V("off", "500", "1000", "2000", "5000"),
     V("Off", "0.5 s", "1 s", "2 s", "5 s"), 0, 0,
     "Logs a game thread that waited this long for a lock, a condition or another thread, with what it waited on "
     "and its caller."},
    {TAB_DIAG, "GPU timings", "perf_gpu_time", T_SWITCH, "on", NULL, NULL, 1, 0,
     "Times every GPU submission with timestamps, for the detailed counter and the log."},
    {TAB_DIAG, "GPU pass timing", "diag_gpu_passes", T_SWITCH, "off", NULL, NULL, 0, 0,
     "Times every render pass on the GPU: the slowest in the detailed frame counter, the top ten in the log every "
     "10 s."},
    {TAB_DIAG, "Hide a pass", "diag_hide_pass", T_NUMBER, "0", NULL, NULL, 0, 0,
     "Hides every draw of one render pass of the frame (counted from 1), to find what draws a glitch. Left / Right "
     "step, A turns it off.", 999},
    {TAB_DIAG, "Hide a fragment shader", "diag_hide_fs", T_NUMBER, "0", NULL, NULL, 0, 0,
     "Hides the draws of the frame's Nth fragment shader. Left / Right step, A turns it off.", 999},
    {TAB_DIAG, "Show skipped draws", "diag_skip_markers", T_SWITCH, "off", NULL, NULL, 0, 0,
     "Draws what the translation had to skip with debug shaders, so missing geometry shows where it should be."},
    {TAB_DIAG, "Shader NaN guard", "diag_nan_guard", T_SWITCH, "on", NULL, NULL, 1, 0,
     "Stores 0 where a shader writes NaN to a colour target, as the Switch's GPU does, so no black blocks stay in "
     "the anti-aliasing history. Off for a comparison."},
    {TAB_DIAG, "ASTC textures", "diag_astc", T_CHOICE, "auto", V("auto", "cpu", "off"),
     V("Auto", "CPU decode", "Off"), 0, 0,
     "Auto lets the GPU read ASTC textures where it can; CPU decode decodes them on the CPU (slower); Off leaves "
     "them undecoded. Applies to textures loaded after the change."},
    {TAB_DIAG, "Capture pass images", "diag_capture_passes", T_SWITCH, "on", NULL, NULL, 0, 0,
     "A frame capture also saves a small picture of every render pass, to see where a glitch first appears."},
    {TAB_DIAG, "Capture replay data", "diag_capture_data", T_SWITCH, "on", NULL, NULL, 0, 0,
     "A frame capture also saves the GPU commands and memory, so the frame can be replayed exactly on the PC "
     "(200-600 MB). Off saves only the pictures and lists."},
    {TAB_DIAG, "Performance log", "perf_log", T_CHOICE, "2", V("0", "1", "2"), V("Off", "Every 10 s", "Every second"), 0, 0,
     "Frame rate, CPU and GPU times and draw counts in the log."},
    {TAB_DIAG, "Status", NULL, T_INFO, NULL, NULL, NULL, 0, I_DIAG, NULL},
    // ABOUT
    {TAB_ABOUT, "Build", NULL, T_INFO, NULL, NULL, NULL, 0, I_BUILD, NULL},
    {TAB_ABOUT, "Game", NULL, T_INFO, NULL, NULL, NULL, 0, I_GAME, NULL},
    {TAB_ABOUT, "CPU", NULL, T_INFO, NULL, NULL, NULL, 0, I_CPU, NULL},
    {TAB_ABOUT, "PS4 Pro", NULL, T_INFO, NULL, NULL, NULL, 0, I_PRO, NULL},
    {TAB_ABOUT, "GPU", NULL, T_INFO, NULL, NULL, NULL, 0, I_GPU, NULL},
    {TAB_ABOUT, "Render mode", NULL, T_INFO, NULL, NULL, NULL, 0, I_RENDER, NULL},
    {TAB_ABOUT, "Shaders", NULL, T_INFO, NULL, NULL, NULL, 0, I_SHADERS, NULL},
    {TAB_ABOUT, "Settings", NULL, T_INFO, NULL, NULL, NULL, 0, I_SETTINGS, NULL},
    {TAB_ABOUT, "Restore defaults", NULL, T_ACTION, "Restore", NULL, NULL, 0, A_DEFAULTS,
     "Every setting in this menu back to its default, saved when the menu closes."},
};
#define NITEMS ((int)(sizeof ITEMS / sizeof *ITEMS))

static PlatMutex g_lock;   // zeroed: valid on both platforms
static struct {
    int open;
    int tab;
    int sel[QM_TABS];          // the selected item per tab (an index into ITEMS), -1: none yet
    int wait_release;          // closed: hide the pad from the game until every button is released
    uint64_t prev;             // last tick's buttons (with stick directions as D-pad bits)
    uint64_t next_repeat[4];   // repeat timers: up down left right
    uint64_t held_since[4];    // when each direction was pressed
    char status[96];
    uint64_t status_until;
    uint32_t gen;
    uint32_t combo_gen;        // settings generation the combo was parsed at
    uint64_t combo;            // PAD_* bits; 0: off
    char combo_text[24];
    int combo_parsed;
    int dirty;                 // a value changed since the menu opened
    int pending;               // A_CAPTURE / A_PROFILE: started once the menu is out of sight and its buttons released
    // the slide: from `from` towards open (1) or closed (0) since `t0`
    float from;
    uint64_t t0;
    // the note after closing
    char toast[48];
    int toast_ok;
    uint64_t toast_t0;
    int probed;                // the CPU clock and the PS4 Pro state, measured at the first open
    unsigned mhz;
    int neo;                   // the app runs in the PS4 Pro's Neo mode: 1, 0, -1 unknown
    int has_neo;               // the console is a PS4 Pro: 1, 0, -1 unknown
    char info[QM_INFO_COUNT][96];
} M;

#define SLIDE_IN_NS 200000000ull
#define SLIDE_OUT_NS 140000000ull
#define TOAST_NS 2200000000ull

// ---- the combo
static const struct { const char *name; uint64_t bit; } COMBO_NAMES[] = {
    {"L3", PAD_STICK_L}, {"R3", PAD_STICK_R}, {"LS", PAD_STICK_L}, {"RS", PAD_STICK_R}, {"L1", PAD_L}, {"R1", PAD_R},
    {"L", PAD_L}, {"R", PAD_R}, {"L2", PAD_ZL}, {"R2", PAD_ZR}, {"ZL", PAD_ZL}, {"ZR", PAD_ZR},
    {"OPTIONS", PAD_PLUS}, {"START", PAD_PLUS}, {"PLUS", PAD_PLUS}, {"TOUCHPAD", PAD_MINUS}, {"SELECT", PAD_MINUS},
    {"MINUS", PAD_MINUS}, {"UP", PAD_UP}, {"DOWN", PAD_DOWN}, {"LEFT", PAD_LEFT}, {"RIGHT", PAD_RIGHT},
    {"A", PAD_A}, {"B", PAD_B}, {"X", PAD_X}, {"Y", PAD_Y}, {"TRIANGLE", PAD_X}, {"SQUARE", PAD_Y},
};

static uint64_t parse_combo(const char *s) {
    snprintf(M.combo_text, sizeof M.combo_text, "L3 + R3");
    if (!s || !*s || !strcasecmp(s, "off") || !strcasecmp(s, "none")) {
        snprintf(M.combo_text, sizeof M.combo_text, "off");
        return 0;
    }
    char buf[64], *save = NULL, text[24] = "";
    snprintf(buf, sizeof buf, "%s", s);
    uint64_t bits = 0;
    for (char *t = strtok_r(buf, "+ ", &save); t; t = strtok_r(NULL, "+ ", &save)) {
        unsigned i;
        for (i = 0; i < sizeof COMBO_NAMES / sizeof *COMBO_NAMES; i++)
            if (!strcasecmp(t, COMBO_NAMES[i].name)) break;
        if (i == sizeof COMBO_NAMES / sizeof *COMBO_NAMES) {
            rt_log("quickmenu: menu_combo \"%s\": unknown button %s; L3+R3 instead", s, t);
            return PAD_STICK_L | PAD_STICK_R;
        }
        bits |= COMBO_NAMES[i].bit;
        size_t n = strlen(text);
        snprintf(text + n, sizeof text - n, "%s%s", n ? " + " : "", COMBO_NAMES[i].name);
    }
    for (char *p = text; *p; p++) *p = (char)(*p >= 'a' && *p <= 'z' ? *p - 32 : *p);
    snprintf(M.combo_text, sizeof M.combo_text, "%s", text);
    return bits;
}

// ---- the machine (ABOUT, CPU clock)
#if defined(__x86_64__)
// The cores' clock: chains of dependent register additions, one cycle each, the shortest of seven ~1 ms runs (as
// ps4-kit's ps4_kit_cpu_mhz: the TSC runs at its own rate whatever the cores do).
static unsigned measure_mhz(void) {
    double best = 1e30;
    for (int run = 0; run < 7; run++) {
        uint64_t x = 0, one = 1, t0 = plat_now_ns();
        for (int i = 0; i < (1 << 15); i++)
            __asm__ volatile("add %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\t"
                             "add %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\t"
                             "add %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\t"
                             "add %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\t"
                             "add %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\tadd %1, %0\n\t"
                             "add %1, %0\n\tadd %1, %0"
                             : "+r"(x)
                             : "r"(one));
        double ns = (double)(plat_now_ns() - t0);
        if (ns > 0 && ns < best) best = ns;
    }
    return (unsigned)((double)(1 << 15) * 32.0 / best * 1000.0 + 0.5);
}
#else
static unsigned measure_mhz(void) { return 0; }
#endif

#if defined(FF_PS4)
// sceKernelIsNeoMode through libkernel's symbol table (as ps4-kit's sampler finds libkernel): 1 when the app runs in
// the PS4 Pro's Neo mode. The functions used are ones ps4-kit's runtime imports already.
typedef struct { void *address; uint32_t size; int32_t prot; } QmSegment;
typedef struct { size_t size; char name[256]; QmSegment segments[4]; uint32_t segment_count; uint8_t fingerprint[20]; } QmModule;
int32_t qm_module_list(int32_t *handles, size_t count, size_t *available) __asm__("sceKernelGetModuleList");
int32_t qm_module_info(int32_t handle, QmModule *info) __asm__("sceKernelGetModuleInfo");
int32_t qm_dlsym(int32_t handle, const char *symbol, void **address) __asm__("sceKernelDlsym");

static int kernel_flag(const char *name) {
    int32_t handles[256];
    size_t n = 0;
    if (qm_module_list(handles, 256, &n) != 0) return -1;
    for (size_t i = 0; i < n && i < 256; i++) {
        QmModule mi;
        memset(&mi, 0, sizeof mi);
        mi.size = sizeof mi;
        if (qm_module_info(handles[i], &mi) != 0 || !strstr(mi.name, "libkernel")) continue;
        void *f = NULL;
        if (qm_dlsym(handles[i], name, &f) == 0 && f) return ((int (*)(void))f)() ? 1 : 0;
    }
    return -1;
}
#else
static int kernel_flag(const char *name) { return (void)name, -1; }
#endif

static void probe(void) {
    if (M.probed) return;
    M.probed = 1;
    M.mhz = measure_mhz();
    M.neo = kernel_flag("sceKernelIsNeoMode");
    M.has_neo = kernel_flag("sceKernelHasNeoMode");
    rt_log("quickmenu: CPU cores at %u MHz%s, Neo mode %s, PS4 Pro %s", M.mhz, M.mhz >= 2000 ? " (Boost Mode)" : "",
           M.neo < 0 ? "unknown" : M.neo ? "on" : "off", M.has_neo < 0 ? "unknown" : M.has_neo ? "yes" : "no");
}

void quickmenu_set_info(int which, const char *text) {
    if (which < 0 || which >= QM_INFO_COUNT) return;
    plat_mutex_lock(&g_lock);
    snprintf(M.info[which], sizeof M.info[which], "%s", text ? text : "");
    plat_mutex_unlock(&g_lock);
}

// ---- values
static int choice_index(const Item *it, const char *v) {
    for (int i = 0; it->values[i]; i++)
        if (!strcasecmp(it->values[i], v)) return i;
    return -1;
}

static int choice_count(const Item *it) {
    int n = 0;
    while (it->values[n]) n++;
    return n;
}

static int switch_on(const Item *it) {
    const char *v = settings_get(it->key, it->def);
    return !(!strcasecmp(v, "off") || !strcmp(v, "0") || !strcasecmp(v, "false") || !strcasecmp(v, "no"));
}

// dir: -1 / +1 (a choice wraps; a switch: off / on), 0: a switch toggles
static void change(const Item *it, int dir) {
    if (!it->key) return;
    if (it->type == T_CHOICE) {
        int n = choice_count(it), i = choice_index(it, settings_get(it->key, it->def));
        if (i < 0) i = choice_index(it, it->def);
        if (i < 0) i = 0;
        settings_set(it->key, it->values[(i + (dir ? dir : 1) + n) % n]);
        M.dirty = 1;
    } else if (it->type == T_SWITCH) {
        int on = dir < 0 ? 0 : dir > 0 ? 1 : !switch_on(it);
        if (on != switch_on(it)) {
            settings_set(it->key, on ? "on" : "off");
            M.dirty = 1;
        }
    } else if (it->type == T_NUMBER) {   // dir: a step (clamped to 0 .. hi), 0: off
        int cur = atoi(settings_get(it->key, it->def)), x = dir ? cur + dir : 0;
        x = x < 0 ? 0 : x > it->hi ? it->hi : x;
        if (x != cur) {
            char b[16];
            snprintf(b, sizeof b, "%d", x);
            settings_set(it->key, b);
            M.dirty = 1;
        }
    }
}

static void set_status(const char *msg) {
    snprintf(M.status, sizeof M.status, "%s", msg);
    M.status_until = plat_now_ns() + 4000000000ull;
}

static float slide_now(uint64_t now) {
    float target = M.open ? 1.f : 0.f;
    uint64_t span = M.open ? SLIDE_IN_NS : SLIDE_OUT_NS;
    float t = M.t0 ? (float)((double)(now - M.t0) / (double)span) : 1.f;
    if (t >= 1.f) return target;
    return M.from + (target - M.from) * t;
}

static void set_open(int open, uint64_t now) {
    M.from = slide_now(now);
    M.open = open;
    M.t0 = now;
    M.gen++;
}

static void close_menu(uint64_t now) {
    set_open(0, now);
    M.wait_release = 1;
    if (M.dirty) {
        settings_save();
        int ok = settings_saved_ok();
        snprintf(M.toast, sizeof M.toast, ok ? "Settings saved" : "Could not save the settings");
        M.toast_ok = ok;
        M.toast_t0 = now + SLIDE_OUT_NS;
        M.dirty = 0;
    }
    rt_log("quickmenu: closed%s", M.toast_t0 > now ? (M.toast_ok ? ", settings saved" : ", could not save") : "");
}

// An action (under the lock). Returns an action to run once the lock is released (fire), 0 for none.
static int run(const Item *it, uint64_t now) {
    switch (it->what) {
    case A_CAPTURE:
        if (!diag_capture_request) {
            set_status("Frame capture is not in this build");
            break;
        }
        M.pending = A_CAPTURE;
        close_menu(now);
        break;
    case A_PROFILE:
        if (!diag_profile_start) {
            set_status("The CPU profiler is not in this build");
            break;
        }
        M.pending = A_PROFILE;
        close_menu(now);
        break;
    case A_DUMP:
        if (!diag_freeze_report_now) {
            set_status("Thread reports are not in this build");
            break;
        }
        return A_DUMP;
    case A_DEFAULTS:
        for (int i = 0; i < NITEMS; i++)
            if (ITEMS[i].key && ITEMS[i].def) settings_set(ITEMS[i].key, ITEMS[i].def);
        M.dirty = 1;
        set_status("Defaults restored: saved when the menu closes");
        break;
    }
    return 0;
}

// Runs an action of the diagnostics with the lock released (they write files), then reports it.
static void fire(int what) {
    char msg[96] = "";
    if (what == A_CAPTURE && diag_capture_request) {
        diag_capture_request();
        snprintf(msg, sizeof msg, "Capturing the next frame");
    } else if (what == A_PROFILE && diag_profile_start) {
        diag_profile_start(0);   // diag_profile_seconds long
        snprintf(msg, sizeof msg, "Recording a CPU profile \xc2\xb7 %d s", settings_get_int("diag_profile_seconds", 10));
    } else if (what == A_DUMP && diag_freeze_report_now) {
        diag_freeze_report_now();
        if (diag_status) diag_status(msg, sizeof msg);
        if (!msg[0]) snprintf(msg, sizeof msg, "Thread report written to hang.log");
    } else {
        return;
    }
    rt_log("quickmenu: %s", msg);
    uint64_t now = plat_now_ns();
    plat_mutex_lock(&g_lock);
    M.gen++;
    if (what == A_DUMP) set_status(msg);
    else {
        snprintf(M.toast, sizeof M.toast, "%s", msg);
        M.toast_ok = 1;
        M.toast_t0 = now;
    }
    plat_mutex_unlock(&g_lock);
}

static int selectable(int i) { return ITEMS[i].type != T_INFO; }

// the tab's selected item: the remembered one, else its first selectable row (-1: none)
static int tab_sel(int tab) {
    int s = M.sel[tab];
    if (s >= 0 && s < NITEMS && ITEMS[s].tab == tab && selectable(s)) return s;
    for (int i = 0; i < NITEMS; i++)
        if (ITEMS[i].tab == tab && selectable(i)) return M.sel[tab] = i;
    return M.sel[tab] = -1;
}

static void move(int dir) {
    int s = tab_sel(M.tab);
    if (s < 0) return;
    for (int k = 0; k < NITEMS; k++) {
        s = (s + dir + NITEMS) % NITEMS;
        if (ITEMS[s].tab == M.tab && selectable(s)) break;
    }
    M.sel[M.tab] = s;
}

// Press edges with repeat for the four directions: index 0 up, 1 down, 2 left, 3 right
static int pressed(uint64_t v, uint64_t bit, int k, uint64_t now) {
    if (!(v & bit)) return 0;
    if (!(M.prev & bit)) {
        M.next_repeat[k] = now + 380000000ull;
        M.held_since[k] = now;
        return 1;
    }
    if (now >= M.next_repeat[k]) {
        M.next_repeat[k] = now + 85000000ull;
        return 1;
    }
    return 0;
}

int quickmenu_filter(HostPad *pad) {
    uint64_t now = plat_now_ns();
    uint64_t b = pad->buttons;
    plat_mutex_lock(&g_lock);
    uint32_t sg = settings_generation();
    if (!M.combo_parsed || sg != M.combo_gen) {
        M.combo = parse_combo(settings_get("menu_combo", "L3+R3"));
        M.combo_gen = sg;
        if (!M.combo_parsed) {
            for (int t = 0; t < QM_TABS; t++) M.sel[t] = -1;
            rt_log("quickmenu: %s opens the quick menu", M.combo ? M.combo_text : "(off)");
        }
        M.combo_parsed = 1;
    }
    // the menu's view of the pad: D-pad, left stick past half as D-pad, the scripted menu bits
    const int32_t t = 16384;
    uint64_t v = b & 0xffff;
    if (pad->ly > t) v |= PAD_UP;
    if (pad->ly < -t) v |= PAD_DOWN;
    if (pad->lx < -t) v |= PAD_LEFT;
    if (pad->lx > t) v |= PAD_RIGHT;
    if (b & PAD_MENU_UP) v |= PAD_UP;
    if (b & PAD_MENU_DOWN) v |= PAD_DOWN;
    if (b & PAD_MENU_LEFT) v |= PAD_LEFT;
    if (b & PAD_MENU_RIGHT) v |= PAD_RIGHT;
    if (b & PAD_MENU_OK) v |= PAD_A;
    if (b & PAD_MENU_BACK) v |= PAD_B;
    if (b & PAD_MENU_L1) v |= PAD_L;
    if (b & PAD_MENU_R1) v |= PAD_R;
    v |= b & PAD_MENU_TOGGLE;
    int toggle = ((v & PAD_MENU_TOGGLE) && !(M.prev & PAD_MENU_TOGGLE)) ||
                 (M.combo && (v & M.combo) == M.combo && (M.prev & M.combo) != M.combo);
    int hide = 0, act = 0;
    if (!M.open) {
        if (toggle) {
            set_open(1, now);
            M.dirty = 0;
            M.toast_t0 = 0;
            M.pending = 0;
            probe();
            rt_log("quickmenu: opened");
            hide = 1;
        } else {
            if (M.wait_release) {
                if (v & 0xffffull) hide = 1;
                else M.wait_release = 0;
            }
            // a capture or a profile starts once the panel is out of the picture and the buttons are released
            if (!M.wait_release && M.pending && slide_now(now) <= 0.f) act = M.pending, M.pending = 0;
        }
    } else {
        hide = 1;
        if (toggle || ((v & (PAD_B | PAD_PLUS)) && !(M.prev & (PAD_B | PAD_PLUS)))) {
            close_menu(now);
        } else {
            int tab = M.tab;
            if ((v & PAD_L) && !(M.prev & PAD_L)) tab = (tab + QM_TABS - 1) % QM_TABS;
            if ((v & PAD_R) && !(M.prev & PAD_R)) tab = (tab + 1) % QM_TABS;
            if (tab != M.tab) M.tab = tab, M.gen++;
            int s = tab_sel(M.tab);
            if (s >= 0) {
                if (pressed(v, PAD_UP, 0, now)) move(-1), M.gen++;
                if (pressed(v, PAD_DOWN, 1, now)) move(1), M.gen++;
                const Item *it = &ITEMS[tab_sel(M.tab)];
                // a number held for over 1.5 s moves by 10
                int big = it->type == T_NUMBER ? 10 : 1;
                if (pressed(v, PAD_LEFT, 2, now) && it->type != T_ACTION)
                    change(it, now - M.held_since[2] > 1500000000ull ? -big : -1), M.gen++;
                if (pressed(v, PAD_RIGHT, 3, now) && it->type != T_ACTION)
                    change(it, now - M.held_since[3] > 1500000000ull ? big : 1), M.gen++;
                if ((v & PAD_A) && !(M.prev & PAD_A)) {
                    if (it->type == T_ACTION) act = run(it, now);
                    else change(it, 0);
                    M.gen++;
                }
            }
        }
    }
    M.prev = v;
    plat_mutex_unlock(&g_lock);
    if (act) fire(act);
    pad->buttons &= ~PAD_MENU_ALL;
    if (hide) {   // the game sees a connected pad with nothing pressed
        pad->buttons = 0;
        pad->lx = pad->ly = pad->rx = pad->ry = 0;
    }
    return hide;
}

// ---- the snapshot
static void info_text(const Item *it, char *out, size_t n) {
    switch (it->what) {
    case I_OUTPUT: snprintf(out, n, "1920 \xc3\x97 1080 \xc2\xb7 60 Hz"); break;
    case I_CPU:
        if (!M.mhz) snprintf(out, n, "not measured");
        else snprintf(out, n, "%.2f GHz%s", M.mhz / 1000.0, M.mhz >= 2000 ? " \xc2\xb7 Boost Mode" : "");
        break;
    case I_FRAMEGEN:
        out[0] = 0;
        framegen_status(out, n);
        if (!out[0]) snprintf(out, n, "%s", strcmp(settings_get("framegen", "off"), "off") ? "Waiting for frames" : "Off");
        break;
    case I_DIAG:
        out[0] = 0;
        if (!diag_status) snprintf(out, n, "Not in this build");
        else diag_status(out, n);
        if (!out[0]) snprintf(out, n, "%s", diag_busy && diag_busy() ? "Working\xe2\x80\xa6" : "Ready");
        break;
#if defined(FF_PS4)
    case I_BUILD: snprintf(out, n, "v%s \xc2\xb7 PS4", FFRL_VERSION); break;
#else
    case I_BUILD: snprintf(out, n, "%s \xc2\xb7 Linux", FFRL_VERSION); break;
#endif
    case I_GAME: snprintf(out, n, "Switch version, Unreal Engine 5"); break;
    case I_PRO:   // Neo mode: the app's own Pro mode (its package must ask for it); Boost Mode: the system setting
        if (M.has_neo == 0) snprintf(out, n, "No \xc2\xb7 a base PS4");
        else if (M.neo == 1) snprintf(out, n, "Neo mode%s", M.mhz >= 2000 ? " \xc2\xb7 2.13 GHz" : "");
        else if (M.mhz >= 2000) snprintf(out, n, "Boost Mode \xc2\xb7 2.13 GHz");
        else if (M.has_neo == 1) snprintf(out, n, "Boost Mode off");
        else snprintf(out, n, "Base mode \xc2\xb7 no Boost");
        break;
    case I_GPU: snprintf(out, n, "%s", M.info[QM_INFO_GPU][0] ? M.info[QM_INFO_GPU] : "No graphics in this run"); break;
    case I_RENDER: {
        const char *m = settings_get("render_mode", "handheld");
        snprintf(out, n, "%s%s", !strcmp(m, "docked") ? "Docked \xc2\xb7 1080p" : "Handheld \xc2\xb7 720p",
                 settings_changed_since_boot("render_mode", "handheld") ? " (next start)" : "");
        break;
    }
    case I_SHADERS: snprintf(out, n, "%s", M.info[QM_INFO_SHADERS][0] ? M.info[QM_INFO_SHADERS] : "Translated as needed"); break;
    case I_SETTINGS: snprintf(out, n, "%s", settings_path()); break;
    case I_MENU: snprintf(out, n, "%s", M.combo_text); break;
    default: out[0] = 0;
    }
}

int quickmenu_view(QmView *o) {
    uint64_t now = plat_now_ns();
    memset(o, 0, sizeof *o);
    plat_mutex_lock(&g_lock);
    o->open = M.open;
    float s = slide_now(now);
    o->slide = s <= 0.f ? 0.f : 1.f - (1.f - s) * (1.f - s) * (1.f - s);   // ease out
    if (M.toast_t0 && now >= M.toast_t0 && now < M.toast_t0 + TOAST_NS) {
        double t = (double)(now - M.toast_t0) / 1e9, left = (double)(M.toast_t0 + TOAST_NS - now) / 1e9;
        o->toast = (float)fmin(1.0, fmin(t / 0.15, left / 0.4));
        snprintf(o->toast_text, sizeof o->toast_text, "%s", M.toast);
        o->toast_ok = M.toast_ok;
    }
    o->animating = (s > 0.f && s < 1.f) || o->toast > 0.f || (M.toast_t0 && now < M.toast_t0);   // (draw them all)
    if (M.status[0] && now < M.status_until) snprintf(o->status, sizeof o->status, "%s", M.status);
    snprintf(o->combo, sizeof o->combo, "%s", M.combo_parsed ? M.combo_text : "L3 + R3");
    snprintf(o->version, sizeof o->version, "%s", FFRL_VERSION);
    o->tab = M.tab;
    for (int t = 0; t < QM_TABS; t++) o->tab_name[t] = TAB_NAMES[t];
    int sel = o->slide > 0.f ? tab_sel(M.tab) : -1;
    o->sel = -1;
    if (o->slide > 0.f) {
        for (int i = 0; i < NITEMS && o->nrows < QM_MAX_ROWS; i++) {
            const Item *it = &ITEMS[i];
            if (it->tab != M.tab) continue;
            int r = o->nrows++;
            if (i == sel) o->sel = r;
            snprintf(o->row[r].label, sizeof o->row[r].label, "%s", it->label);
            o->row[r].kind = it->type == T_CHOICE || it->type == T_NUMBER ? QM_CHOICE
                             : it->type == T_SWITCH ? QM_SWITCH : it->type == T_ACTION ? QM_ACTION : QM_INFO;
            o->row[r].restart = (uint8_t)it->restart;
            if (it->type == T_CHOICE) {
                const char *cur = settings_get(it->key, it->def);
                int k = choice_index(it, cur);
                if (k < 0) k = choice_index(it, it->def);
                snprintf(o->row[r].value, sizeof o->row[r].value, "%s", k >= 0 ? it->names[k] : cur);
                o->row[r].nopt = (uint8_t)choice_count(it);
                o->row[r].opt = (uint8_t)(k < 0 ? 0 : k);
            } else if (it->type == T_NUMBER) {   // no position marks; the diagnostics say what the number is
                char *val = o->row[r].value;
                size_t vn = sizeof o->row[r].value;
                int x = atoi(settings_get(it->key, it->def));
                val[0] = 0;
                if (x && diag_row_value) diag_row_value(it->key, val, vn);
                if (!x) snprintf(val, vn, "Off");
                else if (!val[0]) snprintf(val, vn, "%d", x);
            } else if (it->type == T_SWITCH) {
                o->row[r].on = (uint8_t)switch_on(it);
                snprintf(o->row[r].value, sizeof o->row[r].value, "%s", o->row[r].on ? "On" : "Off");
            } else if (it->type == T_ACTION) {
                snprintf(o->row[r].value, sizeof o->row[r].value, "%s", it->def);
            } else {
                info_text(it, o->row[r].value, sizeof o->row[r].value);
            }
            if (it->restart && it->key && settings_changed_since_boot(it->key, it->def)) o->row[r].pending = 1;
        }
        if (sel >= 0) {
            if (ITEMS[sel].help) snprintf(o->help, sizeof o->help, "%s", ITEMS[sel].help);
        }
    }
    plat_mutex_unlock(&g_lock);
    o->confirm_circle = host_input_confirm_is_circle();
    return o->slide > 0.f || o->toast > 0.f;
}

int quickmenu_is_open(void) { return __atomic_load_n(&M.open, __ATOMIC_RELAXED); }

int quickmenu_animating(void) {
    uint64_t now = plat_now_ns();
    plat_mutex_lock(&g_lock);
    float s = slide_now(now);
    int a = (s > 0.f && s < 1.f) || (M.toast_t0 && now < M.toast_t0 + 150000000ull);   // sliding, the note fading in
    plat_mutex_unlock(&g_lock);
    return a;
}

uint32_t quickmenu_generation(void) {
    plat_mutex_lock(&g_lock);
    uint32_t g = M.gen;
    plat_mutex_unlock(&g_lock);
    return g + settings_generation() * 0x10001u;
}
