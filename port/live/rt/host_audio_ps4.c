// PS4 audio sink (services_host.h host_audio_*): each stream the game opens (audout) gets a sceAudioOut port, 48 kHz
// stereo S16 in 256-frame grains, fed by its own output thread from a ring buffer. host_audio_write (the audout
// stream thread, every 5 ms, under the stream's lock) only copies into the ring, downmixing 5.1 to stereo, and never
// blocks; the output thread blocks in sceAudioOutOutput, which paces it at the hardware rate, and plays silence when
// the ring runs dry. Replaces the weak defaults in services_host.c.
//
// FF_AUDIO=off: no output (the game's streams still run on their own clock). FF_AUDIO_LATENCY_MS (default 60): the
// ring fill the writer keeps at most; older frames are dropped past it, so drift between the 5 ms writer clock and the
// audio hardware never builds latency up.
// Libraries: libSceAudioOut (and libkernel for the thread priority).
// Compiled only by the PS4 build (FreeBSD target); empty on the Linux host, whose build takes every *.c.
#if defined(__PS4__) || defined(__ORBIS__) || defined(__FreeBSD__)
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"
#include "services_host.h"

// ---- libSceAudioOut (OpenOrbis orbis/AudioOut.h), libkernel (orbis/libkernel.h)
int32_t sceAudioOutInit(void);
int32_t sceAudioOutOpen(int32_t user, int32_t type, int32_t index, uint32_t len, uint32_t freq, uint32_t param);
int32_t sceAudioOutOutput(int32_t handle, const void *p);
int32_t sceAudioOutClose(int32_t handle);
typedef struct pthread *ScePthread;
ScePthread scePthreadSelf(void);
int32_t scePthreadSetprio(ScePthread thread, int prio);

#define AO_USER_SYSTEM 0xff          // SCE_USER_SERVICE_USER_ID_SYSTEM
#define AO_PORT_MAIN 0
#define AO_FORMAT_S16_STEREO 1
#define GRAIN 256                    // frames per sceAudioOutOutput
#define RING_FRAMES 16384            // power of two; 341 ms at 48 kHz
#define AUDIO_THREAD_PRIO 300        // 256 highest .. 767 lowest; game threads default to 700

struct HostAudio {
    int32_t port;
    uint32_t rate, channels;
    int16_t ring[RING_FRAMES * 2];   // stereo
    uint64_t wpos, rpos;             // frames; written by the writer and the output thread respectively
    uint64_t max_fill, dropped, underruns, grains;
    int running;
    PlatThread *thread;
    char who[32];
};

static int16_t clamp16(int32_t v) { return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }

static void out_thread(void *p) {
    HostAudio *a = p;
    plat_thread_name("audio out");
    scePthreadSetprio(scePthreadSelf(), AUDIO_THREAD_PRIO);
    int16_t grain[GRAIN * 2];
    while (__atomic_load_n(&a->running, __ATOMIC_ACQUIRE)) {
        uint64_t r = a->rpos, w = __atomic_load_n(&a->wpos, __ATOMIC_ACQUIRE);
        uint64_t have = w - r, n = have < GRAIN ? have : GRAIN;
        for (uint64_t i = 0; i < n; i++) {
            uint64_t k = ((r + i) & (RING_FRAMES - 1)) * 2;
            grain[i * 2] = a->ring[k];
            grain[i * 2 + 1] = a->ring[k + 1];
        }
        if (n < GRAIN) {
            memset(grain + n * 2, 0, (GRAIN - n) * 4);
            if (a->grains && n) a->underruns++;   // a partial grain: the writer fell behind
        }
        __atomic_store_n(&a->rpos, r + n, __ATOMIC_RELEASE);
        int32_t e = sceAudioOutOutput(a->port, grain);   // blocks until the previous grain is playing
        if (e < 0) {
            rt_log("audio: %s: sceAudioOutOutput failed (%#x); output stops", a->who, (unsigned)e);
            break;
        }
        a->grains++;
    }
}

HostAudio *host_audio_open(const char *who, uint32_t rate, uint32_t channels) {
    const char *mode = plat_getenv("FF_AUDIO");
    if (mode && !strcmp(mode, "off")) return NULL;
    if (rate != 48000 || (channels != 2 && channels != 6)) {
        rt_log("audio: %s: %u Hz x%u not supported by the PS4 sink", who, rate, channels);
        return NULL;
    }
    static int inited;
    if (!__atomic_exchange_n(&inited, 1, __ATOMIC_ACQ_REL)) {
        int32_t e = sceAudioOutInit();   // an error if done already (e.g. by the eboot): harmless
        if (e) rt_log("audio: sceAudioOutInit %#x", (unsigned)e);
    }
    HostAudio *a = calloc(1, sizeof *a);
    if (!a) return NULL;
    snprintf(a->who, sizeof a->who, "%s", who);
    a->rate = rate;
    a->channels = channels;
    const char *lat = plat_getenv("FF_AUDIO_LATENCY_MS");
    int ms = lat && *lat ? atoi(lat) : 60;
    if (ms < 10) ms = 10;
    if (ms > 300) ms = 300;
    a->max_fill = (uint64_t)rate * (uint64_t)ms / 1000;
    a->port = sceAudioOutOpen(AO_USER_SYSTEM, AO_PORT_MAIN, 0, GRAIN, rate, AO_FORMAT_S16_STEREO);
    if (a->port < 0) {
        rt_log("audio: %s: sceAudioOutOpen failed (%#x)", who, (unsigned)a->port);
        free(a);
        return NULL;
    }
    a->running = 1;
    a->thread = plat_thread_start(out_thread, a, "audio out", 64 << 10);
    if (!a->thread) {
        rt_log("audio: %s: cannot start the output thread", who);
        sceAudioOutClose(a->port);
        free(a);
        return NULL;
    }
    rt_log("audio: %s -> sceAudioOut port %d (48000 Hz stereo S16, %d-frame grains%s, at most %d ms queued)", who,
           a->port, GRAIN, channels == 6 ? ", 5.1 downmixed" : "", ms);
    return a;
}

void host_audio_write(HostAudio *a, const int16_t *pcm, uint32_t frames) {
    if (!a || !frames) return;
    uint64_t w = a->wpos, r = __atomic_load_n(&a->rpos, __ATOMIC_ACQUIRE);
    uint64_t fill = w - r;
    if (fill + frames > a->max_fill) {   // ahead of the hardware: drop the oldest part of this write
        uint64_t over = fill + frames - a->max_fill;
        if (over >= frames) {
            a->dropped += frames;
            return;
        }
        a->dropped += over;
        pcm += over * a->channels;
        frames -= (uint32_t)over;
    }
    for (uint32_t i = 0; i < frames; i++) {
        const int16_t *s = pcm + (uint64_t)i * a->channels;
        int32_t l, rr;
        if (a->channels == 2) {
            l = s[0];
            rr = s[1];
        } else {   // FL FR FC LFE BL BR (Horizon's 5.1 order) -> stereo; LFE left out
            l = s[0] + (s[2] * 181 >> 8) + (s[4] * 181 >> 8);
            rr = s[1] + (s[2] * 181 >> 8) + (s[5] * 181 >> 8);
        }
        uint64_t k = ((w + i) & (RING_FRAMES - 1)) * 2;
        a->ring[k] = clamp16(l);
        a->ring[k + 1] = clamp16(rr);
    }
    __atomic_store_n(&a->wpos, w + frames, __ATOMIC_RELEASE);
}

void host_audio_close(HostAudio *a) {
    if (!a) return;
    __atomic_store_n(&a->running, 0, __ATOMIC_RELEASE);
    plat_thread_join(a->thread);   // at most one grain (5.3 ms) away
    sceAudioOutOutput(a->port, NULL);   // wait for the last grain
    sceAudioOutClose(a->port);
    rt_log("audio: %s closed: %llu grains, %llu underruns, %llu frames dropped", a->who, (unsigned long long)a->grains,
           (unsigned long long)a->underruns, (unsigned long long)a->dropped);
    free(a);
}
#endif   // PS4
