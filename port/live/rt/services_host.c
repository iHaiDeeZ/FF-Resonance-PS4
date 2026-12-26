// Portable defaults of the host sinks (services_host.h). Weak, so a platform file or the gfx layer replaces any of
// them by defining the same symbol. Input: player 1 is a docked Pro Controller with nothing pressed (FF_PAD=none
// disconnects it). Audio: a null sink, or with FF_AUDIO=wav one WAV file per stream in FF_AUDIO_DIR (default
// build/live-linux), written through platform.h's file API. Display: no presenter (frames are only counted).
// host_input_script (not weak) overlays FF_INPUT_SCRIPT's scripted presses on any platform's pad.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "rt.h"
#include "services_host.h"

#define WEAK __attribute__((weak))

WEAK void host_input_pad(int index, HostPad *out) {
    static int none = -1;
    if (none < 0) {
        const char *e = plat_getenv("FF_PAD");
        none = e && !strcmp(e, "none");
    }
    memset(out, 0, sizeof *out);
    out->connected = index == 0 && !none;
}

WEAK int host_input_confirm_is_circle(void) { return -1; }

// ---- scripted input (FF_INPUT_SCRIPT), for every platform; see services_host.h for the format.
#define PAD_SHAKE (1ull << 53)
#define PAD_TURN_L (1ull << 54)
#define PAD_TURN_R (1ull << 55)
#define PAD_MOTION (PAD_SHAKE | PAD_TURN_L | PAD_TURN_R)
#define SCRIPT_MAX 512
typedef struct {
    double start, end, period, hold;   // end 0: one press; else a press every period from start to end
    uint64_t buttons;
    int32_t lx, ly, rx, ry;            // stick deflection while held (0: untouched)
    char text[48];
} ScriptPress;

static struct {
    int state;                         // 0 not parsed, 1 ready, -1 none
    int n;
    ScriptPress p[SCRIPT_MAX];
    uint64_t t0;
    int64_t last_edge[SCRIPT_MAX];     // index of the last press logged per entry
} g_script;

__attribute__((constructor)) static void script_clock(void) { g_script.t0 = plat_now_ns(); }

static const struct { const char *name; uint64_t bit; int stick; int32_t x, y; } BUTTON_NAMES[] = {
    {"A", PAD_A, 0, 0, 0}, {"B", PAD_B, 0, 0, 0}, {"X", PAD_X, 0, 0, 0}, {"Y", PAD_Y, 0, 0, 0},
    {"L", PAD_L, 0, 0, 0}, {"R", PAD_R, 0, 0, 0}, {"ZL", PAD_ZL, 0, 0, 0}, {"ZR", PAD_ZR, 0, 0, 0},
    {"PLUS", PAD_PLUS, 0, 0, 0}, {"START", PAD_PLUS, 0, 0, 0}, {"MINUS", PAD_MINUS, 0, 0, 0},
    {"SELECT", PAD_MINUS, 0, 0, 0}, {"LS", PAD_STICK_L, 0, 0, 0}, {"RS", PAD_STICK_R, 0, 0, 0},
    {"UP", PAD_UP, 0, 0, 0}, {"DOWN", PAD_DOWN, 0, 0, 0}, {"LEFT", PAD_LEFT, 0, 0, 0}, {"RIGHT", PAD_RIGHT, 0, 0, 0},
    {"LUP", 0, 1, 0, 32767}, {"LDOWN", 0, 1, 0, -32767}, {"LLEFT", 0, 1, -32767, 0}, {"LRIGHT", 0, 1, 32767, 0},
    {"RUP", 0, 2, 0, 32767}, {"RDOWN", 0, 2, 0, -32767}, {"RLEFT", 0, 2, -32767, 0}, {"RRIGHT", 0, 2, 32767, 0},
    // the quick menu's own controls (quickmenu.c; never passed to the game)
    {"MENU", PAD_MENU_TOGGLE, 0, 0, 0}, {"MENU_UP", PAD_MENU_UP, 0, 0, 0}, {"MENU_DOWN", PAD_MENU_DOWN, 0, 0, 0},
    {"MENU_LEFT", PAD_MENU_LEFT, 0, 0, 0}, {"MENU_RIGHT", PAD_MENU_RIGHT, 0, 0, 0}, {"MENU_OK", PAD_MENU_OK, 0, 0, 0},
    {"MENU_BACK", PAD_MENU_BACK, 0, 0, 0}, {"MENU_L1", PAD_MENU_L1, 0, 0, 0}, {"MENU_R1", PAD_MENU_R1, 0, 0, 0},
    {"SHAKE", PAD_SHAKE, 0, 0, 0}, {"TURNL", PAD_TURN_L, 0, 0, 0}, {"TURNR", PAD_TURN_R, 0, 0, 0},
    {"CAPTURE", 1ull << 52, 0, 0, 0},   // diag: a frame capture (diag/diag.h PAD_DIAG_CAPTURE; never passed to the game)
};

// One entry: "<time>[-<end>/<period>]:<button>[+<button>...][:<hold>]". 0 if it does not parse.
static int script_entry(const char *s, ScriptPress *p) {
    char buf[128], *save = NULL;
    size_t len = strlen(s);
    if (len >= sizeof buf) return 0;
    memcpy(buf, s, len + 1);
    memset(p, 0, sizeof *p);
    snprintf(p->text, sizeof p->text, "%s", s);
    p->hold = 0.15;
    char *when = strtok_r(buf, ":", &save), *what = strtok_r(NULL, ":", &save), *hold = strtok_r(NULL, ":", &save);
    if (!when || !what) return 0;
    char *end;
    p->start = strtod(when, &end);
    if (end == when || p->start < 0) return 0;
    if (*end == '-') {
        char *e2;
        p->end = strtod(end + 1, &e2);
        if (e2 == end + 1 || *e2 != '/' || p->end < p->start) return 0;
        p->period = strtod(e2 + 1, &end);
        if (end == e2 + 1 || p->period <= 0) return 0;
    }
    if (*end) return 0;
    if (hold) {
        p->hold = strtod(hold, &end);
        if (end == hold || *end || p->hold <= 0) return 0;
    }
    char *save2 = NULL;
    for (char *b = strtok_r(what, "+", &save2); b; b = strtok_r(NULL, "+", &save2)) {
        unsigned i;
        for (i = 0; i < sizeof BUTTON_NAMES / sizeof *BUTTON_NAMES; i++)
            if (!strcasecmp(b, BUTTON_NAMES[i].name)) break;
        if (i == sizeof BUTTON_NAMES / sizeof *BUTTON_NAMES) return 0;
        p->buttons |= BUTTON_NAMES[i].bit;
        if (BUTTON_NAMES[i].stick == 1) { if (BUTTON_NAMES[i].x) p->lx = BUTTON_NAMES[i].x; else p->ly = BUTTON_NAMES[i].y; }
        if (BUTTON_NAMES[i].stick == 2) { if (BUTTON_NAMES[i].x) p->rx = BUTTON_NAMES[i].x; else p->ry = BUTTON_NAMES[i].y; }
    }
    return 1;
}

static void script_parse(char *text, const char *from) {
    char *line = text;
    while (line && *line) {
        char *next = line + strcspn(line, ",;\n\r");
        int sep = *next;
        *next = 0;
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;   // a comment runs to the end of its line
        char *a = line;
        while (*a == ' ' || *a == '\t') a++;
        char *z = a + strlen(a);
        while (z > a && (z[-1] == ' ' || z[-1] == '\t')) *--z = 0;
        if (*a) {
            if (g_script.n == SCRIPT_MAX) rt_log("input: script %s: more than %d entries, rest ignored", from, SCRIPT_MAX);
            else if (script_entry(a, &g_script.p[g_script.n])) g_script.n++;
            else rt_log("input: script %s: cannot parse \"%s\" (want time[-end/period]:BUTTON[+BUTTON]:hold)", from, a);
        }
        if (hash && sep && sep != '\n' && sep != '\r') {   // skip the rest of a commented line
            next = next + 1 + strcspn(next + 1, "\n\r");
            sep = *next;
        }
        line = sep ? next + 1 : NULL;
    }
}

static void script_load(void) {
    const char *s = plat_getenv("FF_INPUT_SCRIPT");
    g_script.state = -1;
    if (!s || !*s) return;
    const char *path = s[0] == '@' ? s + 1 : plat_exists(s) == 1 ? s : NULL;
    char *text = NULL;
    if (path) {
        PlatFile *f = plat_open(path, 0);
        int64_t size = f ? plat_file_size(f) : -1;
        if (size < 0 || size > (1 << 20) || !(text = calloc(1, (size_t)size + 1)) ||
            plat_pread(f, text, (uint64_t)size, 0) != size) {
            rt_log("input: cannot read the script file %s", path);
            free(text);
            if (f) plat_close(f);
            return;
        }
        plat_close(f);
    } else {
        text = strdup(s);
        if (!text) return;
    }
    script_parse(text, path ? path : "FF_INPUT_SCRIPT");
    free(text);
    for (int i = 0; i < g_script.n; i++) g_script.last_edge[i] = -1;
    g_script.state = g_script.n ? 1 : -1;
    rt_log("input: script of %d entries from %s (times in seconds since start)", g_script.n,
           path ? path : "FF_INPUT_SCRIPT");
}

void host_input_script(int index, HostPad *pad) {
    if (index != 0 || g_script.state < 0) return;
    if (!g_script.state) {   // the hid sampling thread is the only caller
        script_load();
        if (g_script.state < 0) return;
    }
    double t = (plat_now_ns() - g_script.t0) / 1e9;
    uint64_t moves = 0;   // the motion the script has, now or at another time
    for (int i = 0; i < g_script.n; i++) {
        ScriptPress *p = &g_script.p[i];
        moves |= p->buttons & PAD_MOTION;
        if (t < p->start) continue;
        int64_t k = 0;
        double from = p->start;
        if (p->end > 0) {
            if (t > p->end + p->hold) continue;
            k = (int64_t)((t - p->start) / p->period);
            from = p->start + k * p->period;
            if (from > p->end) continue;
        }
        if (t >= from + p->hold) continue;
        pad->buttons |= p->buttons;
        if (p->lx) pad->lx = p->lx;
        if (p->ly) pad->ly = p->ly;
        if (p->rx) pad->rx = p->rx;
        if (p->ry) pad->ry = p->ry;
        if (__atomic_exchange_n(&g_script.last_edge[i], k, __ATOMIC_RELAXED) != k)
            rt_log("input: script press \"%s\" at %.2f s", p->text, t);
    }
    if (moves) {   // lying flat, shaken five times a second with 3 g and half a turn a second, or turned by 45 degrees a second
        const float s = pad->buttons & PAD_SHAKE ? sinf((float)(t * 5 - floor(t * 5)) * 6.2831853f) : 0;
        pad->moves = 1;
        pad->acc[0] = 0, pad->acc[1] = -1.5f * s, pad->acc[2] = -1 + 3 * s;
        pad->gyro[0] = .5f * s, pad->gyro[1] = 0;
        pad->gyro[2] = pad->buttons & PAD_TURN_L ? .125f : pad->buttons & PAD_TURN_R ? -.125f : 0;
        pad->buttons &= ~PAD_MOTION;
    }
}

struct HostAudio {
    PlatFile *f;
    uint32_t rate, channels;
    uint64_t frames;
    double sum_sq, win_sq;   // sums of squared samples (normalized): whole stream, current 10 s window
    uint64_t win_frames, nonzero;
    int32_t peak;
    char path[256];
};

static void wav_header(HostAudio *a) {
    uint32_t data = (uint32_t)(a->frames * a->channels * 2);
    uint8_t h[44];
    uint32_t v;
    uint16_t s;
    memcpy(h, "RIFF", 4);
    v = 36 + data; memcpy(h + 4, &v, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    v = 16; memcpy(h + 16, &v, 4);
    s = 1; memcpy(h + 20, &s, 2);                     // PCM
    s = (uint16_t)a->channels; memcpy(h + 22, &s, 2);
    memcpy(h + 24, &a->rate, 4);
    v = a->rate * a->channels * 2; memcpy(h + 28, &v, 4);
    s = (uint16_t)(a->channels * 2); memcpy(h + 32, &s, 2);
    s = 16; memcpy(h + 34, &s, 2);
    memcpy(h + 36, "data", 4);
    memcpy(h + 40, &data, 4);
    plat_pwrite(a->f, h, sizeof h, 0);
}

// FF_AUDIO_WAV=path: the first stream goes to path, later ones to path with _2, _3, ... before ".wav".
// FF_AUDIO=wav: audio_<who>_<n>.wav per stream in FF_AUDIO_DIR (default build/live-linux).
WEAK HostAudio *host_audio_open(const char *who, uint32_t rate, uint32_t channels) {
    const char *mode = plat_getenv("FF_AUDIO"), *wav = plat_getenv("FF_AUDIO_WAV");
    if ((!wav || !*wav) && (!mode || strcmp(mode, "wav"))) return NULL;
    static int serial;
    int n = __atomic_add_fetch(&serial, 1, __ATOMIC_RELAXED);
    HostAudio *a = calloc(1, sizeof *a);
    if (!a) return NULL;
    if (wav && *wav) {
        size_t len = strlen(wav);
        int ext = len > 4 && !strcasecmp(wav + len - 4, ".wav");
        if (n == 1) snprintf(a->path, sizeof a->path, "%s", wav);
        else snprintf(a->path, sizeof a->path, "%.*s_%d.wav", (int)(ext ? len - 4 : len), wav, n);
    } else {
        const char *dir = plat_getenv("FF_AUDIO_DIR");
        if (!dir || !*dir) dir = "build/live-linux";
        snprintf(a->path, sizeof a->path, "%s/audio_%s_%d.wav", dir, who, n);
    }
    plat_remove(a->path);
    a->f = plat_open(a->path, 1);
    if (!a->f) {
        rt_log("audio: cannot create %s", a->path);
        free(a);
        return NULL;
    }
    a->rate = rate;
    a->channels = channels;
    wav_header(a);
    rt_log("audio: %s -> %s (%u Hz, %u channels)", who, a->path, rate, channels);
    return a;
}

WEAK void host_audio_write(HostAudio *a, const int16_t *pcm, uint32_t frames) {
    if (!a || !frames) return;
    plat_pwrite(a->f, pcm, (uint64_t)frames * a->channels * 2, 44 + a->frames * a->channels * 2);
    a->frames += frames;
    wav_header(a);   // sizes always current: the file stays playable however the run ends
    // level meter: one log line per 10 s of audio, so a run shows whether the game makes sound
    for (uint64_t i = 0; i < (uint64_t)frames * a->channels; i++) {
        int32_t v = pcm[i], m = v < 0 ? -v : v;
        double x = v / 32768.0;
        a->win_sq += x * x;
        a->nonzero += v != 0;
        if (m > a->peak) a->peak = m;
    }
    a->win_frames += frames;
    if (a->win_frames >= 10ull * a->rate) {
        double rms = sqrt(a->win_sq / ((double)a->win_frames * a->channels));
        a->sum_sq += a->win_sq;
        rt_log("audio: %s %.1f s written; last 10 s rms %.4f (%.1f dBFS), peak %d, %llu non-zero samples so far",
               a->path, (double)a->frames / a->rate, rms, rms > 0 ? 20 * log10(rms) : -999.0, a->peak,
               (unsigned long long)a->nonzero);
        a->win_sq = 0;
        a->win_frames = 0;
    }
}

WEAK void host_audio_close(HostAudio *a) {
    if (!a) return;
    wav_header(a);
    plat_close(a->f);
    double sum = a->sum_sq + a->win_sq, rms = a->frames ? sqrt(sum / ((double)a->frames * a->channels)) : 0;
    rt_log("audio: %s closed after %.2f s, rms %.4f, peak %d", a->path, (double)a->frames / a->rate, rms, a->peak);
    free(a);
}

WEAK void host_present(const HostFrame *f) { (void)f; }
