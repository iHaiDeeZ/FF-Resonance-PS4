// Diagnostics of the FF Resonance live runtime (port/live/rt/diag): what a player's report needs so a problem can be
// pinned down without guesswork. Built into every runtime (Linux and PS4, with and without the graphics layer); the
// graphics parts live in diag/vk_diag.inc, compiled inside gfx/vk_backend.c.
//
//   Frame capture   one request captures the NEXT frame completely: every render pass's colour / depth targets as
//                   thumbnails, the final image, a per-draw list (shaders, state, textures with formats, skipped draws and
//                   why) and everything the replay of that frame read: the NVN command records of its submissions, the
//                   guest memory they read (page snapshots, deduplicated, LZ4), the texture / sampler registrations, the
//                   back end's state at the frame's start and the contents of every image it used (block-compressed
//                   ones too: images the game fills with GPU copies are not what their storage in guest memory holds).
//                   Output: <data>/diag/capture_NNN/ (README.txt, final.png, passes/, draws.txt, capture.ffcap).
//                   tools/ffrl_capture.py lists and converts it; FF_DIAG_REPLAY=<dir> replays it on Linux (main.c).
//   CPU profile     N seconds of samples of every guest thread (host pc at the sample, symbolized to the lifted game
//                   function, or to the runtime's own function), report in <data>/profiles/profile_NNN.txt.
//   Freeze report   no present for diag_freeze_seconds: every guest thread's state (priority, core, what it waits on,
//                   last SVC, guest lr and frame chain) to <data>/hang.log, again at 3x the time.
//   Long-wait log   a guest thread blocked longer than diag_long_wait_ms (lock, condition variable, address arbiter,
//                   WaitSynchronization): one log line with the object and the caller.
//   GPU pass timing timestamps around every render pass: per frame list, the top 10 in the log every 10 s and in
//                   diag_gpu_text (the detailed counter).
//   Draw inspector  hide the draws of one pass / one fragment shader (indices of the last frame), hide shaders by key
//                   prefix, draw skipped draws with the debug shaders, decode ASTC on the CPU.
//   NaN guard       NaN that shaders write to float images is stored as 0 (diag/spirv_guard.h); a capture lists
//                   the passes whose targets hold NaN / Inf (passes.txt), so the shader that makes them can be found.
//                   Pixels outside the area a pass's draws covered (viewport and scissor) are counted apart: the pass
//                   did not write them (left from before, or a new image's memory).
// <data> is /data/FFRL00001 on the PS4, $FF_DIAG_DIR (default build/live-linux) on Linux.
//
// Settings keys (settings.h; every one live unless marked):
//   diag_capture_combo   touchpad_r3 | l1_r1_r3 | off          pad shortcut for a capture (press together)   [touchpad_r3]
//   diag_capture_passes  on | off                              pass thumbnails in a capture            [on]
//   diag_capture_data    on | off                              replay data (commands + memory)         [on]
//   diag_profile_seconds 5 | 10 | 20 | 30                      length of a CPU profile                 [10]
//   diag_freeze_report   on | off                              freeze report to hang.log               [on]
//   diag_freeze_seconds  10 | 20 | 30                          seconds without a present               [10]
//   diag_long_wait_ms    off | 500 | 1000 | 2000 | 5000        long-wait log threshold                 [2000]
//   diag_gpu_passes      off | on                              GPU timestamps per render pass          [off]
//   diag_hide_pass       0 .. 999 (0 off)                      hide every draw of pass N of the frame  [0]
//   diag_hide_fs         0 .. 999 (0 off)                      hide the Nth fragment shader of the frame [0]
//   diag_hide_shader     hex key prefixes, comma separated     hide draws whose vs or fs key starts so [""]
//   diag_skip_markers    off | on                              skipped draws drawn by the debug shaders [off]
//   diag_astc            auto | cpu | off                      ASTC path: auto = the GPU's when it samples ASTC (PS4),
//                                                              else decoded on the CPU (Linux); cpu = always decoded on
//                                                              the CPU; off = not decoded where the GPU cannot (reads 0).
//                                                              Textures made after the change (restart: all) [auto]
//   diag_nan_guard       on | off                              NaN written by fragment / compute shaders to float
//                                                              targets becomes 0 (as the Switch's FMZ arithmetic gives):
//                                                              no black blocks that stay in TAA history. Shaders
//                                                              compiled after the change (RESTART for all)   [on]
//   diag_race            off | on                              race check: the uniform buffers each submission's
//                                                              replay reads are compared again when it ends; bytes
//                                                              another thread changed meanwhile are logged ("diag:
//                                                              race:", a summary every 10 s). Costs a copy of them [off]
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "../services_host.h"

// ---- quick-menu actions and text (any thread)
void diag_capture_request(void);            // capture the next frame (gfx builds; the status says why not otherwise)
void diag_profile_start(int seconds);        // a CPU profile of `seconds` (0: diag_profile_seconds)
void diag_freeze_report_now(void);           // a thread report into hang.log now ("Dump threads")
// The last action's result, "" when there is none (e.g. "Capture 3 saved: /data/FFRL00001/diag/capture_003, 212 MiB").
// Shown for 15 s after it changes; diag_status_age_ms tells how old it is.
const char *diag_status(char *buf, size_t n);
uint64_t diag_status_age_ms(void);
int diag_busy(void);                         // 1 while a capture or a profile is in progress
// Value text of a diagnostics row whose meaning depends on the running frame (diag_hide_pass, diag_hide_fs: "Pass
// 23/84: 1280x720 R16G16B16A16F + depth, 37 draws"), else the plain setting value.
void diag_row_value(const char *key, char *buf, size_t n);
// The last frame times in ms, oldest first (at most 240); returns the count. For the frame-time graph.
int diag_frame_times(float *ms, int max);
// GPU pass timing (diag_gpu_passes on): "GPU 7.4 ms: 1. 1.92 pass 31 1280x720 R11G11B10F (88 draws) ..." lines;
// empty with the timing off. 0 lines when nothing is known yet.
int diag_gpu_text(char *buf, size_t n);

// ---- runtime hooks
void diag_init(void);                        // boot.c, after settings_load
void diag_pad(HostPad *pad);                 // services_hid.c, before quickmenu_filter: the capture shortcut
void diag_present(void);                     // every present (gfx/overlay or the back end): watchdog, frame times
void diag_thread_begin(void);                // kernel.c: a guest thread starts running (profiler registration)
void diag_thread_end(void);                  // kernel.c: it ends
void diag_svc(uint32_t imm, uint64_t pc);    // svc.c rt_svc: the calling guest thread's last SVC
// kernel.c block(): a guest wait ended after `ns` (kind: 1 lock, 2 condvar, 3 address, 4 WaitSynchronization).
void diag_wait_done(uint64_t thread_id, int prio, int kind, uint64_t addr, uint64_t key, uint64_t ns, uint64_t lr);

// ---- replay of a capture on Linux (main.c: FF_DIAG_REPLAY=<capture dir>, before the game boots)
int diag_replay_requested(void);
int diag_replay_main(void);                  // exit code

// ---- between diag.c and the graphics side (vk_diag.inc; weak defaults in diag.c without the graphics layer)
int diag_gfx_capture_arm(const char *dir, int index);   // 1 armed; the back end calls diag_capture_done when written
void diag_capture_done(int index, const char *dir, uint64_t bytes, const char *summary);
int diag_gfx_replay(const char *dir);        // 0 on success
int diag_gfx_text(char *buf, size_t n);      // GPU pass lines
void diag_gfx_row(const char *key, char *buf, size_t n);   // live labels of the draw-inspector rows
// The data folder (no trailing slash): /data/FFRL00001, $FF_DIAG_DIR or build/live-linux
const char *diag_data_dir(void);
// Script / pad bit for the capture (FF_INPUT_SCRIPT name CAPTURE, services_host.c); never passed to the game
#define PAD_DIAG_CAPTURE (1ull << 52)

// Settings the graphics side reads per frame (diag.c caches them; any thread)
typedef struct {
    int gpu_passes, skip_markers, capture_passes, capture_data;
    int astc;                  // 0 auto, 1 cpu, 2 off
    int nan_guard;             // shader writes of NaN to float images become 0 (diag/spirv_guard.h)
    int race;                  // uniform data the game rewrites while a submission replays (vk_diag.inc dg_race_*)
    int hide_pass, hide_fs;
    char hide_shader[8][17];   // lower-case hex prefixes
    int nhide_shader;
} DiagCfg;
const DiagCfg *diag_cfg(void);
