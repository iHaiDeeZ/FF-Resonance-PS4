// audout:u (IAudioOut) and audren:u (IAudioRendererManager, IAudioRenderer, IAudioDevice).
//
// audout: each IAudioOut is a 48 kHz stream of interleaved PCM16 (2 or 6 channels) the game feeds buffer by buffer
// (AppendAudioOutBuffer); a host thread plays them in real time, 5 ms at a time, through the host audio sink
// (services_host.h: null, WAV or sceAudioOut), moves each finished buffer to the released list and signals the
// stream's buffer event. Replies follow the recorded startup (build/live-linux/ipc_ref/services.md "audout:u"):
// OpenAudioOut(0 Hz or 48000, 2 or 6 channels) -> {48000, channels, PCM16 = 2, stopped = 1}, name "DeviceOut".
//
// audren: the renderer keeps the server-side voice state of nn::audio's RequestUpdate and advances it in real time
// (one frame of sample_count / sample_rate per render tick, signalling the renderer's event), so voices play out,
// wave buffers are given back and the client's update loop runs as on hardware. The mixed output is discarded: the
// game's recorded startup plays through audout. The RequestUpdate parser, the voice lifetime and the wire structs are
// adapted from TotK Recomp runtime/audren.c and audren.h (MIT; from MacNativeGames games/totk/runtime @ b75be8c, MIT,
// Copyright (c) 2026 MacNativeGames contributors; its voice lifetime ported from Ryujinx.Audio VoiceInfo /
// DataSourceHelper, MIT, Copyright (c) Ryujinx Team and Contributors). Wire layouts per the public libnx audren.h.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipc.h"
#include "services_host.h"

#define AUDIO_NOT_FOUND RT_RESULT(153, 1)
#define AUDIO_INVALID_RATE RT_RESULT(153, 3)
#define AUDIO_BUFFER_COUNT RT_RESULT(153, 8)
#define AUDIO_INVALID_STATE RT_RESULT(153, 2)
#define AUDIO_RATE 48000u

static void put_name(const IpcBuffer *b, const char *name) {
    if (!b->size) return;
    char *d = ipc_guest(b->addr, b->size);
    memset(d, 0, b->size);
    size_t n = strlen(name);
    memcpy(d, name, n < b->size ? n : b->size - 1);
}

// ================================================================ audout:u
#define AO_MAX 32   // buffers a stream holds (appended + released, not yet collected)

typedef struct { uint64_t next, sample_buffer, capacity, data_size, data_offset; } AoBufferIn;   // 0x28, recorded

typedef struct {
    uint64_t tag, addr, frames;
} AoBuf;

typedef struct AudioOut {
    PlatMutex lock;
    uint32_t channels, state;   // state 0 started, 1 stopped
    float volume;
    AoBuf q[AO_MAX];
    int nq;                     // q[0] plays now
    uint64_t pos;               // frames of q[0] played
    uint64_t released[AO_MAX];
    int nrel;
    uint64_t played, underrun_frames, clock;
    uint32_t event;             // writable
    HostAudio *sink;
    PlatThread *thread;
    int running, id;
    int16_t mix[AUDIO_RATE / 50 * 6];   // 20 ms of 6 channels, scaled by the stream volume for the sink
} AudioOut;

static int g_ao_serial;

// One 5 ms period (or what the wall clock says has passed): play `frames` frames from the queue.
static void ao_play(AudioOut *a, uint64_t frames) {
    int16_t *mix = a->mix;
    int released = 0;
    while (frames) {
        if (!a->nq) {
            a->underrun_frames += frames;
            break;
        }
        AoBuf *b = &a->q[0];
        uint64_t left = b->frames - a->pos, n = frames < left ? frames : left;
        if (n > AUDIO_RATE / 50) n = AUDIO_RATE / 50;
        if (a->sink && n) {
            const int16_t *src = (const int16_t *)(uintptr_t)(b->addr + a->pos * a->channels * 2);
            uint64_t count = n * a->channels;
            if (a->volume == 1.0f) memcpy(mix, src, count * 2);
            else
                for (uint64_t i = 0; i < count; i++) {
                    float v = src[i] * a->volume;
                    mix[i] = (int16_t)(v > 32767.f ? 32767 : v < -32768.f ? -32768 : v);
                }
            host_audio_write(a->sink, mix, (uint32_t)n);
        }
        a->pos += n;
        a->played += n;
        frames -= n;
        if (a->pos >= b->frames) {
            if (a->nrel < AO_MAX) a->released[a->nrel++] = b->tag;
            memmove(&a->q[0], &a->q[1], (size_t)(a->nq - 1) * sizeof *a->q);
            a->nq--;
            a->pos = 0;
            released = 1;
        }
    }
    if (released) kern_event_signal(a->event);
}

static void ao_thread(void *p) {
    AudioOut *a = p;
    plat_thread_name("audout");
    const uint64_t period = 5000000ull;
    uint64_t start = plat_now_ns(), next = start + period;
    while (__atomic_load_n(&a->running, __ATOMIC_ACQUIRE)) {
        uint64_t now = plat_now_ns();
        if (next > now) {
            plat_sleep_ns(next - now);
            now = plat_now_ns();
        }
        next += period;
        if (now > next + 100000000ull) next = now + period;   // stalled: no catch-up burst
        plat_mutex_lock(&a->lock);
        // the stream clock: frames since start at exactly 48 kHz
        uint64_t due = (now - start) * AUDIO_RATE / 1000000000ull;
        if (due > a->clock) {
            uint64_t n = due - a->clock;
            if (n > AUDIO_RATE / 10) n = AUDIO_RATE / 10;   // at most 100 ms after a stall
            if (a->state == 0) ao_play(a, n);
        }
        a->clock = due;
        plat_mutex_unlock(&a->lock);
    }
}

static void ao_close(void *p) {
    AudioOut *a = p;
    __atomic_store_n(&a->running, 0, __ATOMIC_RELEASE);
    plat_thread_join(a->thread);
    host_audio_close(a->sink);
    rt_log("audout: stream %d closed after %.2f s played (%.2f s underrun)", a->id, a->played / (double)AUDIO_RATE,
           a->underrun_frames / (double)AUDIO_RATE);
    free(a);
}

static void ao_append(AudioOut *a, const IpcRequest *rq, IpcResponse *rs) {
    IpcBuffer b = ipc_in_buf(rq, 0);
    uint64_t tag = ipc_u64(rq, 0);
    if (b.size < sizeof(AoBufferIn)) rt_fatal("audout: AppendAudioOutBuffer with a %#llx-byte buffer",
                                              (unsigned long long)b.size);
    AoBufferIn in;
    memcpy(&in, ipc_guest(b.addr, sizeof in), sizeof in);
    uint64_t frame_bytes = 2ull * a->channels;
    // data_size bytes from sample_buffer + data_offset (recorded: offset 0, size = capacity = 0x2000)
    if (in.data_offset > in.capacity || in.data_size > in.capacity - in.data_offset) {
        rt_log("audout: buffer %#llx: offset %#llx size %#llx capacity %#llx", (unsigned long long)tag,
               (unsigned long long)in.data_offset, (unsigned long long)in.data_size, (unsigned long long)in.capacity);
        rs->result = AUDIO_INVALID_STATE;
        return;
    }
    uint64_t frames = in.data_size / frame_bytes;
    if (frames) ipc_guest(in.sample_buffer + in.data_offset, frames * frame_bytes);
    plat_mutex_lock(&a->lock);
    if (a->nq + a->nrel >= AO_MAX) {
        plat_mutex_unlock(&a->lock);
        rs->result = AUDIO_BUFFER_COUNT;
        return;
    }
    a->q[a->nq++] = (AoBuf){tag, in.sample_buffer + in.data_offset, frames};
    plat_mutex_unlock(&a->lock);
}

static void ao_handler(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    AudioOut *a = o->state;
    switch (rq->cmd) {
    case 0: ipc_out_u32(rs, __atomic_load_n(&a->state, __ATOMIC_RELAXED)); return;   // GetAudioOutState
    case 1: case 2:   // Start, Stop (queued buffers stay; a stopped stream's clock does not consume them)
        plat_mutex_lock(&a->lock);
        a->state = rq->cmd == 1 ? 0 : 1;
        plat_mutex_unlock(&a->lock);
        if (rq->cmd == 2) kern_event_signal(a->event);
        if (rt_trace & RT_TRACE_IPC) rt_log("audout: stream %d %s", a->id, rq->cmd == 1 ? "started" : "stopped");
        return;
    case 3: case 7: ao_append(a, rq, rs); return;   // AppendAudioOutBuffer(Auto)(tag; A/X AudioOutBuffer)
    case 4: ipc_out_copy(rs, kern_event_readable(a->event)); return;   // RegisterBufferEvent
    case 5: case 8: {   // GetReleasedAudioOutBuffers(Auto) -> count; B/C u64 tags
        IpcBuffer b = ipc_out_buf(rq, 0);
        uint32_t n = 0;
        plat_mutex_lock(&a->lock);
        uint32_t max = (uint32_t)(b.size / 8);
        n = (uint32_t)a->nrel < max ? (uint32_t)a->nrel : max;
        if (n) {
            memcpy(ipc_guest(b.addr, n * 8ull), a->released, n * 8ull);
            memmove(a->released, a->released + n, (size_t)(a->nrel - n) * 8);
            a->nrel -= (int)n;
        }
        plat_mutex_unlock(&a->lock);
        ipc_out_u32(rs, n);
        return;
    }
    case 6: {   // ContainsAudioOutBuffer(tag) -> bool
        uint64_t tag = ipc_u64(rq, 0);
        uint32_t found = 0;
        plat_mutex_lock(&a->lock);
        for (int i = 0; i < a->nq; i++) found |= a->q[i].tag == tag;
        for (int i = 0; i < a->nrel; i++) found |= a->released[i] == tag;
        plat_mutex_unlock(&a->lock);
        ipc_out_u32(rs, found);
        return;
    }
    case 9: { plat_mutex_lock(&a->lock); uint32_t n = (uint32_t)a->nq; plat_mutex_unlock(&a->lock); ipc_out_u32(rs, n); return; }
    case 10: { plat_mutex_lock(&a->lock); uint64_t n = a->played; plat_mutex_unlock(&a->lock); ipc_out_u64(rs, n); return; }
    case 11: {   // FlushAudioOutBuffers -> bool: every queued buffer counts as played
        plat_mutex_lock(&a->lock);
        uint32_t any = a->nq > 0;
        for (int i = 0; i < a->nq && a->nrel < AO_MAX; i++) a->released[a->nrel++] = a->q[i].tag;
        a->nq = 0;
        a->pos = 0;
        plat_mutex_unlock(&a->lock);
        if (any) kern_event_signal(a->event);
        ipc_out_u32(rs, any);
        return;
    }
    case 12: {   // SetAudioOutVolume(f32)
        float v;
        memcpy(&v, ipc_arg(rq, 0, 4), 4);
        a->volume = isfinite(v) && v >= 0.f ? v : 1.f;
        return;
    }
    case 13: IPC_OUT(rs, a->volume); return;   // GetAudioOutVolume
    default: ipc_unimplemented(o, rq, rs);
    }
}

static void audout_service(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: case 2: {   // ListAudioOuts(Auto) -> count; B/C names (0x100 each)
        IpcBuffer b = ipc_out_buf(rq, 0);
        uint32_t n = b.size >= 0x100 ? 1 : 0;
        if (n) put_name(&b, "DeviceOut");
        ipc_out_u32(rs, n);
        return;
    }
    case 1: case 3: {   // OpenAudioOut(Auto)(rate, u16 channels, u16 reserved, aruid; A/X name; pid, process)
        uint32_t rate = ipc_u32(rq, 0), ch = ipc_u32(rq, 4) & 0xffff;
        if (rate && rate != AUDIO_RATE) {
            rt_log("audout: OpenAudioOut at %u Hz refused", rate);
            rs->result = AUDIO_INVALID_RATE;
            return;
        }
        IpcBuffer name = ipc_in_buf(rq, 0);
        if (name.size) {
            char req[0x101] = {0};
            memcpy(req, ipc_guest(name.addr, name.size < 0x100 ? name.size : 0x100),
                   name.size < 0x100 ? name.size : 0x100);
            if (req[0] && strcmp(req, "DeviceOut")) {
                rt_log("audout: OpenAudioOut(\"%s\"): no such device", req);
                rs->result = AUDIO_NOT_FOUND;
                return;
            }
        }
        IpcBuffer out = ipc_out_buf(rq, 0);
        put_name(&out, "DeviceOut");
        AudioOut *a = calloc(1, sizeof *a);
        if (!a) rt_fatal("audout: allocation");
        plat_mutex_init(&a->lock);
        a->channels = ch > 2 ? 6 : 2;
        a->state = 1;
        a->volume = 1.0f;
        a->event = kern_event_new();
        a->id = __atomic_add_fetch(&g_ao_serial, 1, __ATOMIC_RELAXED);
        char who[32];
        snprintf(who, sizeof who, "audout%d", a->id);
        a->sink = host_audio_open(who, AUDIO_RATE, a->channels);
        a->running = 1;
        a->thread = plat_thread_start(ao_thread, a, "audout", 256 << 10);
        if (!a->thread) rt_fatal("audout: cannot start the stream thread");
        uint32_t r[4] = {AUDIO_RATE, a->channels, 2, 1};   // rate, channels, PcmFormat Int16, state stopped
        ipc_out(rs, r, sizeof r);
        ipc_out_object(rs, ipc_object_new("audout:u>IAudioOut", ao_handler, a, ao_close));
        rt_log("audout: stream %d open, %u channels (asked %u)", a->id, a->channels, ch);
        return;
    }
    default: ipc_unimplemented(o, rq, rs);
    }
}

// ================================================================ audren:u
typedef struct {
    int32_t sample_rate, sample_count, mix_buffer_count, submix_count, voice_count, sink_count, effect_count,
        performance_frame_count;
    uint8_t voice_drop_enabled, unknown, rendering_device, execution_mode;
    int32_t splitter_count, splitter_destination_count;
    uint32_t external_context_size, revision;
} AudrenParameter;
_Static_assert(sizeof(AudrenParameter) == 0x34, "AudioRendererParameterInternal");

typedef struct {
    uint32_t revision, behavior, memory_pools, voices, voice_resources, effects, mixes, sinks, performance,
        splitters, render_info, reserved[4], total;
} AudrenHeader;
_Static_assert(sizeof(AudrenHeader) == 0x40, "UpdateDataHeader");

typedef struct { uint64_t address, size; uint32_t state, pad[3]; } AudrenPoolIn;
typedef struct { uint32_t state, pad[3]; } AudrenPoolOut;
enum { POOL_INVALID, POOL_NEW, POOL_REQUEST_DETACH, POOL_DETACHED, POOL_REQUEST_ATTACH, POOL_ATTACHED, POOL_RELEASED };

typedef struct { uint32_t id; float mix[24]; uint8_t in_use, pad[11]; } AudrenChannelIn;
_Static_assert(sizeof(AudrenChannelIn) == 0x70, "voice channel resource");
typedef struct { uint8_t enable, pad; int16_t numerator[3], denominator[2]; } AudrenBiquad;
typedef struct { uint8_t enable, pad[3]; float numerator[3], denominator[2]; } AudrenBiquadFloat;

typedef struct {
    uint64_t address, size;
    int32_t start, end;
    uint8_t loop, end_of_stream, sent, pad;
    int32_t loop_count;
    uint64_t context_address, context_size;
    int32_t loop_start, loop_end;
} AudrenWaveBuffer;
_Static_assert(sizeof(AudrenWaveBuffer) == 0x38, "wave buffer");

typedef struct {
    uint32_t id, node_id;
    uint8_t is_new, in_use, play_state, sample_format;
    uint32_t sample_rate;
    int32_t priority, sort_order;
    uint32_t channel_count;
    float pitch, volume;
    AudrenBiquad biquads[2];
    uint32_t wave_buffer_count;
    uint16_t wave_buffer_index, pad0;
    uint32_t pad1;
    uint64_t extra_address, extra_size;
    int32_t mix_id;
    uint32_t splitter_id;
    AudrenWaveBuffer wave_buffers[4];
    int32_t channel_ids[6];
    uint8_t clear_voice_drop, flush_wave_buffer_count, pad2[2], flags, pad3, src_quality, pad4[17];
} AudrenVoiceIn;
_Static_assert(sizeof(AudrenVoiceIn) == 0x170, "voice in parameter");
// REV15 widens only the two filter records (Q14 -> float); the fields after them move by 24 bytes.
typedef struct { uint8_t prefix[0x24]; AudrenBiquadFloat biquads[2]; uint8_t tail[0x134]; } AudrenVoiceInV2;
_Static_assert(sizeof(AudrenVoiceInV2) == 0x188, "REV15 voice in parameter");
typedef struct { uint64_t played_samples; uint32_t wave_buffers_consumed, voice_drops; } AudrenVoiceOut;
enum { PLAY_STARTED, PLAY_STOPPED, PLAY_PAUSED };

typedef struct {
    uint8_t type, in_use, pad0[2];
    uint32_t node_id;
    uint64_t pad1[3];
    char name[0x100];
    uint32_t input_count;
    int8_t inputs[6];
    uint8_t pad2, downmix_enabled;
    float downmix[4];
} AudrenSinkIn;
_Static_assert(sizeof(AudrenSinkIn) == 0x140, "sink in parameter");
typedef struct { uint32_t last_written_offset, pad0; uint64_t pad1[3]; } AudrenSinkOut;
enum { SINK_INVALID, SINK_DEVICE, SINK_CIRCULAR };

typedef struct {
    uint8_t type, is_new, enabled, pad0;
    int32_t mix_id;
    uint64_t buffer_address, buffer_size;
    int32_t order;
    uint32_t pad1;
    uint8_t specific[0xa0];
} AudrenEffectIn;
_Static_assert(sizeof(AudrenEffectIn) == 0xc0, "effect in parameter");

#define AUDREN_REV(n) (0x30564552u + ((uint32_t)(n) << 24))   // "REVn"
#define AUDREN_WORK_BUFFER_BYTES 0x10000u                     // the host keeps its state in host memory
#define AUDREN_BEHAVIOR_OUT 0xb0u
#define AUDREN_RENDER_INFO_OUT 0x10u

typedef struct {
    AudrenVoiceIn in;
    AudrenWaveBuffer buffers[4];
    uint8_t valid[4], pending[4];   // pending: sent while the voice was not playing, valid once it plays
    uint8_t state;                  // SV_*
    uint32_t flush, flush_from;
    unsigned index;
    uint64_t offset;
    double fraction;
    int32_t loops_done;
    uint64_t played;
    uint32_t consumed, drops;
} ServerVoice;
enum { SV_STOPPED, SV_STARTED, SV_PAUSED, SV_STOPPING };

typedef struct AudioRenderer {
    AudrenParameter param;
    PlatMutex lock;
    PlatThread *thread;
    int running, logged, id;
    uint32_t state, revision, time_limit, event;   // state 0 started, 1 stopped; event: writable handle
    float voice_drop;
    uint64_t elapsed_frames, updates;
    ServerVoice *voices;
    uint32_t *pool_state;
    uint32_t npools;
} AudioRenderer;

static int g_ar_serial;

static int revision_number(uint32_t rev) { return (int)(rev >> 24) - '0'; }

static void need(int ok, const char *what) {
    if (ok) return;
    ipc_backtrace();
    rt_fatal("audren: %s", what);
}

typedef struct { const uint8_t *p, *end; } Reader;
static const uint8_t *take(Reader *in, uint32_t n, const char *what) {
    if ((size_t)(in->end - in->p) < n) {
        rt_log("audren: input section %s (%u bytes) overruns the request", what, n);
        need(0, "update input section size");
    }
    const uint8_t *p = in->p;
    in->p += n;
    return p;
}

static void voice_reset(ServerVoice *v) {
    memset(v->valid, 0, sizeof v->valid);
    memset(v->pending, 0, sizeof v->pending);
    v->state = SV_STOPPED;
    v->flush = v->flush_from = 0;
    v->index = 0;
    v->offset = 0;
    v->fraction = 0;
    v->played = 0;
    v->consumed = 0;
    v->loops_done = 0;
}

static void update_voice(AudioRenderer *r, const AudrenVoiceIn *in) {
    need(in->id < (uint32_t)r->param.voice_count, "voice id out of range");
    ServerVoice *v = &r->voices[in->id];
    if (in->is_new || !in->in_use) voice_reset(v);
    v->in = *in;
    if (!in->in_use) return;
    need(in->wave_buffer_index < 4, "wave buffer index");
    // Ryujinx VoiceInfo.UpdatePlayState: Stop on a playing voice is Stopping until the next render frame.
    if (in->play_state == PLAY_STARTED) v->state = SV_STARTED;
    else if (in->play_state == PLAY_PAUSED) v->state = SV_PAUSED;
    else if (v->state != SV_STOPPED) v->state = SV_STOPPING;
    for (unsigned i = 0; i < 4; i++) {
        const AudrenWaveBuffer *w = &in->wave_buffers[i];
        if (!w->sent) {
            v->buffers[i] = *w;
            v->pending[i] = 1;
        }
    }
    v->flush += in->flush_wave_buffer_count;
    v->flush_from = in->wave_buffer_index;
    if (in->clear_voice_drop) v->drops = 0;
}

static int buffer_empty(const AudrenWaveBuffer *b) { return !b->address || !b->size || b->end <= b->start; }

static void skip_empty(ServerVoice *v) {
    while (v->valid[v->index] && buffer_empty(&v->buffers[v->index])) {
        const AudrenWaveBuffer *b = &v->buffers[v->index];
        if (b->loop && b->loop_count < 0) break;
        v->valid[v->index] = 0;
        v->consumed++;
        v->offset = 0;
        v->loops_done = 0;
        v->index = (v->index + 1) & 3;
        if (b->end_of_stream) {
            v->played = 0;
            break;
        }
    }
}

// Each render frame, before the voices advance (Ryujinx VoiceInfo.UpdateParametersForCommandGeneration).
static void voices_prepare(AudioRenderer *r) {
    for (int k = 0; k < r->param.voice_count; k++) {
        ServerVoice *v = &r->voices[k];
        if (!v->in.in_use) continue;
        if (v->flush) {
            unsigned i = v->flush_from & 3;
            for (uint32_t n = v->flush; n; n--, i = (i + 1) & 3) {
                v->pending[i] = 0;
                if (v->valid[i]) {
                    v->valid[i] = 0;
                    v->consumed++;
                    v->index = (v->index + 1) & 3;
                    v->offset = 0;
                    v->loops_done = 0;
                }
            }
            v->flush = 0;
        }
        if (v->state == SV_STOPPING) {
            for (int i = 0; i < 4; i++) {
                if (v->valid[i]) {
                    v->consumed++;
                    v->index = (v->index + 1) & 3;
                }
                v->valid[i] = 0;
                v->pending[i] = 0;
            }
            v->offset = 0;
            v->played = 0;
            v->fraction = 0;
            v->loops_done = 0;
            v->state = SV_STOPPED;
            continue;
        }
        if (v->state == SV_STARTED) {
            for (int i = 0; i < 4; i++)
                if (v->pending[i]) {
                    v->pending[i] = 0;
                    v->valid[i] = 1;
                    if ((unsigned)i == v->index) {
                        v->offset = 0;
                        v->loops_done = 0;
                    }
                }
            skip_empty(v);
        }
    }
}

// Source samples a voice consumes over one frame: its rate and pitch against the renderer's rate.
static uint64_t voice_consumed(const AudioRenderer *r, ServerVoice *v) {
    float pitch = isfinite(v->in.pitch) && v->in.pitch > 0.f ? v->in.pitch : 1.f;
    double n = (double)r->param.sample_count * v->in.sample_rate / r->param.sample_rate * pitch + v->fraction;
    uint64_t whole = (uint64_t)n;
    v->fraction = n - (double)whole;
    return whole;
}

static void advance_voice(AudioRenderer *r, ServerVoice *v) {
    if (!v->in.in_use || v->state != SV_STARTED || !v->in.sample_rate) return;
    uint64_t samples = voice_consumed(r, v);
    while (samples && v->valid[v->index]) {
        AudrenWaveBuffer *b = &v->buffers[v->index];
        uint64_t length = (uint64_t)(b->end - b->start), left = length - v->offset;
        uint64_t step = samples < left ? samples : left;
        v->offset += step;
        v->played += step;
        samples -= step;
        if (v->offset < length) break;
        if (b->loop && (b->loop_count < 0 || v->loops_done < b->loop_count)) {
            v->loops_done++;
            v->offset = b->loop_start > b->start && b->loop_start < b->end ? (uint64_t)(b->loop_start - b->start) : 0;
            continue;
        }
        v->valid[v->index] = 0;
        v->consumed++;
        v->offset = 0;
        v->loops_done = 0;
        v->index = (v->index + 1) & 3;
        if (b->end_of_stream) {
            v->played = 0;
            break;
        }
        skip_empty(v);
    }
}

static uint32_t effect_out_bytes(int rev) { return rev >= 9 ? 0x90u : 0x10u; }

static void request_update(AudioRenderer *r, const uint8_t *input, uint64_t in_size, uint8_t *output,
                           uint64_t out_size) {
    need(in_size >= sizeof(AudrenHeader), "update input too small");
    AudrenHeader h;
    memcpy(&h, input, sizeof h);
    need(h.total <= in_size, "update total size");
    Reader in = {input + sizeof h, input + h.total};
    plat_mutex_lock(&r->lock);
    r->revision = h.revision;
    r->updates++;
    const int rev = revision_number(h.revision);
    const int vc = r->param.voice_count, ec = r->param.effect_count, sc = r->param.sink_count;
    const uint32_t npools = r->npools;
    if (!r->logged) {
        r->logged = 1;
        rt_log("audren: first update REV%d: behavior=%u pools=%u voices=%u channels=%u effects=%u mixes=%u sinks=%u "
               "perf=%u splitters=%u render=%u total=%u out=%llu", rev, h.behavior, h.memory_pools, h.voices,
               h.voice_resources, h.effects, h.mixes, h.sinks, h.performance, h.splitters, h.render_info, h.total,
               (unsigned long long)out_size);
    }
    take(&in, h.behavior, "behavior");
    need(h.memory_pools == npools * sizeof(AudrenPoolIn), "memory pool section size");
    const AudrenPoolIn *pools = (const AudrenPoolIn *)take(&in, h.memory_pools, "memory pools");
    need(h.voice_resources % sizeof(AudrenChannelIn) == 0, "voice channel section size");
    take(&in, h.voice_resources, "voice channels");
    const size_t stride = rev >= 15 ? sizeof(AudrenVoiceInV2) : sizeof(AudrenVoiceIn);
    need(h.voices == (uint32_t)vc * stride, "voice section size");
    const uint8_t *voices = take(&in, h.voices, "voices");
    need(h.effects == (uint32_t)ec * sizeof(AudrenEffectIn), "effect section size");
    const AudrenEffectIn *effects = (const AudrenEffectIn *)take(&in, h.effects, "effects");
    take(&in, h.splitters, "splitters");
    take(&in, h.mixes, "mixes");
    need(h.sinks == (uint32_t)sc * sizeof(AudrenSinkIn), "sink section size");
    take(&in, h.sinks, "sinks");
    take(&in, h.performance, "performance");
    take(&in, h.render_info, "render info");
    need(in.p == in.end, "unconsumed update input");

    for (int i = 0; i < vc; i++) {
        AudrenVoiceIn v;
        if (rev >= 15) {   // REV15 voice: float filters; the fields after them move by 24 bytes
            AudrenVoiceInV2 v2;
            memcpy(&v2, voices + i * stride, sizeof v2);
            memset(&v, 0, sizeof v);
            memcpy(&v, v2.prefix, sizeof v2.prefix);
            memcpy((uint8_t *)&v + 0x3c, v2.tail, sizeof v2.tail);
        } else
            memcpy(&v, voices + i * stride, sizeof v);
        update_voice(r, &v);
    }

    AudrenHeader o = {0};
    const uint32_t eo = effect_out_bytes(rev);
    o.revision = AUDREN_REV(rev >= 1 ? rev : 1);
    o.memory_pools = npools * sizeof(AudrenPoolOut);
    o.voices = (uint32_t)vc * sizeof(AudrenVoiceOut);
    o.effects = (uint32_t)ec * eo;
    o.sinks = (uint32_t)sc * sizeof(AudrenSinkOut);
    o.performance = 0x10;
    o.behavior = AUDREN_BEHAVIOR_OUT;
    o.render_info = AUDREN_RENDER_INFO_OUT;
    o.total = (uint32_t)sizeof o + o.memory_pools + o.voices + o.effects + o.sinks + o.performance + o.behavior +
              o.render_info;
    if (o.total > out_size) {
        rt_log("audren: output needs %u bytes, the client gave %llu", o.total, (unsigned long long)out_size);
        need(0, "update output size");
    }
    memset(output, 0, out_size);
    uint8_t *w = output;
    memcpy(w, &o, sizeof o);
    w += sizeof o;
    for (uint32_t i = 0; i < npools; i++) {   // attach / detach requests complete at once
        uint32_t s = pools[i].state;
        if (s == POOL_REQUEST_ATTACH) s = POOL_ATTACHED;
        else if (s == POOL_REQUEST_DETACH) s = POOL_DETACHED;
        r->pool_state[i] = s;
        AudrenPoolOut po = {s, {0}};
        memcpy(w, &po, sizeof po);
        w += sizeof po;
    }
    for (int i = 0; i < vc; i++) {
        AudrenVoiceOut vo = {r->voices[i].played, r->voices[i].consumed, r->voices[i].drops};
        memcpy(w, &vo, sizeof vo);
        w += sizeof vo;
    }
    for (int i = 0; i < ec; i++) {   // EffectStatus: Enabled 3 / Disabled 4; no effect state results
        w[0] = effects[i].enabled ? 3 : 4;
        w += eo;
    }
    w += o.sinks;                    // sinks: nothing written (no circular buffer progress)
    w += 0x10;                       // performance
    w += AUDREN_BEHAVIOR_OUT;        // behavior: no errors
    memcpy(w, &r->elapsed_frames, 8);
    plat_mutex_unlock(&r->lock);
}

static void render_thread(void *p) {
    AudioRenderer *r = p;
    plat_thread_name("audren");
    const uint64_t frame_ns = (uint64_t)r->param.sample_count * 1000000000ull / (uint64_t)r->param.sample_rate;
    uint64_t next = plat_now_ns() + frame_ns;
    while (__atomic_load_n(&r->running, __ATOMIC_ACQUIRE)) {
        uint64_t now = plat_now_ns();
        if (next > now) plat_sleep_ns(next - now);
        else if (now - next > 100000000ull) next = now;
        next += frame_ns;
        plat_mutex_lock(&r->lock);
        if (r->state == 0) {
            voices_prepare(r);
            for (int i = 0; i < r->param.voice_count; i++) advance_voice(r, &r->voices[i]);
            r->elapsed_frames++;
        }
        plat_mutex_unlock(&r->lock);
        kern_event_signal(r->event);
    }
}

static void renderer_handler(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    AudioRenderer *r = o->state;
    switch (rq->cmd) {
    case 0: ipc_out_u32(rs, (uint32_t)r->param.sample_rate); return;
    case 1: ipc_out_u32(rs, (uint32_t)r->param.sample_count); return;
    case 2: ipc_out_u32(rs, (uint32_t)r->param.mix_buffer_count); return;
    case 3: ipc_out_u32(rs, r->state); return;
    case 4: case 10: {   // RequestUpdate(Auto): in(input); out(output), out(performance)
        IpcBuffer in = ipc_in_buf(rq, 0), out = ipc_out_buf(rq, 0);
        need(in.size && out.size, "RequestUpdate buffers");
        request_update(r, ipc_guest(in.addr, in.size), in.size, ipc_guest(out.addr, out.size), out.size);
        return;
    }
    case 5: case 6:   // Start, Stop
        plat_mutex_lock(&r->lock);
        r->state = rq->cmd == 5 ? 0 : 1;
        plat_mutex_unlock(&r->lock);
        rt_log("audren: renderer %d %s", r->id, rq->cmd == 5 ? "started" : "stopped");
        return;
    case 7: ipc_out_copy(rs, kern_event_readable(r->event)); return;   // QuerySystemEvent
    case 8: r->time_limit = ipc_u32(rq, 0); return;                    // SetRenderingTimeLimit
    case 9: ipc_out_u32(rs, r->time_limit ? r->time_limit : 100); return;
    case 12: memcpy(&r->voice_drop, ipc_arg(rq, 0, 4), 4); return;    // SetVoiceDropParameter
    case 13: IPC_OUT(rs, r->voice_drop); return;                       // GetVoiceDropParameter
    default: ipc_unimplemented(o, rq, rs);
    }
}

static void renderer_close(void *p) {
    AudioRenderer *r = p;
    __atomic_store_n(&r->running, 0, __ATOMIC_RELEASE);
    plat_thread_join(r->thread);
    rt_log("audren: renderer %d closed after %llu frames, %llu updates", r->id, (unsigned long long)r->elapsed_frames,
           (unsigned long long)r->updates);
    free(r->voices);
    free(r->pool_state);
    free(r);
}

// ---- IAudioDevice
static const char *const DEVICE_NAMES[] = {"AudioTvOutput", "AudioStereoJackOutput", "AudioBuiltInSpeakerOutput"};
static float g_device_volume = 1.0f;
static uint32_t g_ev_device[3];   // system (device change), input, output events; never signalled
static PlatMutex g_dev_lock;
static int g_dev_ready;

static uint32_t device_event(int i) {
    if (!__atomic_load_n(&g_dev_ready, __ATOMIC_ACQUIRE)) rt_fatal("audren: device events before init");
    plat_mutex_lock(&g_dev_lock);
    if (!g_ev_device[i]) g_ev_device[i] = kern_event_new();
    uint32_t e = g_ev_device[i];
    plat_mutex_unlock(&g_dev_lock);
    return e;
}

static void device_handler(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: case 6: case 14: {   // ListAudioDeviceName(Auto), ListAudioOutputDeviceName -> count; names 0x100 each
        IpcBuffer b = ipc_out_buf(rq, 0);
        uint32_t n = 0;
        for (; n < 3 && (n + 1) * 0x100ull <= b.size; n++) {
            IpcBuffer e = {b.addr + n * 0x100ull, 0x100, 0};
            put_name(&e, DEVICE_NAMES[n]);
        }
        ipc_out_u32(rs, n);
        return;
    }
    case 1: case 7: {   // SetAudioDeviceOutputVolume(Auto)(f32; name)
        float v;
        memcpy(&v, ipc_arg(rq, 0, 4), 4);
        g_device_volume = isfinite(v) ? v : 1.0f;
        return;
    }
    case 2: case 8: IPC_OUT(rs, g_device_volume); return;   // GetAudioDeviceOutputVolume(Auto)
    case 3: case 10: case 13: {   // GetActiveAudioDeviceName(Auto), GetActiveAudioOutputDeviceName: docked -> TV
        IpcBuffer b = ipc_out_buf(rq, 0);
        put_name(&b, DEVICE_NAMES[0]);
        return;
    }
    case 4: ipc_out_copy(rs, kern_event_readable(device_event(0))); return;    // QueryAudioDeviceSystemEvent
    case 5: ipc_out_u32(rs, 2); return;                                        // GetActiveChannelCount
    case 11: ipc_out_copy(rs, kern_event_readable(device_event(1))); return;   // QueryAudioDeviceInputEvent
    case 12: ipc_out_copy(rs, kern_event_readable(device_event(2))); return;   // QueryAudioDeviceOutputEvent
    default: ipc_unimplemented(o, rq, rs);
    }
}

static void audren_service(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: {   // OpenAudioRenderer(param, pad, work size, aruid; copy tmem, process; pid)
        AudrenParameter p;
        memcpy(&p, ipc_arg(rq, 0, sizeof p), sizeof p);
        uint64_t work = ipc_u64(rq, 0x38);
        need(p.sample_rate == 48000 || p.sample_rate == 32000, "unsupported output rate");
        need(p.sample_count > 0 && p.sample_count <= 4800, "sample count");
        need(p.voice_count > 0 && p.voice_count <= 1024 && p.sink_count > 0 && p.sink_count <= 256 &&
                 p.effect_count >= 0 && p.effect_count <= 4096 && p.submix_count >= 0 && p.submix_count < 256,
             "renderer counts");
        if (rq->ncopy >= 1) {
            IpcTransferMemory *tm = kern_handle_get(rq->copy[0], KERN_TMEM);
            if (!tm || tm->size < work)
                rt_log("audren: work buffer %#llx bytes, transfer memory %#llx", (unsigned long long)work,
                       (unsigned long long)(tm ? tm->size : 0));
        }
        AudioRenderer *r = calloc(1, sizeof *r);
        need(r != NULL, "renderer allocation");
        r->param = p;
        r->revision = p.revision;
        r->npools = (uint32_t)p.effect_count + 4u * (uint32_t)p.voice_count;
        r->voices = calloc((size_t)p.voice_count, sizeof *r->voices);
        r->pool_state = calloc(r->npools ? r->npools : 1, sizeof *r->pool_state);
        need(r->voices && r->pool_state, "renderer tables");
        plat_mutex_init(&r->lock);
        r->event = kern_event_new();
        r->state = 1;
        r->running = 1;
        r->id = __atomic_add_fetch(&g_ar_serial, 1, __ATOMIC_RELAXED);
        r->thread = plat_thread_start(render_thread, r, "audren", 256 << 10);
        if (!r->thread) rt_fatal("audren: cannot start the render thread");
        rt_log("audren: renderer %d open %d Hz x%d, mix buffers %d, voices %d, effects %d, submixes %d, sinks %d, "
               "splitters %d/%d, REV%d (output discarded)", r->id, p.sample_rate, p.sample_count, p.mix_buffer_count,
               p.voice_count, p.effect_count, p.submix_count, p.sink_count, p.splitter_count,
               p.splitter_destination_count, revision_number(p.revision));
        ipc_out_object(rs, ipc_object_new("audren:u>IAudioRenderer", renderer_handler, r, renderer_close));
        return;
    }
    case 1: {   // GetWorkBufferSize(param) -> u64
        AudrenParameter p;
        memcpy(&p, ipc_arg(rq, 0, sizeof p), sizeof p);
        need(p.sample_rate == 48000 || p.sample_rate == 32000, "GetWorkBufferSize: unsupported output rate");
        ipc_out_u64(rs, AUDREN_WORK_BUFFER_BYTES);
        return;
    }
    case 2: case 4:   // GetAudioDeviceService(aruid), GetAudioDeviceServiceWithRevisionInfo(revision, aruid)
        ipc_out_object(rs, ipc_object_new("audren:u>IAudioDevice", device_handler, NULL, NULL));
        return;
    default: ipc_unimplemented(o, rq, rs);
    }
}

// ================================================================ mm:u
// The multimedia clock manager (nn::mmnv, used by the video decoder's NvMMLite in subsdk0): requests a clock range
// per module (Ram, Cpu, Nvdec, ...) and reads it back. Nothing to set on a host; each module reports the top of the
// last range it asked for. Command ids per switchbrew "MM services".
static struct { PlatMutex lock; uint32_t next_id; uint32_t module[64], rate[64]; } g_mm;

static void mm_service(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    plat_mutex_lock(&g_mm.lock);
    switch (rq->cmd) {
    case 0: case 1: break;   // InitializeOld(module, priority, clear mode), FinalizeOld(module)
    case 2: g_mm.rate[ipc_u32(rq, 0) & 63] = ipc_u32(rq, 8); break;   // SetAndWaitOld(module, min, max)
    case 3: ipc_out_u32(rs, g_mm.rate[ipc_u32(rq, 0) & 63]); break;   // GetOld(module) -> rate
    case 4: {   // Initialize(module, priority, clear mode) -> request id
        uint32_t id = ++g_mm.next_id;
        g_mm.module[id & 63] = ipc_u32(rq, 0) & 63;
        ipc_out_u32(rs, id);
        break;
    }
    case 5: break;   // Finalize(request id)
    case 6: g_mm.rate[g_mm.module[ipc_u32(rq, 0) & 63]] = ipc_u32(rq, 8); break;   // SetAndWait(id, min, max)
    case 7: ipc_out_u32(rs, g_mm.rate[g_mm.module[ipc_u32(rq, 0) & 63]]); break;   // Get(id) -> rate
    default: plat_mutex_unlock(&g_mm.lock); ipc_unimplemented(o, rq, rs); return;
    }
    plat_mutex_unlock(&g_mm.lock);
    if (rt_trace & RT_TRACE_IPC) rt_log("mm:u: command %u", rq->cmd);
}

IpcObject *audio_open(const char *name) {
    if (!strcmp(name, "audout:u") || !strcmp(name, "audout:a")) return ipc_object_new(name, audout_service, NULL, NULL);
    if (!strcmp(name, "audren:u") || !strcmp(name, "audren:a")) return ipc_object_new(name, audren_service, NULL, NULL);
    if (!strcmp(name, "mm:u")) return ipc_object_new(name, mm_service, NULL, NULL);
    return NULL;
}

void audio_init(void) {   // services_init, before any guest thread
    plat_mutex_init(&g_dev_lock);
    plat_mutex_init(&g_mm.lock);
    __atomic_store_n(&g_dev_ready, 1, __ATOMIC_RELEASE);
}
