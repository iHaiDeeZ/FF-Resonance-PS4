// Frame-time instrumentation of the live runtime (perf_stats.c): counters the Vulkan back end bumps (under its lock),
// per-second / per-10-second log lines and the text the quick menu's overlay shows.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t recycled, over40, over50, sprite_seen, sprite_kept;
    uint64_t frames;                      // presents
    uint64_t submits;                     // nvnQueueSubmitCommands replays (be_submit)
    uint64_t gpu_runs;                    // vkQueueSubmit + wait of the replay (cb_run): submissions to the GPU
    uint64_t replay_ns;                   // inside be_submit minus GPU waits: our CPU time replaying
    uint64_t gpu_wait_ns;                 // waiting for the replay's submissions (the GPU's time with the sync design)
    uint64_t gpu_ns;                      // GPU time of the submissions by timestamps (0 when the device has none)
    uint64_t present_ns;                  // inside be_present minus GPU waits (the window copy, frame dumps)
    uint64_t draws, dispatches, clears, copies;
    uint64_t empty_draws, clipped_draws, index_hits, box_tests, box_saved, bad_views, view_hits, bank_fast, rb_saved, cpu_submits, batched, pipeline_ns, pipeline_new;
    uint64_t pipe_binds, dsets, desc_writes;
    uint64_t staged_bytes;                // guest bytes copied into staging (vertices, indices, uniforms, storage)
    uint64_t readback_bytes;              // GPU results copied back into guest memory
    uint64_t upload_bytes;                // texture uploads (deswizzled guest storage)
    uint64_t write_flushes;               // submissions ended early because a shader wrote guest storage
    uint64_t hazard_syncs;                // submissions ended early for a CPU access to a range pending GPU work
    uint64_t occ_queries;                 // occlusion queries recorded
    uint64_t reused_bytes;                // staging reused within a run (FF_GFX_STAGE_REUSE)
    uint64_t copy_job_bytes, copy_jobs, copy_wait_ns;   // staging copies and readbacks queued for the copy workers
                                          // (gfx_copy_threads); the replay thread's time finishing them at a submission
    uint64_t rec_busy_ns, rec_wait_ns, rec_wakes;   // the recording thread (vk_record.h): its time, the replay thread's
                                          // waits for it, and how often it had to be woken
    uint64_t index_scans;                 // index ranges read for the vertex range of a draw
    uint64_t forwards;                    // bindings served from staging a shader wrote earlier in the run (FF_GFX_FORWARD)
    uint64_t pipeline_bg, pipeline_bg_ns; // pipelines the builder threads made, their time (pipeline_ns: the replay thread's own builds and waits)
    uint64_t pipeline_skips;              // draws left out because their pipeline was still being built
} PerfCounters;
extern PerfCounters ff_perf;

void perf_frame(void);                    // a present (be_present): starts the stats thread at the first
void perf_note_submit_thread(void);       // the calling guest thread submits (be_submit)
void perf_note_game_thread(void);         // the calling guest thread starts NVN: UE's game thread
void perf_note_present_thread(void);      // the calling guest thread presents
// The overlay's lines (FPS, frame ms, game / render thread CPU ms, GPU ms, draws), '\n' separated
void perf_stats_text(char *buf, size_t n);
// The game's present size (render_mode / FSR: the size of the texture it presents)
void perf_present_size(uint32_t w, uint32_t h);
void perf_get_present_size(uint32_t *w, uint32_t *h);
