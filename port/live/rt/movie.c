// movie::Decoder (the SDK movie library in subsdk0) for VP9 on the host, with libavcodec.
// Adapted from TotK Recomp runtime/ov_movie.c (MIT; itself from MacNativeGames games/totk/runtime/movie_host.c @
// b75be8cf, MIT, Copyright (c) 2026 MacNativeGames contributors), with libavcodec in place of libvpx and the pacing,
// picture fitting and core accounting of that file left out.
//
// FF Resonance's movies (FFRS/Content/Streams/Movies/**/*.usm: CRI Sofdec2 with VP9 video) are demuxed by CRI Mana as
// guest code, which hands every compressed frame to the SDK's movie::Decoder (Android MediaCodec semantics). The library
// decodes through NvMM/NvTvmr on nvhost-nvdec and nvhost-vic, which services_nv.c does not model, so every frame came
// out black. Main imports the constructor and calls the decoder through the vtable for movie::Decoder, whose slots
// point at the exported entries; movie_install (boot.c) reroutes those entries in the dispatch table to the functions
// below. A VP9 decoder in buffer mode (type 3, mode 1) becomes a host object (+0 the library's vtable, +8 the host
// Movie); any other decoder runs the library's code.
// Behaviour follows the library's DecoderImpl as TotK's port found it:
// - output format 4 is packed NV12 (Y plane, then interleaved UV; stride = width), copied into the client's Buffer;
// - input and output buffers are indices handed out FIFO, as MediaCodec does; input flag 4 / output flag 4 = end of
//   stream;
// - client events {input available, output available, format changed, error} (DecoderEvents, 4 EventType pointers)
//   are signalled with nn::os::SignalEvent on the next guest thread that calls an entry.
// Decoding runs on one host worker thread per decoder (libavcodec adds its frame threads), never on the game's
// threads: SendInputBufferForDecode queues the input and returns. Frames are handed over as soon as they are decoded;
// CRI Mana keeps its own clock and picks the frame to show.
// Environment: FF_MOVIE_HOST=0 leaves every decoder to the library (black movies, the old behaviour);
// FF_MOVIE_THREADS=n libavcodec threads per decoder (default 3 on the PS4, 4 elsewhere);
// FF_MOVIE_DUMP=dir writes every FF_MOVIE_DUMP_EVERY-th (120th) decoded frame of each movie as a PPM there;
// FF_MOVIE_RAW=dir writes the compressed frames of each movie as an IVF file there (movie<n>.ivf), for decoding them
// outside the game (timings);
// FF_MOVIE_LOG=1 logs every entry call.
// Built only with FF_MOVIE_AVCODEC (build_rt.sh, port/live/ps4/CMakeLists.txt when libavcodec is found); without it
// movie_install does nothing.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"

#ifndef FF_MOVIE_AVCODEC
void movie_register(void) {}
void movie_install(void) { rt_log("movie: built without libavcodec: VP9 movies run on the library (no picture)"); }
#else
#include <emmintrin.h>

#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>

// The VP9 decoder by name: the same symbol in the PS4's FFmpeg 5.0 (an AVCodec) and the Linux FFmpeg 7.1 (an FFCodec,
// whose first member is the AVCodec), and no doubt about which VP9 decoder a full build would pick.
extern const AVCodec ff_vp9_decoder;

#ifdef FF_PS4
// The PS4's libavcodec is a full build. Its option tables (options.c: the child classes of a codec context) and
// avcodec_open2 (avcodec.c, utils.c) reach the codec list through the five functions of allcodecs.o, which would link
// every codec of the build (+19 MiB of PT_LOAD, and libswresample and zlib). These definitions are found first, so
// the archive's allcodecs.o is never linked; the only codec the runtime opens is VP9. If anything else ever needs
// allcodecs.o, the link fails with a duplicate symbol.
const AVCodec *av_codec_iterate(void **opaque) {
    if (*opaque) return NULL;
    *opaque = (void *)&ff_vp9_decoder;
    return &ff_vp9_decoder;
}
const AVCodec *avcodec_find_decoder(enum AVCodecID id) { return id == AV_CODEC_ID_VP9 ? &ff_vp9_decoder : NULL; }
const AVCodec *avcodec_find_decoder_by_name(const char *name) {
    return name && !strcmp(name, "vp9") ? &ff_vp9_decoder : NULL;
}
const AVCodec *avcodec_find_encoder(enum AVCodecID id) { (void)id; return NULL; }
const AVCodec *avcodec_find_encoder_by_name(const char *name) { (void)name; return NULL; }
#endif

enum { MOVIE_CTOR, MOVIE_D2, MOVIE_D1, MOVIE_D0, MOVIE_CONFIGURE, MOVIE_REGISTER_EVENTS, MOVIE_GET_OUTPUT_FORMAT,
       MOVIE_START, MOVIE_STOP, MOVIE_RESET, MOVIE_FLUSH, MOVIE_ACQUIRE_INPUT, MOVIE_GET_INPUT, MOVIE_SEND_INPUT,
       MOVIE_ACQUIRE_OUTPUT, MOVIE_GET_OUTPUT, MOVIE_GET_OUTPUT_SIZE, MOVIE_RELEASE_OUTPUT, MOVIE_GET_LAST_ERROR,
       MOVIE_GET_OUTPUT_MD, MOVIE_GET_OUTPUT_BUFFER_FORMAT, MOVIE_ENTRIES };
enum { MOVIE_EV_INPUT, MOVIE_EV_OUTPUT, MOVIE_EV_FORMAT, MOVIE_EV_ERROR };   // DecoderEvents: EventType * per event
enum { MOVIE_TYPE_VP9 = 3, MOVIE_MODE_BUFFER = 1, MOVIE_FORMAT_NV12 = 4, MOVIE_FLAG_EOS = 4 };
enum { IN_BUFS = 4, IN_CAP = 2 << 20, OUT_BUFS = 8, MAX_MOVIES = 16 };
enum { ST_OK = 0, ST_ERROR = 0x1000, ST_NULL = 0x100b, ST_NO_OUTPUT = 0x100e, ST_NO_INPUT = 0x1011,
       ST_UNSUPPORTED = 0x2001, ST_NOT_CONFIGURED = 0x2002 };

static const char *const movie_symbols[MOVIE_ENTRIES] = {
    "_ZN5movie7DecoderC1ENS_11DecoderTypeENS_19DecoderOutputFormatENS_11DecoderModeEi", "_ZN5movie7DecoderD2Ev",
    "_ZN5movie7DecoderD1Ev", "_ZN5movie7DecoderD0Ev", "_ZN5movie7Decoder9ConfigureEPNS_9MediaDataE",
    "_ZN5movie7Decoder20RegisterClientEventsEPNS_13DecoderEventsE", "_ZN5movie7Decoder15GetOutputFormatEPNS_9MediaDataE",
    "_ZN5movie7Decoder5StartEv", "_ZN5movie7Decoder4StopEv", "_ZN5movie7Decoder5ResetEv", "_ZN5movie7Decoder5FlushEv",
    "_ZN5movie7Decoder23AcquireInputBufferIndexEPiS1_", "_ZN5movie7Decoder14GetInputBufferEiPNS_6BufferE",
    "_ZN5movie7Decoder24SendInputBufferForDecodeEiiilj", "_ZN5movie7Decoder24AcquireOutputBufferIndexEPiPlPjS1_",
    "_ZN5movie7Decoder15GetOutputBufferEiPNS_6BufferE", "_ZN5movie7Decoder19GetOutputBufferSizeEPiS1_",
    "_ZN5movie7Decoder24ReleaseOutputBufferIndexEi", "_ZN5movie7Decoder12GetLastErrorEv",
    "_ZN5movie7Decoder15GetOutputBufferEiPNS_6BufferEPNS_9MediaDataE",
    "_ZN5movie7Decoder21GetOutputBufferFormatEiPNS_9MediaDataE"};

typedef struct { uint64_t frames, inputs, busy_ns, max_ns, errors, convert_ns; uint64_t first_ns, last_ns; int peak_held; } MovieStats;
typedef struct { int index; unsigned flags; int64_t time; } Ready;
typedef struct { int index, offset, size; int64_t time; unsigned flags; } Pending;
typedef struct {
    uint64_t guest;                          // the movie::Decoder object
    int id, format, configured, started, w, h, eos_in, format_sent, last_error;
    uint64_t events;                         // guest DecoderEvents *: EventType * per MOVIE_EV_*
    AVCodecContext *av;
    AVPacket *pkt;
    AVFrame *frm;
    uint8_t *in[IN_BUFS];                    // kernel region: the game writes the compressed frames here
    int in_free[IN_BUFS], nin_free;
    Pending pending[IN_BUFS];                // sent, not decoded yet (the worker takes them in order)
    int npending;
    uint8_t *out[OUT_BUFS];                  // NV12 frames
    int out_bytes[OUT_BUFS], out_held[OUT_BUFS];
    Ready ready[OUT_BUFS];                   // decoded: AcquireOutputBufferIndex returns these
    int nready;
    unsigned owed;                           // events to signal on the next guest thread (bit per MOVIE_EV_*)
    MovieStats st;
    PlatFile *raw;                           // FF_MOVIE_RAW: the compressed inputs as an IVF file
    uint64_t raw_off;
    PlatMutex mu;
    PlatCond work, idle;
    PlatThread *thread;
    int busy, quit;
    uint64_t gen;                            // bumped by Flush, Stop, Reset, destruction: a decode in flight is dropped
} Movie;

static struct {
    uint64_t signal_event, buf_set_range, buf_set_data, buf_base, buf_capacity;
    uint64_t md_find_int32, md_find_string, md_set_int32, md_set_rect, md_set_string;
    uint64_t vptr, create_thread, start_thread, set_thread_name, aligned_alloc;
    GuestFn orig[MOVIE_ENTRIES];
} G;
static Movie *g_movies[MAX_MOVIES];
static PlatMutex g_lock;                     // lock order: g_lock, then Movie.mu
static int g_threads, g_dump_every = 120, g_trace, g_next_id;

// Events owed while no guest thread calls in (the worker decoded a frame or freed an input while CRI Mana waits on
// them) are signalled by a guest thread of our own, "MovieEvents": nn::os::SignalEvent needs a guest thread (its
// ThreadType). The worker wakes it; it also looks every 50 ms.
static PlatMutex g_sig_mu;
static PlatCond g_sig_cv;
static int g_sig_pending, g_sig_started;
static uint64_t g_sig_entry;
#define SIG_STACK 0x10000

static void wake_signaller(void) {
    plat_mutex_lock(&g_sig_mu);
    g_sig_pending = 1;
    plat_cond_signal(&g_sig_cv);
    plat_mutex_unlock(&g_sig_mu);
}
static const char *g_dump, *g_raw;

#define U(x) ((uint64_t)(uintptr_t)(x))
#define P(c, i) ((void *)(uintptr_t)arg_x(c, i))

static int env_int(const char *name, int def) {
    const char *e = plat_getenv(name);
    return e && *e ? atoi(e) : def;
}

static void buf_set_range(Cpu *c, uint64_t b, int off, int n) { rt_call(c, G.buf_set_range, 3, b, (uint64_t)off, (uint64_t)n); }
static void buf_set_data(Cpu *c, uint64_t b, uint64_t p, uint64_t n) { rt_call(c, G.buf_set_data, 3, b, p, n); }
static int md_find_int32(Cpu *c, uint64_t md, const char *k, int *v) {
    return (uint8_t)rt_call(c, G.md_find_int32, 3, md, U(k), U(v));
}
static void md_set_int32(Cpu *c, uint64_t md, const char *k, int v) {
    rt_call(c, G.md_set_int32, 3, md, U(k), (uint64_t)(uint32_t)v);
}

static Movie *find(uint64_t guest) {
    Movie *m = NULL;
    plat_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_MOVIES && !m; i++)
        if (g_movies[i] && g_movies[i]->guest == guest) m = g_movies[i];
    plat_mutex_unlock(&g_lock);
    return m;
}

// The library's own code for an entry, with the caller's registers.
#define PASS(c, which) do { G.orig[which](c); return; } while (0)
#define TRACE(...) do { if (g_trace) rt_log(__VA_ARGS__); } while (0)

// Events are signalled after the locks are released: the woken game thread calls straight back in.
typedef struct { uint64_t ev[4]; int n; } Signals;
static void collect(Movie *m, Signals *s) {   // m->mu held
    for (int k = 0; k < 4; k++)
        if (m->owed & (1u << k) && m->events && s->n < 4) {
            uint64_t ev = LD64(m->events + 8 * (uint64_t)k);
            if (ev) s->ev[s->n++] = ev;
        }
    m->owed = 0;
}
static void fire(Cpu *c, const Signals *s) {
    for (int i = 0; i < s->n; i++) rt_call(c, G.signal_event, 1, s->ev[i]);
}

static int frame_bytes(const Movie *m) { return m->w * m->h + (m->w / 2) * (m->h / 2) * 2; }

// I420 -> packed NV12: Y rows, then rows of interleaved U, V.
static void to_nv12(const AVFrame *f, uint8_t *dst, int w, int h) {
    for (int y = 0; y < h; y++) memcpy(dst + (size_t)y * w, f->data[0] + (size_t)y * f->linesize[0], (size_t)w);
    uint8_t *uv = dst + (size_t)w * h;
    int cw = w / 2;
    for (int y = 0; y < h / 2; y++) {
        const uint8_t *u = f->data[1] + (size_t)y * f->linesize[1];
        const uint8_t *v = f->data[2] + (size_t)y * f->linesize[2];
        uint8_t *o = uv + (size_t)y * w;
        int x = 0;
        for (; x + 16 <= cw; x += 16) {
            __m128i a = _mm_loadu_si128((const __m128i *)(u + x)), b = _mm_loadu_si128((const __m128i *)(v + x));
            _mm_storeu_si128((__m128i *)(o + 2 * x), _mm_unpacklo_epi8(a, b));
            _mm_storeu_si128((__m128i *)(o + 2 * x + 16), _mm_unpackhi_epi8(a, b));
        }
        for (; x < cw; x++) {
            o[2 * x] = u[x];
            o[2 * x + 1] = v[x];
        }
    }
}

// FF_MOVIE_DUMP: a decoded NV12 frame as an RGB PPM (BT.709 limited range, what VP9 movies are mastered in).
static void dump_frame(const Movie *m, const uint8_t *nv12, uint64_t n) {
    char path[512];
    snprintf(path, sizeof path, "%s/movie%d_%05llu.ppm", g_dump, m->id, (unsigned long long)n);
    int w = m->w, h = m->h;
    size_t hdr = 32, bytes = (size_t)w * h * 3;
    uint8_t *buf = malloc(hdr + bytes);
    if (!buf) return;
    int hl = snprintf((char *)buf, hdr, "P6\n%d %d\n255\n", w, h);
    uint8_t *o = buf + hl;
    const uint8_t *uv = nv12 + (size_t)w * h;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int Y = nv12[(size_t)y * w + x] - 16, Cb = uv[(size_t)(y / 2) * w + (x & ~1)] - 128,
                Cr = uv[(size_t)(y / 2) * w + (x & ~1) + 1] - 128;
            int r = (298 * Y + 459 * Cr + 128) >> 8, g = (298 * Y - 55 * Cb - 136 * Cr + 128) >> 8,
                b = (298 * Y + 541 * Cb + 128) >> 8;
            *o++ = (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r);
            *o++ = (uint8_t)(g < 0 ? 0 : g > 255 ? 255 : g);
            *o++ = (uint8_t)(b < 0 ? 0 : b > 255 ? 255 : b);
        }
    PlatFile *f = plat_open(path, 1);
    if (f) {
        plat_pwrite(f, buf, (uint64_t)hl + bytes, 0);
        plat_close(f);
    }
    free(buf);
}

// FF_MOVIE_RAW: an IVF file per configured movie (32-byte header, then 12-byte frame headers: size, timestamp).
static void raw_write(Movie *m, const uint8_t *p, int size) {
    if (!m->raw) {
        char path[512];
        snprintf(path, sizeof path, "%s/movie%d.ivf", g_raw, m->id);
        if (!(m->raw = plat_open(path, 1))) return;
        uint8_t h[32] = {'D', 'K', 'I', 'F', 0, 0, 32, 0, 'V', 'P', '9', '0'};
        h[12] = (uint8_t)m->w, h[13] = (uint8_t)(m->w >> 8), h[14] = (uint8_t)m->h, h[15] = (uint8_t)(m->h >> 8);
        h[16] = 30, h[20] = 1;   // time base 1/30 (the files are 29.97/30 fps)
        plat_pwrite(m->raw, h, 32, 0);
        m->raw_off = 32;
    }
    uint8_t fh[12] = {0};
    uint64_t n = m->st.inputs + (uint64_t)m->npending;
    memcpy(fh, &size, 4);
    memcpy(fh + 4, &n, 8);
    plat_pwrite(m->raw, fh, 12, m->raw_off);
    plat_pwrite(m->raw, p, (uint64_t)size, m->raw_off + 12);
    m->raw_off += 12 + (uint64_t)size;
}

static int free_out(const Movie *m) {
    for (int i = 0; i < OUT_BUFS; i++)
        if (!m->out_held[i]) return i;
    return -1;
}

static void codec_close(Movie *m) {
    if (m->av) avcodec_free_context(&m->av);
    if (m->pkt) av_packet_free(&m->pkt);
    if (m->frm) av_frame_free(&m->frm);
}

static int codec_open(Movie *m) {
    codec_close(m);
    m->av = avcodec_alloc_context3(&ff_vp9_decoder);
    m->pkt = av_packet_alloc();
    m->frm = av_frame_alloc();
    if (!m->av || !m->pkt || !m->frm) return 0;
    m->av->width = m->w;
    m->av->height = m->h;
    m->av->thread_count = g_threads;
    m->av->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
    if (avcodec_open2(m->av, &ff_vp9_decoder, NULL) < 0) {
        codec_close(m);
        return 0;
    }
    return 1;
}

// busy_ns: the worker's time inside avcodec_send_packet/receive_frame. With frame threads that is the wait for a free
// decoding thread, not the decoding cost (decode an FF_MOVIE_RAW file with threads 1 for that).
static void stats_line(const Movie *m, const char *why) {
    const MovieStats *s = &m->st;
    double wall = s->frames > 1 ? (s->last_ns - s->first_ns) / 1e9 : 0, f = s->frames ? (double)s->frames : 1;
    rt_log("movie %d: %s: %dx%d, %llu frames from %llu inputs, %.1f frames/s (as the game takes them); per frame "
           "%.2f ms waiting in libavcodec (max %.2f), %.2f ms to NV12; %d of %d output frames in use at most, %llu "
           "errors", m->id, why, m->w, m->h, (unsigned long long)s->frames, (unsigned long long)s->inputs,
           wall > 0 ? (double)(s->frames - 1) / wall : 0.0, s->busy_ns / 1e6 / f, s->max_ns / 1e6,
           s->convert_ns / 1e6 / f, s->peak_held, OUT_BUFS, (unsigned long long)s->errors);
}

// Worker side of one decoded frame: wait for a free output slot (outside the lock while converting), then queue it.
// Returns 0 when the decoder was flushed, stopped or destroyed meanwhile. m->mu held on entry and exit.
static int take_frame(Movie *m, uint64_t gen, uint64_t *convert_ns) {
    AVFrame *f = m->frm;
    int slot;
    while ((slot = free_out(m)) < 0 && !m->quit && m->gen == gen) plat_cond_wait(&m->work, &m->mu);
    if (m->quit || m->gen != gen) return 0;
    if (f->format != AV_PIX_FMT_YUV420P || f->width != m->w || f->height != m->h) {
        if (m->st.errors++ < 4)
            rt_log("movie %d: frame %dx%d %s differs from the configured %dx%d yuv420p: dropped", m->id, f->width,
                   f->height, av_get_pix_fmt_name((enum AVPixelFormat)f->format) ? av_get_pix_fmt_name((enum AVPixelFormat)f->format) : "?",
                   m->w, m->h);
        return 1;
    }
    m->out_held[slot] = 1;   // reserved: in no queue, so the game cannot release it
    int held = 0;
    for (int i = 0; i < OUT_BUFS; i++) held += m->out_held[i];
    if (held > m->st.peak_held) m->st.peak_held = held;
    plat_mutex_unlock(&m->mu);
    uint64_t t0 = plat_now_ns();
    to_nv12(f, m->out[slot], m->w, m->h);
    *convert_ns += plat_now_ns() - t0;
    if (g_dump && m->st.frames % (uint64_t)g_dump_every == 0) dump_frame(m, m->out[slot], m->st.frames);
    int64_t pts = f->best_effort_timestamp != AV_NOPTS_VALUE ? f->best_effort_timestamp : f->pts;
    plat_mutex_lock(&m->mu);
    if (m->gen != gen) {
        m->out_held[slot] = 0;
        return 0;
    }
    m->out_bytes[slot] = frame_bytes(m);
    m->ready[m->nready++] = (Ready){slot, 0, pts};
    m->owed |= 1u << MOVIE_EV_OUTPUT;
    if (!m->format_sent) {
        m->format_sent = 1;
        m->owed |= 1u << MOVIE_EV_FORMAT;
        rt_log("movie %d: first frame %dx%d (pts %lld us), %d libavcodec threads", m->id, m->w, m->h, (long long)pts,
               m->av->thread_count);
    }
    if (!m->st.frames) m->st.first_ns = plat_now_ns();
    m->st.last_ns = plat_now_ns();
    m->st.frames++;
    if (m->st.frames % 600 == 0) stats_line(m, "progress");
    wake_signaller();
    return 1;
}

// Every frame libavcodec has ready. m->mu held on entry and exit; released around the decoder calls.
static int drain(Movie *m, uint64_t gen, uint64_t *convert_ns, uint64_t *dec_ns) {
    for (;;) {
        plat_mutex_unlock(&m->mu);
        uint64_t t0 = plat_now_ns();
        int r = avcodec_receive_frame(m->av, m->frm);
        *dec_ns += plat_now_ns() - t0;
        plat_mutex_lock(&m->mu);
        if (r < 0) return r == AVERROR(EAGAIN) || r == AVERROR_EOF ? 1 : r;
        int ok = take_frame(m, gen, convert_ns);
        av_frame_unref(m->frm);
        if (!ok) return 0;
    }
}

// The worker: takes inputs in order and feeds them to libavcodec; decoded frames go to free output slots.
static void worker(void *arg) {
    Movie *m = arg;
    char name[24];
    snprintf(name, sizeof name, "movie %d", m->id);
    plat_thread_name(name);
    plat_mutex_lock(&m->mu);
    for (;;) {
        while (!m->quit && !(m->started && m->av && m->npending)) plat_cond_wait(&m->work, &m->mu);
        if (m->quit) break;
        Pending p = m->pending[0];
        memmove(m->pending, m->pending + 1, (size_t)--m->npending * sizeof *m->pending);
        uint64_t gen = m->gen, convert_ns = 0, dt = 0;
        int err = 0, live = 1, returned = 0;
        m->busy = 1;
        if (p.size > 0) {
            AVPacket *k = m->pkt;
            av_packet_unref(k);
            k->data = m->in[p.index] + p.offset;   // not reference counted: libavcodec copies it
            k->size = p.size;
            k->pts = p.time;
            for (;;) {
                plat_mutex_unlock(&m->mu);
                uint64_t t0 = plat_now_ns();
                int r = avcodec_send_packet(m->av, k);
                dt += plat_now_ns() - t0;
                plat_mutex_lock(&m->mu);
                if (r == AVERROR(EAGAIN)) {   // output first
                    int d = drain(m, gen, &convert_ns, &dt);
                    if (d <= 0) { live = d == 0 ? 0 : live, err = d < 0 ? d : err; break; }
                    continue;
                }
                if (r < 0) err = r;
                else if (m->gen == gen) {   // libavcodec has its own copy: the game may fill the buffer again
                    m->in_free[m->nin_free++] = p.index;
                    m->owed |= 1u << MOVIE_EV_INPUT;
                    wake_signaller();
                    returned = 1;
                }
                break;
            }
            k->data = NULL;
            k->size = 0;
            if (live && !err) {
                int d = drain(m, gen, &convert_ns, &dt);
                if (d == 0) live = 0;
                else if (d < 0) err = d;
            }
        }
        if (live && p.flags & MOVIE_FLAG_EOS && !m->eos_in) {   // the frames libavcodec still holds, then the marker
            plat_mutex_unlock(&m->mu);
            avcodec_send_packet(m->av, NULL);
            plat_mutex_lock(&m->mu);
            if (drain(m, gen, &convert_ns, &dt) == 0) live = 0;
            else {
                plat_mutex_unlock(&m->mu);
                avcodec_flush_buffers(m->av);   // takes packets again (a loop restarts without Flush)
                plat_mutex_lock(&m->mu);
                int slot;
                while ((slot = free_out(m)) < 0 && !m->quit && m->gen == gen) plat_cond_wait(&m->work, &m->mu);
                if (m->quit || m->gen != gen) live = 0;
                else {
                    m->eos_in = 1;
                    m->out_held[slot] = 1;
                    m->out_bytes[slot] = 0;
                    m->ready[m->nready++] = (Ready){slot, MOVIE_FLAG_EOS, p.time};
                    m->owed |= 1u << MOVIE_EV_OUTPUT;
                    wake_signaller();
                    stats_line(m, "end of stream");
                }
            }
        }
        m->busy = 0;
        plat_cond_broadcast(&m->idle);
        if (!live || m->gen != gen) continue;   // flushed, stopped or reset meanwhile: the queues were reset after this
        if (!returned) {
            m->in_free[m->nin_free++] = p.index;
            m->owed |= 1u << MOVIE_EV_INPUT;
            wake_signaller();
        }
        m->st.inputs++;
        m->st.busy_ns += dt;
        m->st.convert_ns += convert_ns;
        if (dt > m->st.max_ns) m->st.max_ns = dt;
        if (err) {
            m->st.errors++;
            m->last_error = ST_ERROR;
            m->owed |= 1u << MOVIE_EV_ERROR;
            if (m->st.errors <= 4) {
                char e[128];
                av_strerror(err, e, sizeof e);
                rt_log("movie %d: VP9 decode error on a %d-byte input at %lld us: %s", m->id, p.size, (long long)p.time,
                       e);
            }
        }
    }
    plat_mutex_unlock(&m->mu);
}

// With m->mu held: invalidate a decode in flight and wait for the worker to leave it.
static void quiesce(Movie *m) {
    m->gen++;
    plat_cond_broadcast(&m->work);
    while (m->busy) plat_cond_wait(&m->idle, &m->mu);
}

static void reset_queues(Movie *m) {
    m->nin_free = 0;
    for (int i = 0; i < IN_BUFS; i++) m->in_free[m->nin_free++] = i;
    memset(m->out_held, 0, sizeof m->out_held);
    m->npending = m->nready = 0;
    m->eos_in = 0;
}
static void release_codec(Movie *m) {   // m->mu held, worker quiesced
    codec_close(m);
    for (int i = 0; i < IN_BUFS; i++) {
        if (m->in[i]) mem_kernel_free(m->in[i], IN_CAP);
        m->in[i] = NULL;
    }
    for (int i = 0; i < OUT_BUFS; i++) {
        free(m->out[i]);
        m->out[i] = NULL;
    }
    if (m->raw) {
        plat_close(m->raw);
        m->raw = NULL;
    }
    m->configured = m->started = 0;
    reset_queues(m);
}

// The "MovieEvents" guest thread: signals what the decoders owe. Never returns.
static void signaller(Cpu *c) {
    rt_log("movie: event thread running");
    for (;;) {
        plat_mutex_lock(&g_sig_mu);
        if (!g_sig_pending) plat_cond_wait_until(&g_sig_cv, &g_sig_mu, plat_now_ns() + 50000000ull);
        g_sig_pending = 0;
        plat_mutex_unlock(&g_sig_mu);
        // g_lock stays held while signalling, so no decoder (and its DecoderEvents) is destroyed meanwhile; a woken
        // game thread that calls an entry waits for it briefly.
        plat_mutex_lock(&g_lock);
        for (int i = 0; i < MAX_MOVIES; i++) {
            Movie *m = g_movies[i];
            if (!m) continue;
            Signals s = {0};
            plat_mutex_lock(&m->mu);
            collect(m, &s);
            plat_mutex_unlock(&m->mu);
            fire(c, &s);
        }
        plat_mutex_unlock(&g_lock);
    }
}

// From the first decoder's constructor (a guest thread): nn::os::CreateThread with a stack from the guest heap.
static void start_signaller(Cpu *c) {
    if (__atomic_exchange_n(&g_sig_started, 1, __ATOMIC_ACQ_REL)) return;
    uint64_t th = U(mem_kernel_alloc(0x400, 64));
    uint64_t stack = rt_call(c, G.aligned_alloc, 2, (uint64_t)0x1000, (uint64_t)SIG_STACK);
    if (!th || !stack) rt_fatal("movie: no memory for the event thread");
    uint32_t r = (uint32_t)rt_call(c, G.create_thread, 6, th, g_sig_entry, (uint64_t)0, stack, (uint64_t)SIG_STACK,
                                   (uint64_t)16);
    if (r) rt_fatal("movie: nn::os::CreateThread for the event thread -> %#x", r);
    rt_call(c, G.set_thread_name, 2, th, U("MovieEvents"));
    rt_call(c, G.start_thread, 1, th);
}

// ---- entries
// Decoder(DecoderType type, DecoderOutputFormat format, DecoderMode mode, int priority)
static void ov_ctor(Cpu *c) {
    uint64_t obj = arg_x(c, 0);
    int type = (int)arg_x(c, 1), format = (int)arg_x(c, 2), mode = (int)arg_x(c, 3), prio = (int)arg_x(c, 4);
    if (type != MOVIE_TYPE_VP9 || mode != MOVIE_MODE_BUFFER) {
        rt_log("movie: decoder type %d mode %d format %d left to the library (only VP9 in buffer mode runs on the host)",
               type, mode, format);
        PASS(c, MOVIE_CTOR);
    }
    start_signaller(c);
    Movie *m = calloc(1, sizeof *m);
    if (!m) rt_fatal("movie: decoder allocation");
    m->guest = obj;
    m->format = format;
    plat_mutex_init(&m->mu);
    plat_cond_init(&m->work);
    plat_cond_init(&m->idle);
    plat_mutex_lock(&g_lock);
    m->id = ++g_next_id;
    int i = 0;
    while (i < MAX_MOVIES && g_movies[i] && g_movies[i]->guest != obj) i++;
    if (i == MAX_MOVIES) rt_fatal("movie: more than %d live decoders", MAX_MOVIES);
    if (g_movies[i]) rt_fatal("movie: decoder object %#llx constructed twice", (unsigned long long)obj);
    g_movies[i] = m;
    plat_mutex_unlock(&g_lock);
    m->thread = plat_thread_start(worker, m, "movie", 256u << 10);
    if (!m->thread) rt_fatal("movie: cannot start the worker thread");
    ST64(obj, G.vptr);
    ST64(obj + 8, U(m));
    rt_log("movie %d: VP9 decoder %#llx on the host (libavcodec %s), output format %d, priority %d", m->id,
           (unsigned long long)obj, av_version_info(), format, prio);
}

static void destroy(uint64_t obj) {
    Movie *m = NULL;
    plat_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_MOVIES; i++)
        if (g_movies[i] && g_movies[i]->guest == obj) {
            m = g_movies[i];
            g_movies[i] = NULL;
        }
    plat_mutex_unlock(&g_lock);
    if (!m) return;
    plat_mutex_lock(&m->mu);
    m->quit = 1;
    m->gen++;
    plat_cond_broadcast(&m->work);
    plat_mutex_unlock(&m->mu);
    plat_thread_join(m->thread);
    stats_line(m, "destroyed");
    release_codec(m);
    free(m);
    ST64(obj, G.vptr);   // what the library's destructor leaves (no DecoderImpl)
    ST64(obj + 8, 0);
}

static void ov_d2(Cpu *c) {
    uint64_t obj = arg_x(c, 0);
    if (!find(obj)) PASS(c, MOVIE_D2);
    destroy(obj);
}
static void ov_d1(Cpu *c) {
    uint64_t obj = arg_x(c, 0);
    if (!find(obj)) PASS(c, MOVIE_D1);
    destroy(obj);
}
// Deleting destructor: free the host state, then the library's deleting destructor frees the object (impl now 0).
static void ov_d0(Cpu *c) {
    uint64_t obj = arg_x(c, 0);
    if (find(obj)) destroy(obj);
    PASS(c, MOVIE_D0);
}

// Status Configure(MediaData *format)
static void ov_configure(Cpu *c) {
    uint64_t obj = arg_x(c, 0), md = arg_x(c, 1);
    Movie *m = find(obj);
    if (!m) PASS(c, MOVIE_CONFIGURE);
    if (!md) { ret_x(c, ST_NULL); return; }
    if (m->format != MOVIE_FORMAT_NV12) {
        rt_log("movie %d: output format %d not implemented on the host (NV12 = 4 only)", m->id, m->format);
        ret_x(c, ST_UNSUPPORTED);
        return;
    }
    uint64_t mime_p = 0;
    int w = 0, h = 0;
    rt_call(c, G.md_find_string, 3, md, U("mime"), U(&mime_p));
    md_find_int32(c, md, "width", &w);
    md_find_int32(c, md, "height", &h);
    const char *mime = (const char *)(uintptr_t)mime_p;
    if (!mime || strcmp(mime, "video/x-vnd.on2.vp9") || w <= 0 || h <= 0 || w > 8192 || h > 8192 || (w | h) & 1) {
        rt_log("movie %d: configure: mime %s %dx%d not supported", m->id, mime ? mime : "(none)", w, h);
        ret_x(c, ST_UNSUPPORTED);
        return;
    }
    plat_mutex_lock(&m->mu);
    quiesce(m);
    release_codec(m);
    m->w = w;
    m->h = h;
    if (!codec_open(m)) rt_fatal("movie: libavcodec VP9 decoder initialisation");
    for (int i = 0; i < IN_BUFS; i++) m->in[i] = mem_kernel_alloc(IN_CAP, 0x1000);
    for (int i = 0; i < OUT_BUFS; i++)
        if (!(m->out[i] = malloc((size_t)frame_bytes(m)))) rt_fatal("movie: output buffers");
    reset_queues(m);
    memset(&m->st, 0, sizeof m->st);
    m->format_sent = 0;
    m->configured = 1;
    m->last_error = 0;
    plat_mutex_unlock(&m->mu);
    rt_log("movie %d: configured %dx%d VP9, %d input buffers of %d KiB, %d output frames of %d bytes", m->id, w, h,
           IN_BUFS, IN_CAP >> 10, OUT_BUFS, frame_bytes(m));
    ret_x(c, ST_OK);
}

// Status RegisterClientEvents(DecoderEvents *events)
static void ov_register_events(Cpu *c) {
    Movie *m = find(arg_x(c, 0));
    if (!m) PASS(c, MOVIE_REGISTER_EVENTS);
    plat_mutex_lock(&m->mu);
    m->events = arg_x(c, 1);
    plat_mutex_unlock(&m->mu);
    ret_x(c, ST_OK);
}

static void set_format(Cpu *c, int w, int h, uint64_t md) {
    rt_call(c, G.md_set_string, 3, md, U("mime"), U("video/raw"));
    md_set_int32(c, md, "width", w);
    md_set_int32(c, md, "height", h);
    md_set_int32(c, md, "stride", w);
    md_set_int32(c, md, "slice-height", h);
    md_set_int32(c, md, "color-format", 21);   // COLOR_FormatYUV420SemiPlanar
    rt_call(c, G.md_set_rect, 6, md, U("crop"), (uint64_t)0, (uint64_t)0, (uint64_t)(uint32_t)(w - 1),
            (uint64_t)(uint32_t)(h - 1));
    md_set_int32(c, md, "crop-width", w);
    md_set_int32(c, md, "crop-height", h);
    md_set_int32(c, md, "nv12-y-stride", w);
    md_set_int32(c, md, "nv12-uv-stride", w);
    md_set_int32(c, md, "nv12-y-offset", 0);
    md_set_int32(c, md, "nv12-uv-offset", w * h);
}

// Status GetOutputFormat(MediaData *format)
static void ov_get_output_format(Cpu *c) {
    uint64_t md = arg_x(c, 1);
    Movie *m = find(arg_x(c, 0));
    if (!m) PASS(c, MOVIE_GET_OUTPUT_FORMAT);
    if (!md) { ret_x(c, ST_NULL); return; }
    plat_mutex_lock(&m->mu);
    int ok = m->configured, w = m->w, h = m->h;
    plat_mutex_unlock(&m->mu);
    if (!ok) { ret_x(c, ST_ERROR); return; }
    set_format(c, w, h, md);
    ret_x(c, ST_OK);
}

static void ov_start(Cpu *c) {
    Movie *m = find(arg_x(c, 0));
    if (!m) PASS(c, MOVIE_START);
    Signals s = {0};
    plat_mutex_lock(&m->mu);
    int st = ST_NOT_CONFIGURED;
    if (m->configured) {
        m->started = 1;
        m->owed |= 1u << MOVIE_EV_INPUT;
        plat_cond_signal(&m->work);
        st = ST_OK;
    }
    collect(m, &s);
    plat_mutex_unlock(&m->mu);
    fire(c, &s);
    TRACE("movie %d: start -> %#x", m->id, st);
    ret_x(c, (uint32_t)st);
}

static void ov_stop(Cpu *c) {
    Movie *m = find(arg_x(c, 0));
    if (!m) PASS(c, MOVIE_STOP);
    plat_mutex_lock(&m->mu);
    quiesce(m);
    if (m->st.inputs) stats_line(m, "stop");
    release_codec(m);
    plat_mutex_unlock(&m->mu);
    ret_x(c, ST_OK);
}

static void ov_reset(Cpu *c) {
    Movie *m = find(arg_x(c, 0));
    if (!m) PASS(c, MOVIE_RESET);
    plat_mutex_lock(&m->mu);
    quiesce(m);
    release_codec(m);
    m->last_error = 0;
    plat_mutex_unlock(&m->mu);
    ret_x(c, ST_OK);
}

// Drop queued work; the next input starts a new decode (after a seek: a key frame).
static void ov_flush(Cpu *c) {
    Movie *m = find(arg_x(c, 0));
    if (!m) PASS(c, MOVIE_FLUSH);
    plat_mutex_lock(&m->mu);
    quiesce(m);
    if (m->configured) {
        if (m->av) avcodec_flush_buffers(m->av);
        reset_queues(m);
    }
    plat_mutex_unlock(&m->mu);
    TRACE("movie %d: flush", m->id);
    ret_x(c, ST_OK);
}

// Status AcquireInputBufferIndex(int *index, int *remaining)
static void ov_acquire_input(Cpu *c) {
    int *index = P(c, 1), *remaining = P(c, 2);
    Movie *m = find(arg_x(c, 0));
    if (!m) PASS(c, MOVIE_ACQUIRE_INPUT);
    if (!index || !remaining) { ret_x(c, ST_NULL); return; }
    Signals s = {0};
    plat_mutex_lock(&m->mu);
    *index = -1;
    *remaining = 0;
    int st = ST_NO_INPUT;
    if (m->started && m->nin_free > 0) {
        *index = m->in_free[0];
        memmove(m->in_free, m->in_free + 1, (size_t)--m->nin_free * sizeof *m->in_free);
        *remaining = m->nin_free;
        st = ST_OK;
    }
    collect(m, &s);
    plat_mutex_unlock(&m->mu);
    fire(c, &s);
    ret_x(c, (uint32_t)st);
}

// Status GetInputBuffer(int index, Buffer *buffer)
static void ov_get_input(Cpu *c) {
    int index = (int)arg_x(c, 1);
    uint64_t buf = arg_x(c, 2);
    Movie *m = find(arg_x(c, 0));
    if (!m) PASS(c, MOVIE_GET_INPUT);
    if (!buf) { ret_x(c, ST_NULL); return; }
    plat_mutex_lock(&m->mu);
    uint8_t *p = index >= 0 && index < IN_BUFS ? m->in[index] : NULL;
    plat_mutex_unlock(&m->mu);
    buf_set_range(c, buf, 0, p ? IN_CAP : 0);
    buf_set_data(c, buf, U(p), p ? IN_CAP : 0);
    ret_x(c, p ? ST_OK : ST_ERROR);
}

// Status SendInputBufferForDecode(int index, int offset, int size, long time, unsigned flags)
static void ov_send_input(Cpu *c) {
    int index = (int)arg_x(c, 1), offset = (int)arg_x(c, 2), size = (int)arg_x(c, 3);
    int64_t time = (int64_t)arg_x(c, 4);
    unsigned flags = (unsigned)arg_x(c, 5);
    Movie *m = find(arg_x(c, 0));
    if (!m) PASS(c, MOVIE_SEND_INPUT);
    if (index < 0 || index >= IN_BUFS || offset < 0 || size < 0 || (int64_t)offset + size > IN_CAP) {
        ret_x(c, ST_ERROR);
        return;
    }
    TRACE("movie %d: input %d: %d bytes at +%d, time %lld us, flags %#x", m->id, index, size, offset, (long long)time,
          flags);
    Signals s = {0};
    plat_mutex_lock(&m->mu);
    if (g_raw && size > 0) raw_write(m, m->in[index] + offset, size);
    int st = ST_OK;
    if (!m->started || m->npending == IN_BUFS) st = ST_ERROR;
    else if (m->eos_in) {   // after end of stream: hand the buffer back
        m->in_free[m->nin_free++] = index;
        m->owed |= 1u << MOVIE_EV_INPUT;
    } else {
        m->pending[m->npending++] = (Pending){index, offset, size, time, flags};
        plat_cond_signal(&m->work);
    }
    collect(m, &s);
    plat_mutex_unlock(&m->mu);
    fire(c, &s);
    ret_x(c, (uint32_t)st);
}

// Status AcquireOutputBufferIndex(int *index, long *time, unsigned *flags, int *remaining)
static void ov_acquire_output(Cpu *c) {
    int *index = P(c, 1), *remaining = P(c, 4);
    int64_t *time = P(c, 2);
    unsigned *flags = P(c, 3);
    Movie *m = find(arg_x(c, 0));
    if (!m) PASS(c, MOVIE_ACQUIRE_OUTPUT);
    if (!index || !time || !flags || !remaining) { ret_x(c, ST_NULL); return; }
    Signals s = {0};
    plat_mutex_lock(&m->mu);
    *index = -1;
    *time = 0;
    *flags = 0;
    *remaining = 0;
    int st = ST_NO_OUTPUT;
    if (m->nready > 0) {
        Ready r = m->ready[0];
        memmove(m->ready, m->ready + 1, (size_t)--m->nready * sizeof *m->ready);
        *index = r.index;
        *time = r.time;
        *flags = r.flags;
        *remaining = m->nready;
        st = ST_OK;
    }
    collect(m, &s);
    plat_mutex_unlock(&m->mu);
    fire(c, &s);
    if (st == ST_OK) TRACE("movie %d: output %d, time %lld us, flags %#x", m->id, *index, (long long)*time, *flags);
    ret_x(c, (uint32_t)st);
}

static int get_output(Cpu *c, Movie *m, int index, uint64_t buf) {
    buf_set_range(c, buf, 0, 0);
    uint8_t *dst = (uint8_t *)(uintptr_t)rt_call(c, G.buf_base, 1, buf);
    uint64_t cap = rt_call(c, G.buf_capacity, 1, buf);
    int st = ST_ERROR, bytes = 0;
    plat_mutex_lock(&m->mu);
    if (index >= 0 && index < OUT_BUFS && m->out_held[index]) {
        bytes = m->out_bytes[index];
        if (!bytes) st = ST_OK;
        else if (dst && cap >= (uint64_t)bytes) {
            memcpy(dst, m->out[index], (size_t)bytes);
            st = ST_OK;
        } else {
            rt_log("movie %d: output buffer of %llu bytes at %p for a %d-byte frame", m->id, (unsigned long long)cap,
                   (void *)dst, bytes);
            bytes = 0;
        }
    }
    plat_mutex_unlock(&m->mu);
    if (st == ST_OK && bytes) buf_set_range(c, buf, 0, bytes);
    TRACE("movie %d: output %d copied to %p (%d bytes of %llu) -> %#x", m->id, index, (void *)dst, bytes,
          (unsigned long long)cap, st);
    return st;
}

// Status GetOutputBuffer(int index, Buffer *buffer)
static void ov_get_output(Cpu *c) {
    int index = (int)arg_x(c, 1);
    uint64_t buf = arg_x(c, 2);
    Movie *m = find(arg_x(c, 0));
    if (!m) PASS(c, MOVIE_GET_OUTPUT);
    ret_x(c, buf ? (uint32_t)get_output(c, m, index, buf) : ST_NULL);
}

// Status GetOutputBufferSize(int *size, int *count)
static void ov_get_output_size(Cpu *c) {
    int *size = P(c, 1), *count = P(c, 2);
    Movie *m = find(arg_x(c, 0));
    if (!m) PASS(c, MOVIE_GET_OUTPUT_SIZE);
    if (!size || !count) { ret_x(c, ST_NULL); return; }
    plat_mutex_lock(&m->mu);
    *count = 1;
    *size = m->configured ? frame_bytes(m) : 0;
    plat_mutex_unlock(&m->mu);
    ret_x(c, ST_OK);
}

// Status ReleaseOutputBufferIndex(int index)
static void ov_release_output(Cpu *c) {
    int index = (int)arg_x(c, 1);
    Movie *m = find(arg_x(c, 0));
    if (!m) PASS(c, MOVIE_RELEASE_OUTPUT);
    Signals s = {0};
    plat_mutex_lock(&m->mu);
    int st = ST_ERROR;
    if (index >= 0 && index < OUT_BUFS && m->out_held[index]) {
        int queued = 0;
        for (int i = 0; i < m->nready; i++) queued |= m->ready[i].index == index;
        if (!queued) {
            m->out_held[index] = 0;
            plat_cond_broadcast(&m->work);
            st = ST_OK;
        }
    }
    collect(m, &s);
    plat_mutex_unlock(&m->mu);
    fire(c, &s);
    ret_x(c, (uint32_t)st);
}

static void ov_get_last_error(Cpu *c) {
    Movie *m = find(arg_x(c, 0));
    if (!m) PASS(c, MOVIE_GET_LAST_ERROR);
    plat_mutex_lock(&m->mu);
    int e = m->last_error;
    plat_mutex_unlock(&m->mu);
    ret_x(c, (uint32_t)e);
}

static int output_format(Cpu *c, Movie *m, int index, uint64_t md) {
    plat_mutex_lock(&m->mu);
    int ok = index >= 0 && index < OUT_BUFS && m->out_held[index], w = m->w, h = m->h;
    plat_mutex_unlock(&m->mu);
    if (!ok) return ST_ERROR;
    set_format(c, w, h, md);
    return ST_OK;
}

// Status GetOutputBufferFormat(int index, MediaData *format)
static void ov_get_output_buffer_format(Cpu *c) {
    int index = (int)arg_x(c, 1);
    uint64_t md = arg_x(c, 2);
    Movie *m = find(arg_x(c, 0));
    if (!m) PASS(c, MOVIE_GET_OUTPUT_BUFFER_FORMAT);
    ret_x(c, md ? (uint32_t)output_format(c, m, index, md) : ST_NULL);
}

// Status GetOutputBuffer(int index, Buffer *buffer, MediaData *format)
static void ov_get_output_md(Cpu *c) {
    int index = (int)arg_x(c, 1);
    uint64_t buf = arg_x(c, 2), md = arg_x(c, 3);
    Movie *m = find(arg_x(c, 0));
    if (!m) PASS(c, MOVIE_GET_OUTPUT_MD);
    if (!buf && !md) { ret_x(c, ST_NULL); return; }
    int st = md ? output_format(c, m, index, md) : ST_OK;
    if (st == ST_OK && buf) st = get_output(c, m, index, buf);
    ret_x(c, (uint32_t)st);
}

static const GuestFn g_entries[MOVIE_ENTRIES] = {
    ov_ctor, ov_d2, ov_d1, ov_d0, ov_configure, ov_register_events, ov_get_output_format, ov_start, ov_stop, ov_reset,
    ov_flush, ov_acquire_input, ov_get_input, ov_send_input, ov_acquire_output, ov_get_output, ov_get_output_size,
    ov_release_output, ov_get_last_error, ov_get_output_md, ov_get_output_buffer_format};

static uint64_t need(const char *name) {
    uint64_t a = ldr_symbol(name);
    if (!a) rt_fatal("movie: guest symbol %s is not loaded", name);
    return a;
}

// Before hostfn_seal: the entry of the event thread.
void movie_register(void) { g_sig_entry = hostfn_register("<movie event thread>", signaller); }

// After hostfn_seal (the dispatch table exists): resolve the guest helpers and reroute the movie::Decoder entries.
void movie_install(void) {
    const char *e = plat_getenv("FF_MOVIE_HOST");
    if (e && !strcmp(e, "0")) {
        rt_log("movie: FF_MOVIE_HOST=0: VP9 movies run on the library (no picture)");
        return;
    }
    plat_mutex_init(&g_lock);
    plat_mutex_init(&g_sig_mu);
    plat_cond_init(&g_sig_cv);
    if (!g_sig_entry) rt_fatal("movie: movie_register was not called before hostfn_seal");
#ifdef FF_PS4
    g_threads = env_int("FF_MOVIE_THREADS", 3);
#else
    g_threads = env_int("FF_MOVIE_THREADS", 4);
#endif
    if (g_threads < 1) g_threads = 1;
    g_trace = env_int("FF_MOVIE_LOG", 0);
    g_dump = plat_getenv("FF_MOVIE_DUMP");
    g_dump_every = env_int("FF_MOVIE_DUMP_EVERY", 120);
    if (g_dump_every < 1) g_dump_every = 1;
    if (g_dump && !*g_dump) g_dump = NULL;
    if (g_dump) plat_mkdir_p(g_dump);
    g_raw = plat_getenv("FF_MOVIE_RAW");
    if (g_raw && !*g_raw) g_raw = NULL;
    if (g_raw) plat_mkdir_p(g_raw);
    G.signal_event = need("_ZN2nn2os11SignalEventEPNS0_9EventTypeE");
    G.buf_set_range = need("_ZN5movie6Buffer8SetRangeEii");
    G.buf_set_data = need("_ZN5movie6Buffer18SetDataAndCapacityEPvm");
    G.buf_base = need("_ZNK5movie6Buffer4BaseEv");
    G.buf_capacity = need("_ZNK5movie6Buffer8CapacityEv");
    G.md_find_int32 = need("_ZNK5movie9MediaData9FindInt32EPKcPi");
    G.md_find_string = need("_ZNK5movie9MediaData10FindStringEPKcPS2_");
    G.md_set_int32 = need("_ZN5movie9MediaData8SetInt32EPKci");
    G.md_set_rect = need("_ZN5movie9MediaData7SetRectEPKciiii");
    G.md_set_string = need("_ZN5movie9MediaData9SetStringEPKcS2_");
    G.vptr = need("_ZTVN5movie7DecoderE") + 0x10;
    G.create_thread = need("_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mi");
    G.start_thread = need("_ZN2nn2os11StartThreadEPNS0_10ThreadTypeE");
    G.set_thread_name = need("_ZN2nn2os13SetThreadNameEPNS0_10ThreadTypeEPKc");
    G.aligned_alloc = need("aligned_alloc");
    // Entries that share an address (D1/D2 are often one function) are rerouted once; each keeps the original.
    uint64_t addr[MOVIE_ENTRIES];
    for (int i = 0; i < MOVIE_ENTRIES; i++) {
        addr[i] = need(movie_symbols[i]);
        int k = 0;
        while (k < i && addr[k] != addr[i]) k++;
        if (k < i) {
            G.orig[i] = G.orig[k];
            continue;
        }
        G.orig[i] = rt_dispatch_lookup(addr[i]);
        if (!G.orig[i]) rt_fatal("movie: %s at %#llx is not a lifted function", movie_symbols[i], (unsigned long long)addr[i]);
        if (!rt_dispatch_reroute(addr[i], g_entries[i])) rt_fatal("movie: cannot reroute %s", movie_symbols[i]);
    }
    // D1 and D2 at one address: both behave the same (no virtual bases), so ov_d2 serves both.
    rt_log("movie: movie::Decoder runs on the host for VP9 (libavcodec %s, %d threads per decoder%s%s)",
           av_version_info(), g_threads, g_dump ? ", frames dumped to " : "", g_dump ? g_dump : "");
}
#endif
