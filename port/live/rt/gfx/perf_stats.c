// Frame-time instrumentation (perf_stats.h). Where a frame's time goes, measured on the console:
//   - guest threads: each one's busy time (its CPU time, sampled by the thread at each SVC and submission, kernel.c
//     kern_cpu_sample; where there is no thread CPU clock, wall time minus the time it spent blocked in kernel waits
//     and sleeps, which also counts host-side waits such as the GPU's as busy): the thread that submits and presents
//     (UE's render / RHI thread), the busiest other one (UE's game thread: the guest main thread only waits) and the
//     next busiest;
//   - the Vulkan back end: our CPU time replaying NVN command buffers (replay), the time waiting for the GPU (each
//     submission is waited for before QueueSubmitCommands returns, so it is the GPU's time plus submission latency),
//     the GPU's own time by timestamps, presents;
//   - work per frame: draws, dispatches, submissions to the GPU and why they ended early (storage written by shaders,
//     CPU/GPU hazards), pipeline binds, descriptor sets, bytes staged / read back / uploaded, SVCs.
// A line every second ("perf:") and every 10 s ("perf10:") in the log (perf_log: 0 none, 1 the 10 s line, 2 both,
// default 2), and perf_stats_text for the quick menu's overlay (the last second).
#include <stdio.h>
#include <string.h>

#include "ff_cfg.h"
#include "host.h"
#include "perf_stats.h"
#include "rt.h"

PerfCounters ff_perf;
uint64_t rt_svc_count(void);
__attribute__((weak)) int gfx_replay_async(void);   // 1: replay, GPU waits and presents run on the replay thread

static uint64_t g_submit_tid, g_present_tid, g_game_tid;
static uint32_t g_pw, g_ph;
static PlatMutex g_text_lock = PLAT_MUTEX_INIT;
static char g_text[512];

void perf_note_submit_thread(void) {
    kern_cpu_sample();
    uint64_t id = kern_thread_id();
    if (id) __atomic_store_n(&g_submit_tid, id, __ATOMIC_RELAXED);
}
void perf_note_game_thread(void) { __atomic_store_n(&g_game_tid, kern_thread_id(), __ATOMIC_RELAXED); }
void perf_note_present_thread(void) {
    kern_cpu_sample();
    uint64_t id = kern_thread_id();
    if (id) __atomic_store_n(&g_present_tid, id, __ATOMIC_RELAXED);
}
void perf_present_size(uint32_t w, uint32_t h) { g_pw = w, g_ph = h; }
void perf_get_present_size(uint32_t *w, uint32_t *h) { *w = g_pw, *h = g_ph; }

void perf_stats_text(char *buf, size_t n) {
    if (!n) return;
    plat_mutex_lock(&g_text_lock);
    snprintf(buf, n, "%s", g_text[0] ? g_text : "FPS --");
    plat_mutex_unlock(&g_text_lock);
}

// ---- one interval's numbers
#define MAXT 256
typedef struct {
    double secs;
    PerfCounters d;          // counter deltas
    uint64_t svcs;
    uint64_t main_busy, sub_busy, pre_busy, all_busy;   // ns over the interval
    struct { uint64_t id, busy; int prio; } top[4];
    int ntop;
} Span;

typedef struct { uint64_t id, wait, cpu; } Prev;
typedef struct { Prev p[MAXT]; int n; } PrevSet;   // each thread's values at the start of an interval

static const Prev *prev_of(const PrevSet *ps, uint64_t id) {
    for (int i = 0; i < ps->n; i++)
        if (ps->p[i].id == id) return &ps->p[i];
    return NULL;
}

static void take(Span *s, PrevSet *ps, uint64_t t_prev, uint64_t now, const PerfCounters *a, const PerfCounters *b) {
    memset(s, 0, sizeof *s);
    s->secs = (double)(now - t_prev) / 1e9;
    const uint64_t *pa = (const uint64_t *)a, *pb = (const uint64_t *)b;
    uint64_t *pd = (uint64_t *)&s->d;
    for (size_t i = 0; i < sizeof(PerfCounters) / 8; i++) pd[i] = pb[i] - pa[i];
    static KernThreadTime tt[MAXT];
    int n = kern_thread_times(tt, MAXT);
    uint64_t sub = __atomic_load_n(&g_submit_tid, __ATOMIC_RELAXED), pre = __atomic_load_n(&g_present_tid, __ATOMIC_RELAXED);
    Prev next[MAXT];
    int cpu = kern_cpu_clock() > 0;
    for (int i = 0; i < n; i++) {
        const Prev *pv = prev_of(ps, tt[i].id);
        uint64_t busy;
        if (cpu) {   // CPU time; a thread that has not sampled since keeps its last value (its time shows later)
            uint64_t c0 = pv ? pv->cpu : 0;
            busy = tt[i].cpu_ns > c0 ? tt[i].cpu_ns - c0 : 0;
        } else {
            uint64_t from = pv ? t_prev : (tt[i].born_ns > t_prev ? tt[i].born_ns : t_prev);
            uint64_t span = now > from ? now - from : 0, waited = tt[i].wait_ns - (pv ? pv->wait : 0);
            busy = span > waited ? span - waited : 0;
        }
        next[i] = (Prev){tt[i].id, tt[i].wait_ns, tt[i].cpu_ns > (pv ? pv->cpu : 0) ? tt[i].cpu_ns : (pv ? pv->cpu : 0)};
        s->all_busy += busy;
        if (tt[i].is_main) s->main_busy = busy;
        if (tt[i].id == sub) s->sub_busy = busy;
        if (tt[i].id == pre) s->pre_busy = busy;
        if (tt[i].id == sub || tt[i].id == pre) continue;
        // the four busiest others, by insertion
        int k = s->ntop;
        if (k == 4) {
            if (s->top[3].busy >= busy) continue;
            k = 3;
        } else s->ntop++;
        for (; k > 0 && s->top[k - 1].busy < busy; k--) s->top[k] = s->top[k - 1];
        s->top[k].id = tt[i].id, s->top[k].busy = busy, s->top[k].prio = tt[i].prio;
    }
    memcpy(ps->p, next, sizeof *next * (size_t)n);
    ps->n = n;
}

static uint64_t longest_ns;

// "gap:" lines: what happened in a frame of GAP_MS and more (loading at the start and end of battles, area changes,
// pipelines made on the spot): the game thread's work and its longest wait, the RomFS, the replay thread, the busiest
// guest threads. The values at the last present are kept; at most GAP_LINES lines in 10 s.
#define GAP_MS 100
#define GAP_LINES 12
typedef struct { uint64_t t; PerfCounters c; FsStats fs; uint64_t pages, page_ns; KernThreadTime th[MAXT]; int nth; } GapSnap;
static void gap_note(uint64_t now) {
    static GapSnap s[2];
    static int k, left;
    static uint64_t window, dropped;
    GapSnap *a = &s[k], *b = &s[k ^= 1];
    b->t = now, b->nth = kern_thread_times(b->th, MAXT);
    fs_romfs_stats(&b->fs);
    plat_backed_stats(&b->pages, &b->page_ns);
    memcpy(&b->c, &ff_perf, sizeof b->c);
    int slow = a->t && now - a->t >= GAP_MS * 1000000ull;
    if (slow && now - window >= 10000000000ull) {
        if (dropped) rt_log("gap: %llu more gaps of %d ms and more without a line", (unsigned long long)dropped, GAP_MS);
        window = now, left = GAP_LINES, dropped = 0;
    }
    if (slow && !left) dropped++;
    if (slow && left) {
        left--;
        struct { uint64_t id, busy; } top[5] = {{0}};
        uint64_t sub = __atomic_load_n(&g_submit_tid, __ATOMIC_RELAXED);
        for (int i = 0; i < b->nth; i++) {
            uint64_t c0 = 0;
            for (int j = 0; j < a->nth; j++)
                if (a->th[j].id == b->th[i].id) c0 = a->th[j].cpu_ns;
            uint64_t busy = b->th[i].cpu_ns > c0 ? b->th[i].cpu_ns - c0 : 0, id = b->th[i].id;
            for (int j = 0; j < 5; j++)
                if (busy > top[j].busy) {
                    uint64_t ti = top[j].id, tb = top[j].busy;
                    top[j].id = id, top[j].busy = busy, id = ti, busy = tb;
                }
        }
        char who[160], wait[256];
        int n = 0;
        who[0] = 0;
        for (int i = 0; i < 5 && top[i].busy >= 1000000; i++)
            n += snprintf(who + n, sizeof who - (size_t)n, " #%llx%s %.0f", (unsigned long long)top[i].id,
                          top[i].id == sub ? " (render)" : "", top[i].busy / 1e6);
        kern_long_wait(__atomic_load_n(&g_game_tid, __ATOMIC_RELAXED), wait, sizeof wait);
        const PerfCounters *p = &a->c, *q = &b->c;
        rt_log("gap: %.0f ms to present %llu | busy ms:%s | the game thread's longest wait: %s | RomFS %llu reads, %.1f MiB, "
               "%.0f ms; disk %llu reads, %.1f MiB, %.0f ms | %llu new pages %.0f ms | replay %.0f ms, GPU wait %.0f, %llu pipelines %.0f ms | %.1f MiB "
               "staged, %.1f uploaded", (now - a->t) / 1e6, (unsigned long long)q->frames, who, wait[0] ? wait : "none",
               (unsigned long long)(b->fs.reads - a->fs.reads), (b->fs.bytes - a->fs.bytes) / 1048576.0,
               (b->fs.ns - a->fs.ns) / 1e6, (unsigned long long)(b->fs.disk - a->fs.disk),
               (b->fs.disk_bytes - a->fs.disk_bytes) / 1048576.0, (b->fs.disk_ns - a->fs.disk_ns) / 1e6,
               (unsigned long long)(b->pages - a->pages), (b->page_ns - a->page_ns) / 1e6,
               (q->replay_ns - p->replay_ns) / 1e6, (q->gpu_wait_ns - p->gpu_wait_ns) / 1e6,
               (unsigned long long)(q->pipeline_new - p->pipeline_new), (q->pipeline_ns - p->pipeline_ns) / 1e6,
               (q->staged_bytes - p->staged_bytes) / 1048576.0, (q->upload_bytes - p->upload_bytes) / 1048576.0);
    }
    kern_long_waits_reset();
}
static void line(const Span *s, const char *tag, int threads) {
    double f = s->d.frames ? (double)s->d.frames : 1.0, ms = 1e-6 / f;
    double fps = s->d.frames / (s->secs > 0 ? s->secs : 1), frame_ms = s->d.frames ? s->secs * 1000.0 / f : 0;
    double rep = s->d.replay_ns * ms, wait = s->d.gpu_wait_ns * ms, pres = s->d.present_ns * ms;
    // render thread = its guest code + our replay + presents (+ the GPU waits where busy is wall time minus waits)
    double sub = s->sub_busy * ms, guest_r = gfx_replay_async && gfx_replay_async() ? sub : sub - rep - pres - (kern_cpu_clock() > 0 ? 0 : wait);
    if (guest_r < 0) guest_r = 0;
    if (!threads) {   // the compact line every second (ms per frame)
        rt_log("%s: %.1f fps %.1f ms | game %.1f | render %.1f = guest %.1f + replay %.1f + present %.1f, GPU wait %.1f, "
               "GPU %.1f | %.0f draws %.0f disp %.1f subs %.1f hz %.0f fwd | %.1f MiB staged %.1f reused | %.0f svc",
               tag, fps, frame_ms, (s->ntop ? s->top[0].busy : 0) * ms, sub, guest_r, rep, pres, wait, s->d.gpu_ns * ms,
               s->d.draws / f, s->d.dispatches / f, s->d.gpu_runs / f, s->d.hazard_syncs / f, s->d.forwards / f,
               s->d.staged_bytes / f / 1048576.0, s->d.reused_bytes / f / 1048576.0, s->svcs / f);
        return;
    }
    char gpu[48] = "";
    if (s->d.gpu_ns) snprintf(gpu, sizeof gpu, ", GPU %.1f ms by timestamps", s->d.gpu_ns * ms);
    rt_log("%s: %.1f fps, %.1f ms/frame | game thread (#%llx, the busiest other) %.1f ms busy | render thread %.1f ms busy (guest %.1f, replay %.1f, "
           "GPU wait %.1f, present %.1f)%s | per frame: %.0f draws, %.0f dispatches, %.1f submissions to the GPU (%.1f "
           "for shader storage writes, %.1f hazards; %.0f bindings forwarded), %.0f pipeline binds, %.0f descriptor sets, %.2f MiB staged (%.2f MiB reused), %.2f "
           "MiB read back, %.2f MiB uploaded, %.0f occlusion queries, %.0f SVCs; all guest "
           "threads %.2f cores busy (%s) | avoided %.1f empty, %.1f clipped draws | %.1f index hits, %.1f/%.1f boxes predicted, %.1f incompatible views, %.0f view hits, %.0f bank hits, %.2f MiB readback saved, %.1f CPU-only submissions, %.1f draws merged | %.1f/%.1f smoke instances retained | interval: %llu pipelines built in %.1f ms, %llu in the background (%.1f ms; %llu draws left out meanwhile), %.0f sets recycled/frame, %llu gaps >40ms (%llu >50ms), worst %.1f ms",
           tag, fps, frame_ms, (unsigned long long)(s->ntop ? s->top[0].id : 0), (s->ntop ? s->top[0].busy : 0) * ms, sub, guest_r, rep, wait, pres, gpu, s->d.draws / f, s->d.dispatches / f,
           s->d.gpu_runs / f, s->d.write_flushes / f, s->d.hazard_syncs / f, s->d.forwards / f, s->d.pipe_binds / f, s->d.dsets / f,
           s->d.staged_bytes / f / 1048576.0, s->d.reused_bytes / f / 1048576.0, s->d.readback_bytes / f / 1048576.0, s->d.upload_bytes / f / 1048576.0,
           s->d.occ_queries / f, s->svcs / f, s->all_busy / 1e9 / (s->secs > 0 ? s->secs : 1),
           kern_cpu_clock() > 0 ? "CPU time" : "wall time minus waits", s->d.empty_draws / f, s->d.clipped_draws / f,
           s->d.index_hits / f, s->d.box_saved / f, s->d.box_tests / f, s->d.bad_views / f, s->d.view_hits / f, s->d.bank_fast / f, s->d.rb_saved / f / 1048576.0, s->d.cpu_submits / f, s->d.batched / f,
           s->d.sprite_kept / f, s->d.sprite_seen / f,
           (unsigned long long)s->d.pipeline_new, s->d.pipeline_ns / 1e6, (unsigned long long)s->d.pipeline_bg,
           s->d.pipeline_bg_ns / 1e6, (unsigned long long)s->d.pipeline_skips, s->d.recycled / f,
           (unsigned long long)s->d.over40, (unsigned long long)s->d.over50,
           __atomic_exchange_n(&longest_ns, 0, __ATOMIC_RELAXED) / 1e6);
    rt_log("%s: copies queued for the copy threads: %.2f MiB in %.0f parts a frame, the replay thread finished them in %.2f ms; "
           "%.0f index ranges read | recording thread %.1f ms busy, waited for %.2f ms, woken %.1f times", tag, s->d.copy_job_bytes / f / 1048576.0, s->d.copy_jobs / f, s->d.copy_wait_ns * ms,
           s->d.index_scans / f, s->d.rec_busy_ns * ms, s->d.rec_wait_ns * ms, s->d.rec_wakes / f);
    {
        char b[256];
        int n = 0;
        for (int i = 0; i < s->ntop; i++)
            n += snprintf(b + n, sizeof b - (size_t)n, " #%llx (prio %d) %.0f%%", (unsigned long long)s->top[i].id,
                          s->top[i].prio, s->top[i].busy / 1e7 / (s->secs > 0 ? s->secs : 1));
        rt_log("%s: busiest guest threads besides the render thread:%s; main thread %.0f%%, render thread #%llx %.0f%%",
               tag, n ? b : " none", s->main_busy / 1e7 / (s->secs > 0 ? s->secs : 1), (unsigned long long)g_submit_tid,
               s->sub_busy / 1e7 / (s->secs > 0 ? s->secs : 1));
    }
}

static void text(const Span *s) {
    double f = s->d.frames ? (double)s->d.frames : 1.0, ms = 1e-6 / f;
    double fps = s->d.frames / (s->secs > 0 ? s->secs : 1);
    char b[512];
    int n = snprintf(b, sizeof b, "FPS %.1f  frame %.1f ms\nGame %.1f ms  Render %.1f ms\n", fps,
                     s->d.frames ? s->secs * 1000.0 / f : 0.0, (s->ntop ? s->top[0].busy : 0) * ms, s->sub_busy * ms);
    if (s->d.gpu_ns) n += snprintf(b + n, sizeof b - (size_t)n, "GPU %.1f ms  wait %.1f  replay %.1f\n", s->d.gpu_ns * ms,
                                   s->d.gpu_wait_ns * ms, s->d.replay_ns * ms);
    else n += snprintf(b + n, sizeof b - (size_t)n, "GPU wait %.1f ms  replay %.1f\n", s->d.gpu_wait_ns * ms, s->d.replay_ns * ms);
    n += snprintf(b + n, sizeof b - (size_t)n, "Draws %.0f  Disp %.0f  Subs %.0f", s->d.draws / f, s->d.dispatches / f,
                  s->d.gpu_runs / f);
    if (g_pw) snprintf(b + n, sizeof b - (size_t)n, "\nRender %ux%u", g_pw, g_ph);
    plat_mutex_lock(&g_text_lock);
    memcpy(g_text, b, sizeof g_text);
    plat_mutex_unlock(&g_text_lock);
}

// Every 10 s: who holds memory (the 01.14 / 01.15 consoles stopped with the GPU out of direct memory).
__attribute__((weak)) void vk_mem_text(char *buf, size_t n) { snprintf(buf, n, "no Vulkan back end"); }
__attribute__((weak)) void plat_mem_text(char *buf, size_t n) { if (n) buf[0] = 0; }
__attribute__((weak)) void fs_cache_text(char *buf, size_t n) { if (n) buf[0] = 0; }
__attribute__((weak)) void vk_big_text(char *buf, size_t n) { if (n) buf[0] = 0; }
__attribute__((weak)) void vk_pipe_text(char *buf, size_t n) { if (n) buf[0] = 0; }   // pipelines made ahead of their draws
__attribute__((weak)) void plat_housekeep(void) {}   // every 5 s (the PS4: empty overflow heaps go back)
static void mem_line(void) {
    char a[1152], b[640], c[160];
    vk_mem_text(a, sizeof a);
    plat_mem_text(b, sizeof b);
    fs_cache_text(c, sizeof c);
    rt_log("mem: %s%s%s%s%s", a, b[0] ? "; " : "", b, c[0] ? "; " : "", c);
    vk_big_text(a, sizeof a);
    if (a[0]) rt_log("mem: ranges of 1 MiB and more staged in the last 10 s: %s", a);
    vk_pipe_text(a, sizeof a);
    if (a[0]) rt_log("pipes: %s", a);
}

static void stats_thread(void *arg) {
    (void)arg;
    plat_thread_name("perf-stats");
    PerfCounters c1, c10;
    uint64_t t1 = plat_now_ns(), t10 = t1, svc1 = rt_svc_count(), svc10 = svc1;
    memcpy(&c1, &ff_perf, sizeof c1);
    c10 = c1;
    Span s, s10;
    static PrevSet p1, p10;
    take(&s, &p1, t1, t1, &c1, &c1);   // (the threads' first values)
    take(&s10, &p10, t1, t1, &c1, &c1);
    for (int k = 1;; k++) {
        plat_sleep_ns(1000000000ull);
        if (k % 5 == 0) plat_housekeep();
        int lvl = ff_cfg_int("perf_log", 2);
        uint64_t now = plat_now_ns(), svc = rt_svc_count();
        PerfCounters c;
        memcpy(&c, &ff_perf, sizeof c);
        take(&s, &p1, t1, now, &c1, &c);
        s.svcs = svc - svc1;
        text(&s);
        if (lvl >= 2) line(&s, "perf", 0);
        t1 = now, c1 = c, svc1 = svc;
        if (k % 10 == 0) {
            take(&s10, &p10, t10, now, &c10, &c);
            s10.svcs = svc - svc10;
            if (lvl >= 1) line(&s10, "perf10", 1);
            if (lvl >= 1) mem_line();
            t10 = now, c10 = c, svc10 = svc;
        }
    }
}

void perf_frame(void) {
    static uint64_t prev;
    uint64_t now = plat_now_ns(), before = __atomic_exchange_n(&prev, now, __ATOMIC_RELAXED);
    if (before && now > before) {
        uint64_t gap = now - before, peak = __atomic_load_n(&longest_ns, __ATOMIC_RELAXED);
        if (gap > 40000000) __atomic_fetch_add(&ff_perf.over40, 1, __ATOMIC_RELAXED);
        if (gap > 50000000) __atomic_fetch_add(&ff_perf.over50, 1, __ATOMIC_RELAXED);
        while (gap > peak && !__atomic_compare_exchange_n(&longest_ns, &peak, gap, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    }
    __atomic_fetch_add(&ff_perf.frames, 1, __ATOMIC_RELAXED);
    gap_note(now);
    static int started;
    if (!__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) {
        if (!plat_thread_start(stats_thread, NULL, "perf-stats", 1 << 20)) rt_log("perf: cannot start the stats thread");
    }
}
