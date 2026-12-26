// Host services FF Resonance's SDK reaches through sm: during start-up: lm, apm, appletOE, aoc:u, ectx:aw, pctl*,
// time:u, set, set:sys, nifm:u, bsd:s and acc:u0 (fsp-srv is in fs.c). Reply values follow the recorded Switch replies
// (build/live-linux/ipc_ref/services.md, decoded from build/resume-bulk/init_layout.h); the interfaces and command ids
// are Horizon's public ones (switchbrew). Commands nobody has seen the game send stop with a named fatal
// (ipc_unimplemented), so a gap shows up as a clear log line instead of a fake success.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ff_cfg.h"
#include "ipc.h"

#define OK 0u
#define AM_NO_MESSAGE RT_RESULT(128, 3)      // 0x680
#define AM_NO_DATA RT_RESULT(128, 2)         // 0x480: PopLaunchParameter with nothing queued (recorded)
#define AM_OUT_OF_BOUNDS RT_RESULT(128, 503)
static const uint64_t USER_ID[2] = {0x00000019c0de9500ull, 0};   // a made-up acc:u0 uid

static void log_cmd(IpcObject *o, const IpcRequest *rq, const char *what) {
    if (rt_trace & RT_TRACE_IPC) rt_log("svc %s: %s", o->name, what);
    (void)rq;
}

static IpcObject *obj(const char *name, IpcHandler h) { return ipc_object_new(name, h, NULL, NULL); }

// A service object whose commands in `ok` succeed with no output; anything else is unimplemented.
static int in_list(uint32_t cmd, const uint32_t *ok, int n) {
    for (int i = 0; i < n; i++)
        if (ok[i] == cmd) return 1;
    return 0;
}
#define OK_LIST(...) static const uint32_t ok_[] = {__VA_ARGS__}; \
    if (in_list(rq->cmd, ok_, (int)(sizeof ok_ / sizeof *ok_))) return;

// One writable event per purpose, created on first use; each query hands out a new readable handle.
static uint32_t event_w(uint32_t *slot, int signaled) {
    if (!*slot) {
        *slot = kern_event_new();
        if (signaled) kern_event_signal(*slot);
    }
    return *slot;
}

// ---------------------------------------------------------------- lm
static void lm_logger(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: {   // Log(A buffer: LogPacket header 0x18 bytes, then TLV fields; field 2 is the message text)
        IpcBuffer b = ipc_in_buf(rq, 0);
        if (b.size > 0x18 && b.size < 0x10000) {
            const uint8_t *p = ipc_guest(b.addr, b.size), *e = p + b.size;
            p += 0x18;
            while (p + 2 <= e) {
                uint8_t key = p[0];
                uint32_t len = 0;
                int shift = 0, i = 1;
                while (p + i < e) {   // ULEB128 length
                    len |= (uint32_t)(p[i] & 0x7f) << shift;
                    shift += 7;
                    if (!(p[i++] & 0x80)) break;
                }
                p += i;
                if (p + len > e) break;
                if (key == 2 && len) rt_logf("[lm] %.*s%s", (int)len, (const char *)p, p[len - 1] == '\n' ? "" : "\n");
                p += len;
            }
        }
        return;
    }
    case 1: return;   // SetDestination
    default: ipc_unimplemented(o, rq, rs);
    }
}

static void lm_service(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: ipc_out_object(rs, obj("lm>ILogger", lm_logger)); return;   // OpenLogger(pid)
    default: ipc_unimplemented(o, rq, rs);
    }
}

// ---------------------------------------------------------------- apm
static void apm_session(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0:   // SetPerformanceConfiguration(u32 mode, u32 config)
        rt_log("apm: SetPerformanceConfiguration(%u, %#x)", ipc_u32(rq, 0), ipc_u32(rq, 4));
        return;
    case 1: ipc_out_u32(rs, ipc_u32(rq, 0) ? 0x00010001u : 0x00020004u); return;   // GetPerformanceConfiguration
    case 2: return;                                                                  // SetCpuOverclockEnabled
    default: ipc_unimplemented(o, rq, rs);
    }
}

static void apm_service(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: ipc_out_object(rs, obj("apm>ISession", apm_session)); return;   // OpenSession
    case 1: ipc_out_u32(rs, !ff_handheld()); return;                          // GetPerformanceMode: boost (docked)
    case 6: ipc_out_u32(rs, 0); return;                                       // IsCpuOverclockEnabled
    default: ipc_unimplemented(o, rq, rs);
    }
}

// ---------------------------------------------------------------- appletOE
static PlatMutex g_am_lock;
static uint32_t g_am_msgs[16], g_am_nmsgs;
static uint32_t ev_am_message, ev_am_suspend, ev_am_gpu_error, ev_am_210, ev_am_launchable, ev_am_resolution,
    ev_am_friend, ev_am_notify;

static void am_push(uint32_t msg) {
    plat_mutex_lock(&g_am_lock);
    if (g_am_nmsgs < 16) g_am_msgs[g_am_nmsgs++] = msg;
    kern_event_signal(event_w(&ev_am_message, 0));
    plat_mutex_unlock(&g_am_lock);
}

static void am_common(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: ipc_out_copy(rs, kern_event_readable(event_w(&ev_am_message, 0))); return;   // GetEventHandle
    case 1: {   // ReceiveMessage
        plat_mutex_lock(&g_am_lock);
        if (!g_am_nmsgs) {
            rs->result = AM_NO_MESSAGE;
            kern_event_clear(event_w(&ev_am_message, 0));
        } else {
            uint32_t m = g_am_msgs[0];
            memmove(g_am_msgs, g_am_msgs + 1, --g_am_nmsgs * 4);
            if (!g_am_nmsgs) kern_event_clear(event_w(&ev_am_message, 0));
            ipc_out_u32(rs, m);
            rt_log("appletOE: ReceiveMessage -> %u", m);
        }
        plat_mutex_unlock(&g_am_lock);
        return;
    }
    case 5: ipc_out_u32(rs, !ff_handheld()); return;   // GetOperationMode: console (docked) as recorded; render_mode=handheld 0
    case 6: ipc_out_u32(rs, !ff_handheld()); return;   // GetPerformanceMode: boost as recorded; handheld normal
    case 8: ipc_out_u32(rs, 0); return;   // GetBootMode
    case 9: ipc_out_u32(rs, 1); return;   // GetCurrentFocusState: in focus, as recorded
    case 50: ipc_out_u32(rs, 0); return;  // IsVrModeEnabled
    case 60: {                            // GetDefaultDisplayResolution
        int dw, dh;
        ff_display_size(&dw, &dh);
        int32_t wh[2] = {dw, dh};
        ipc_out(rs, wh, 8);
        return;
    }
    case 61: ipc_out_copy(rs, kern_event_readable(event_w(&ev_am_resolution, 0))); return;
    case 66: return;                      // SetCpuBoostMode
    case 300: ipc_out_u32(rs, 1); return; // GetSettingsPlatformRegion: global
    case 900: return;                     // SetRequestExitToLibraryAppletAtExecuteNextProgramEnabled
    default: ipc_unimplemented(o, rq, rs);
    }
}

static void am_self(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 9: ipc_out_copy(rs, kern_event_readable(event_w(&ev_am_launchable, 1))); return;
    case 40: ipc_out_u64(rs, 1); return;   // CreateManagedDisplayLayer
    case 44: ipc_out_u64(rs, 2); return;   // CreateManagedDisplaySeparableLayer: recorded one u64, 2
    case 69: ipc_out_u32(rs, 0); return;   // IsAutoSleepDisabled
    case 91: ipc_out_copy(rs, kern_event_readable(event_w(&ev_am_suspend, 0))); return;   // accumulated suspend event
    case 13:
        log_cmd(o, rq, "SetFocusHandlingMode");
        return;
    }
    // Exit, Lock/UnlockExit, screenshot/notification/focus settings, idle-time and auto-sleep switches, album options
    OK_LIST(1, 2, 10, 11, 12, 14, 15, 16, 19, 50, 51, 60, 61, 62, 65, 68, 72, 80, 100, 110, 120)
    ipc_unimplemented(o, rq, rs);
}

static void am_window(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 1: ipc_out_u64(rs, 1); return;   // GetAppletResourceUserId (recorded 1)
    case 10: return;                      // AcquireForegroundRights
    default: ipc_unimplemented(o, rq, rs);
    }
}

static void am_audio(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    float one = 1.0f;
    switch (rq->cmd) {
    case 0: case 3: case 4: return;          // SetExpectedMasterVolume, ChangeMainAppletMasterVolume, SetTransparentVolumeRate
    case 1: case 2: IPC_OUT(rs, one); return;   // Get{Main,Library}AppletExpectedMasterVolume
    default: ipc_unimplemented(o, rq, rs);
    }
}

static void am_display(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) { ipc_unimplemented(o, rq, rs); }
static void am_debug(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) { ipc_unimplemented(o, rq, rs); }

// Storages carry the text of a restarted program from the old process to the new one: the game restarts itself after a
// change of its language (nn::account::PushOpenUsers, then nn::oe::ExecuteProgram with its command line).
#define STORAGE_MAX 0x1000u   // nn::oe::ExecuteProgram passes no more
#define RESTART_MAGIC 0x31545352u   // "RST1"
typedef struct { uint32_t size; uint8_t data[STORAGE_MAX]; } AmStorage;
static AmStorage g_am_channel;   // the user channel: what the next program (or this one, after a restart) reads
static int g_am_channel_full;

static void am_storage_accessor(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    AmStorage *s = o->state;
    switch (rq->cmd) {
    case 0: ipc_out_u64(rs, s->size); return;   // GetSize
    case 10: case 11: {                         // Write(offset; A/X data), Read(offset; B/C data)
        IpcBuffer b = rq->cmd == 10 ? ipc_in_buf(rq, 0) : ipc_out_buf(rq, 0);
        uint64_t off = ipc_u64(rq, 0);
        if (off > s->size || b.size > s->size - off) {
            rt_log("appletOE: storage of %u bytes: %#llx bytes at %#llx refused", s->size, (unsigned long long)b.size,
                   (unsigned long long)off);
            rs->result = AM_OUT_OF_BOUNDS;
            return;
        }
        if (!b.size) return;
        if (rq->cmd == 10) memcpy(s->data + off, ipc_guest(b.addr, b.size), b.size);
        else memcpy(ipc_guest(b.addr, b.size), s->data + off, b.size);
        return;
    }
    default: ipc_unimplemented(o, rq, rs);
    }
}

static void am_storage(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: {   // Open -> IStorageAccessor (the storage's bytes are copied at the hand-over, so it needs no reference)
        ipc_out_object(rs, ipc_object_new("appletOE>IStorageAccessor", am_storage_accessor, o->state, NULL));
        return;
    }
    default: ipc_unimplemented(o, rq, rs);
    }
}

static IpcObject *am_storage_new(uint32_t size, const void *data) {
    AmStorage *s = calloc(1, sizeof *s);
    if (!s) rt_fatal("appletOE: storage allocation");
    s->size = size;
    if (data) memcpy(s->data, data, size);
    return ipc_object_new("appletOE>IStorage", am_storage, s, NULL);   // (never freed: a few in a session)
}

static void am_creator(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 10: {   // CreateStorage(size)
        uint64_t size = ipc_u64(rq, 0);
        if (size > STORAGE_MAX) {
            rt_log("appletOE: a storage of %#llx bytes refused", (unsigned long long)size);
            rs->result = AM_OUT_OF_BOUNDS;
            return;
        }
        ipc_out_object(rs, am_storage_new((uint32_t)size, NULL));
        return;
    }
    default: ipc_unimplemented(o, rq, rs);
    }
}

static void restart_path(char *p, size_t n) { snprintf(p, n, "%s/restart.bin", rt_config()->save); }

// What the last process left for this one; the file is gone after that, so a later normal start gets nothing.
static void restart_read(void) {
    char path[1200];
    uint32_t h[2] = {0, 0};
    restart_path(path, sizeof path);
    PlatFile *f = plat_open(path, 0);
    if (!f) return;
    if (plat_pread(f, h, 8, 0) == 8 && h[0] == RESTART_MAGIC && h[1] <= STORAGE_MAX &&
        plat_pread(f, g_am_channel.data, h[1], 8) == (int64_t)h[1]) {
        g_am_channel.size = h[1];
        g_am_channel_full = h[1] != 0;
        rt_log("restart: started again by the game, %u bytes passed on", h[1]);
    }
    plat_close(f);
    plat_remove(path);
}

static void restart_program(uint32_t kind, uint64_t value) {
    char path[1200];
    uint32_t h[2] = {RESTART_MAGIC, g_am_channel_full ? g_am_channel.size : 0};
    rt_log("restart: the game starts itself again (program %u:%llu, %u bytes to pass on)", kind, (unsigned long long)value,
           h[1]);
    restart_path(path, sizeof path);
    PlatFile *f = plat_open(path, 1);
    if (f) {
        plat_truncate(f, 0);
        plat_pwrite(f, h, 8, 0);
        plat_pwrite(f, g_am_channel.data, h[1], 8);
        plat_close(f);
    } else rt_log("restart: cannot write %s", path);
    plat_restart();
    // Refused: the game would wait for its end for good. Its settings are saved, so closing it is what is left.
    rt_log("restart: refused; closing the game (start it again by hand)");
    plat_exit(0);
}
static void am_winding(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) { ipc_unimplemented(o, rq, rs); }

static void am_functions(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 1:   // PopLaunchParameter(kind): 1 the user channel, 2 PreselectedUser (recorded 0x480: nothing queued)
        if (ipc_u32(rq, 0) != 1 || !g_am_channel_full) {
            rs->result = AM_NO_DATA;
            return;
        }
        g_am_channel_full = 0;
        ipc_out_object(rs, am_storage_new(g_am_channel.size, g_am_channel.data));
        return;
    case 120: restart_program(ipc_u32(rq, 0), ipc_u64(rq, 8)); return;   // ExecuteProgram(kind, value)
    case 121: g_am_channel_full = 0; return;   // ClearUserChannel
    case 122: {                                // UnpopToUserChannel(IStorage)
        IpcObject *s = ipc_in_object(rq, 0);
        if (!s || s->handler != am_storage) {
            rt_log("appletOE: UnpopToUserChannel without a storage");
            return;
        }
        g_am_channel = *(AmStorage *)s->state;
        g_am_channel_full = 1;
        return;
    }
    case 20: ipc_out_u64(rs, 0); return;   // EnsureSaveData(uid) -> required size 0
    case 21: {                             // GetDesiredLanguage -> "en-US"
        uint64_t code = 0;
        memcpy(&code, "en-US", 5);
        ipc_out_u64(rs, code);
        return;
    }
    case 22: return;                       // SetTerminateResult
    case 23: {                             // GetDisplayVersion
        char v[16] = "1.0.1";
        ipc_out(rs, v, 16);
        return;
    }
    case 25: ipc_out_u64(rs, 0); return;   // ExtendSaveData -> required size
    case 26: {                             // GetSaveDataSize -> size, journal size
        uint64_t s[2] = {0x4000000, 0x4000000};
        ipc_out(rs, s, 16);
        return;
    }
    case 40: ipc_out_u32(rs, 0); return;   // NotifyRunning -> u8
    case 50: {                             // GetPseudoDeviceId
        uint64_t id[2] = {0x46465253ull, 0x4c495645ull};
        ipc_out(rs, id, 16);
        return;
    }
    case 130: ipc_out_copy(rs, kern_event_readable(event_w(&ev_am_gpu_error, 0))); return;   // GPU error event
    case 210: ipc_out_copy(rs, kern_event_readable(event_w(&ev_am_210, 0))); return;   // event (recorded P13)
    case 140: ipc_out_copy(rs, kern_event_readable(event_w(&ev_am_friend, 0))); return;   // friend invitation event
    case 150: ipc_out_copy(rs, kern_event_readable(event_w(&ev_am_notify, 0))); return;
    case 1001: case 1002: return;
    }
    // SetGamePlayRecordingState, InitializeGamePlayRecording, EnableApplicationCrashReport, copyright frame buffer,
    // screenshot and media playback switches
    OK_LIST(66, 67, 68, 90, 100, 101, 102, 123, 124)
    ipc_unimplemented(o, rq, rs);
}

static void am_proxy(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: ipc_out_object(rs, obj("appletOE>ICommonStateGetter", am_common)); return;
    case 1: ipc_out_object(rs, obj("appletOE>ISelfController", am_self)); return;
    case 2: ipc_out_object(rs, obj("appletOE>IWindowController", am_window)); return;
    case 3: ipc_out_object(rs, obj("appletOE>IAudioController", am_audio)); return;
    case 4: ipc_out_object(rs, obj("appletOE>IDisplayController", am_display)); return;
    case 10: ipc_out_object(rs, obj("appletOE>IProcessWindingController", am_winding)); return;
    case 11: ipc_out_object(rs, obj("appletOE>ILibraryAppletCreator", am_creator)); return;
    case 20: ipc_out_object(rs, obj("appletOE>IApplicationFunctions", am_functions)); return;
    case 1000: ipc_out_object(rs, obj("appletOE>IDebugFunctions", am_debug)); return;
    default: ipc_unimplemented(o, rq, rs);
    }
}

static void am_service(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0:   // OpenApplicationProxy(pid, copy current process)
        ipc_out_object(rs, obj("appletOE>IApplicationProxy", am_proxy));
        return;
    default: ipc_unimplemented(o, rq, rs);
    }
}

// ---------------------------------------------------------------- aoc:u
static uint32_t ev_aoc;
static void aoc_service(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: case 2: ipc_out_u32(rs, 0); return;   // CountAddOnContent(ByApplicationId): none (recorded 0)
    case 1: case 3: ipc_out_u32(rs, 0); return;   // ListAddOnContent: 0 entries (recorded)
    case 5: ipc_out_u64(rs, RT_PROGRAM_ID + 0x1000); return;   // GetAddOnContentBaseId
    case 7: return;                               // PrepareAddOnContent
    case 8: case 10: ipc_out_copy(rs, kern_event_readable(event_w(&ev_aoc, 0))); return;   // list changed event
    case 50: return;                              // CheckAddOnContentMountStatus
    default: ipc_unimplemented(o, rq, rs);
    }
}

// ---------------------------------------------------------------- ectx:aw
static void ectx_registrar(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: return;   // Complete
    default: ipc_unimplemented(o, rq, rs);
    }
}
static void ectx_service(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: ipc_out_object(rs, obj("ectx:aw>IContextRegistrar", ectx_registrar)); return;   // CreateContextRegistrar
    default: ipc_unimplemented(o, rq, rs);
    }
}

// ---------------------------------------------------------------- pctl
static uint32_t ev_pctl;
static void pctl_parental(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 1: return;                      // Initialize
    case 1001: case 1002: case 1003: case 1004: case 1005: case 1007: case 1008: case 1009: case 1010: case 1011:
    case 1013: case 1014: return;        // Check*/Confirm* permissions: allowed
    case 1006: case 1031: ipc_out_u32(rs, 0); return;   // IsRestrictionTemporaryUnlocked / IsRestrictionEnabled
    case 1032: ipc_out_u32(rs, 0); return;   // GetSafetyLevel
    case 1035: ipc_out_u32(rs, 0); return;   // GetCurrentSettings
    case 1039: ipc_out_u32(rs, 0); return;   // GetFreeCommunicationApplicationListCount
    case 1403: ipc_out_u32(rs, 0); return;   // IsPairingActive
    case 1432: ipc_out_copy(rs, kern_event_readable(event_w(&ev_pctl, 0))); return;   // GetSynchronizationEvent
    case 1451: case 1452: case 1453: case 1454: case 1455: case 1456: case 1457: case 1458: ipc_out_u64(rs, 0); return;
    default: ipc_unimplemented(o, rq, rs);
    }
}
static void pctl_service(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: case 1: ipc_out_object(rs, obj("pctl>IParentalControlService", pctl_parental)); return;
    default: ipc_unimplemented(o, rq, rs);
    }
}

// ---------------------------------------------------------------- time:u
// Shared memory (0x1000): the steady clock context at 0x00, the local and network system clock contexts at 0x38 and
// 0x80, each a lock-free pair {u32 counter; pad; value[2]}. The recording's page (init_layout.h clock_data) holds
// the system clock offset 1704067200 with source id 1 at both; here the offset is the host's wall clock.
static RtShmem g_time_shm = {0x1000, NULL, 0, "time"};
static const uint64_t TIME_SOURCE[2] = {1, 0};

static int64_t steady_seconds(void) { return (int64_t)(plat_now_ns() / 1000000000ull); }
static int64_t g_time_offset;   // posix seconds - steady seconds

static void time_init(void) {
    if (g_time_shm.staging) return;
    g_time_shm.staging = calloc(1, 0x1000);
    g_time_offset = (int64_t)plat_wall_s() - steady_seconds();
    uint8_t *p = g_time_shm.staging;
    // steady clock context: internal offset 0 (ns), source id
    memcpy(p + 0x08 + 8, TIME_SOURCE, 16);
    memcpy(p + 0x20 + 8, TIME_SOURCE, 16);
    for (int k = 0; k < 2; k++) {
        uint64_t base = k ? 0x88 : 0x40;
        for (int v = 0; v < 2; v++) {
            uint8_t *c = p + base + 0x20 * v;
            memcpy(c, &g_time_offset, 8);      // SystemClockContext.offset
            memset(c + 8, 0, 8);               // time point 0 on the steady clock
            memcpy(c + 16, TIME_SOURCE, 16);
        }
    }
}

static void write_clock_context(IpcResponse *rs) {
    uint8_t c[0x20] = {0};
    memcpy(c, &g_time_offset, 8);
    memcpy(c + 16, TIME_SOURCE, 16);
    ipc_out(rs, c, 0x20);
}

static void time_system_clock(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: ipc_out_u64(rs, (uint64_t)(g_time_offset + steady_seconds())); return;   // GetCurrentTime
    case 2: write_clock_context(rs); return;                                        // GetSystemClockContext
    case 1: case 3: return;                                                         // SetCurrentTime, SetContext
    case 4: ipc_out_u32(rs, 1); return;                                             // GetOperationEventReadableHandle
    default: ipc_unimplemented(o, rq, rs);
    }
}

static void time_steady_clock(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: {   // GetCurrentTimePoint
        uint8_t t[0x18];
        int64_t s = steady_seconds();
        memcpy(t, &s, 8);
        memcpy(t + 8, TIME_SOURCE, 16);
        ipc_out(rs, t, 0x18);
        return;
    }
    case 2: case 200: ipc_out_u64(rs, 0); return;   // GetTestOffset, GetInternalOffset
    case 100: ipc_out_u64(rs, (uint64_t)(g_time_offset + steady_seconds())); return;   // GetRtcValue
    default: ipc_unimplemented(o, rq, rs);
    }
}

static void calendar(int64_t t, uint8_t out[0x20]) {
    time_t tt = (time_t)t;
    struct tm tm;
    gmtime_r(&tt, &tm);
    memset(out, 0, 0x20);
    uint16_t year = (uint16_t)(tm.tm_year + 1900);
    memcpy(out, &year, 2);
    out[2] = (uint8_t)(tm.tm_mon + 1);
    out[3] = (uint8_t)tm.tm_mday;
    out[4] = (uint8_t)tm.tm_hour;
    out[5] = (uint8_t)tm.tm_min;
    out[6] = (uint8_t)tm.tm_sec;
    uint32_t wday = (uint32_t)tm.tm_wday, yday = (uint32_t)tm.tm_yday;
    memcpy(out + 8, &wday, 4);
    memcpy(out + 12, &yday, 4);
    memcpy(out + 16, "UTC", 4);
}

static void time_zone(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: {   // GetDeviceLocationName -> LocationName (0x24)
        char n[0x24] = "UTC";
        ipc_out(rs, n, sizeof n);
        return;
    }
    case 1: return;                         // SetDeviceLocationName
    case 2: ipc_out_u32(rs, 1); return;     // GetTotalLocationNameCount
    case 3: {                               // LoadLocationNameList(u32 index, C buffer) -> count
        IpcBuffer b = ipc_out_buf(rq, 0);
        if (b.size >= 0x24) memcpy(ipc_guest(b.addr, 0x24), "UTC", 4);
        ipc_out_u32(rs, b.size >= 0x24 ? 1 : 0);
        return;
    }
    case 4: {                               // LoadTimeZoneRule(LocationName, B buffer 0x4000): UTC, no transitions
        IpcBuffer b = ipc_out_buf(rq, 0);
        if (b.size) memset(ipc_guest(b.addr, b.size), 0, b.size);
        return;
    }
    case 5: {                               // GetTimeZoneRuleVersion
        char v[0x10] = "2023c";
        ipc_out(rs, v, sizeof v);
        return;
    }
    case 100: case 101: {                   // ToCalendarTime(WithMyRule)(u64 posix) -> CalendarTime + additional info
        uint8_t out[0x20];
        calendar((int64_t)ipc_u64(rq, 0), out);
        ipc_out(rs, out, sizeof out);
        return;
    }
    case 201: case 202: {                   // ToPosixTime(WithMyRule)(CalendarTime, C buffer of s64) -> count
        const uint8_t *ct = ipc_arg(rq, 0, 8);
        struct tm tm = {0};
        uint16_t year;
        memcpy(&year, ct, 2);
        tm.tm_year = year - 1900;
        tm.tm_mon = ct[2] - 1;
        tm.tm_mday = ct[3];
        tm.tm_hour = ct[4];
        tm.tm_min = ct[5];
        tm.tm_sec = ct[6];
        int64_t t = (int64_t)timegm(&tm);
        IpcBuffer b = ipc_out_buf(rq, 0);
        if (b.size >= 8) memcpy(ipc_guest(b.addr, 8), &t, 8);
        ipc_out_u32(rs, b.size >= 8 ? 1 : 0);
        return;
    }
    default: ipc_unimplemented(o, rq, rs);
    }
}

static uint32_t ev_time_net;
static void time_service(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    time_init();
    switch (rq->cmd) {
    case 0: ipc_out_object(rs, obj("time>ISystemClock(user)", time_system_clock)); return;
    case 1: ipc_out_object(rs, obj("time>ISystemClock(network)", time_system_clock)); return;
    case 2: ipc_out_object(rs, obj("time>ISteadyClock", time_steady_clock)); return;
    case 3: ipc_out_object(rs, obj("time>ITimeZoneService", time_zone)); return;
    case 4: ipc_out_object(rs, obj("time>ISystemClock(local)", time_system_clock)); return;
    case 5: ipc_out_object(rs, obj("time>ISystemClock(ephemeral)", time_system_clock)); return;
    case 20: ipc_out_copy(rs, kern_shmem_new(&g_time_shm)); return;   // GetSharedMemoryNativeHandle
    case 30: ipc_out_copy(rs, kern_event_readable(event_w(&ev_time_net, 0))); return;
    case 100: ipc_out_u32(rs, 0); return;   // IsStandardUserSystemClockAutomaticCorrectionEnabled
    case 300: ipc_out_u64(rs, (uint64_t)g_time_offset); return;   // CalculateMonotonicSystemClockBaseTimePoint
    default: ipc_unimplemented(o, rq, rs);
    }
}

// ---------------------------------------------------------------- set, set:sys
static void set_service(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    uint64_t en_us = 0;
    memcpy(&en_us, "en-US", 5);
    switch (rq->cmd) {
    case 0: return;                                   // GetLanguageCode? (set:) / SetLanguageCode (set:sys)
    case 1: case 5: {                                 // GetAvailableLanguageCodes(2)(C/B buffer) -> count
        IpcBuffer b = ipc_out_buf(rq, 0);
        if (b.size >= 8) memcpy(ipc_guest(b.addr, 8), &en_us, 8);
        ipc_out_u32(rs, b.size >= 8 ? 1 : 0);
        return;
    }
    case 2: ipc_out_u64(rs, en_us); return;           // MakeLanguageCode
    case 3: ipc_out_u64(rs, en_us); return;           // GetLanguageCode / GetFirmwareVersion2 on set:sys (below)
    case 4: ipc_out_u32(rs, 1); return;               // GetRegionCode: Usa
    case 6: case 7: ipc_out_u32(rs, 1); return;       // GetAvailableLanguageCodeCount(2)
    case 8: ipc_out_u32(rs, 0); return;               // GetQuestFlag
    default: ipc_unimplemented(o, rq, rs);
    }
}

static void set_sys_service(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 3: case 4: {   // GetFirmwareVersion(2)(C buffer 0x100)
        IpcBuffer b = ipc_out_buf(rq, 0);
        if (b.size >= 0x100) {
            uint8_t *v = ipc_guest(b.addr, 0x100);
            memset(v, 0, 0x100);
            v[0] = 18, v[1] = 0, v[2] = 0;   // 18.0.0
            strcpy((char *)v + 0x68, "18.0.0");
            strcpy((char *)v + 0x80, "18.0.0-1.0");
        }
        return;
    }
    case 23: ipc_out_u32(rs, 0); return;   // GetColorSetId
    default: ipc_unimplemented(o, rq, rs);
    }
}

// ---------------------------------------------------------------- nifm:u (no network)
static uint32_t ev_nifm[2];
static void nifm_request(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: ipc_out_u32(rs, 1); return;   // GetRequestState: 1 free (not submitted)
    case 1: rs->result = RT_RESULT(110, 3400); return;   // GetResult: not connected
    case 2:                               // GetSystemEventReadableHandles
        ipc_out_copy(rs, kern_event_readable(event_w(&ev_nifm[0], 0)));
        ipc_out_copy(rs, kern_event_readable(event_w(&ev_nifm[1], 0)));
        return;
    }
    OK_LIST(3, 4, 6, 8, 11, 21)   // Cancel, Submit, SetRequirement*, SetConnectionConfirmationOption, ...
    ipc_unimplemented(o, rq, rs);
}

static void nifm_general(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 1: ipc_out_u32(rs, 1); return;                                         // GetClientId
    case 4: ipc_out_object(rs, obj("nifm>IRequest", nifm_request)); return;    // CreateRequest
    case 12: rs->result = RT_RESULT(110, 300); return;                         // GetCurrentIpAddress: none
    case 18: rs->result = RT_RESULT(110, 300); return;                         // GetInternetConnectionStatus
    case 21: ipc_out_u32(rs, 0); return;                                       // IsAnyInternetRequestAccepted
    case 22: ipc_out_u32(rs, 0); return;                                       // IsAnyForegroundRequestAccepted
    default: ipc_unimplemented(o, rq, rs);
    }
}

static void nifm_service(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 4: case 5: ipc_out_object(rs, obj("nifm>IGeneralService", nifm_general)); return;   // CreateGeneralService(Old)
    default: ipc_unimplemented(o, rq, rs);
    }
}

// ---------------------------------------------------------------- bsd:s (no network: sockets fail with ENETDOWN)
static void bsd_service(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: ipc_out_u64(rs, 0); return;   // RegisterClient(config, pid, transfer memory) -> u64 0 (recorded)
    case 1: return;                       // StartMonitoring (recorded rc 0)
    default: {
        int32_t r[2] = {-1, 50};          // ret, errno ENETDOWN
        rt_log("bsd:s command %u: no network (ENETDOWN)", rq->cmd);
        ipc_out(rs, r, 8);
        return;
    }
    }
}

// ---------------------------------------------------------------- acc:u0
static void acc_profile(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: case 1: {   // Get(B UserData 0x80) / GetBase -> ProfileBase {uid, u64 timestamp, nickname[0x21]}
        uint8_t base[0x38] = {0};
        memcpy(base, USER_ID, 16);
        strcpy((char *)base + 0x18, "Player");
        ipc_out(rs, base, sizeof base);
        if (rq->cmd == 0) {
            IpcBuffer b = ipc_out_buf(rq, 0);
            if (b.size) memset(ipc_guest(b.addr, b.size), 0, b.size);
        }
        return;
    }
    case 10: ipc_out_u32(rs, 0); return;   // GetImageSize
    case 11: ipc_out_u32(rs, 0); return;   // LoadImage
    default: ipc_unimplemented(o, rq, rs);
    }
}

static void acc_manager(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: return;                                   // CheckAvailability
    case 1: ipc_out_u64(rs, USER_ID[0]); return;      // GetAccountId
    case 160: return;                                 // StoreOpenContext (nn::account::PushOpenUsers): the user stays open
    default: ipc_unimplemented(o, rq, rs);
    }
}

static void acc_service(IpcObject *o, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: ipc_out_u32(rs, 1); return;   // GetUserCount
    case 1: ipc_out_u32(rs, 1); return;   // GetUserExistence (recorded 1)
    case 2: case 3: {                     // ListAllUsers / ListOpenUsers (C buffer of uids)
        IpcBuffer b = ipc_out_buf(rq, 0);
        if (b.size >= 16) {
            memset(ipc_guest(b.addr, b.size), 0, b.size);
            memcpy(ipc_guest(b.addr, 16), USER_ID, 16);
        }
        return;
    }
    case 4: case 51: ipc_out(rs, USER_ID, 16); return;   // GetLastOpenedUser, TrySelectUserWithoutInteraction
    case 5: ipc_out_object(rs, obj("acc>IProfile", acc_profile)); return;
    case 50: ipc_out_u32(rs, 0); return;  // IsUserRegistrationRequestPermitted
    case 100: case 140: case 160: return; // InitializeApplicationInfo(V0/V2) (recorded ok)
    case 110: case 111: return;           // StoreSaveDataThumbnail, ClearSaveDataThumbnail
    case 130:                             // LoadOpenContext(uid): the user is open (asked live after nvdrv)
        ipc_out_object(rs, obj("acc>IManagerForApplication", acc_manager));   // PushOpenUsers calls it
        return;
    case 101: ipc_out_object(rs, obj("acc>IManagerForApplication", acc_manager)); return;
    case 131: case 141: {                 // ListOpenContextStoredUsers, ListQualifiedUsers (C buffer)
        IpcBuffer b = ipc_out_buf(rq, 0);
        if (b.size >= 16) {
            memset(ipc_guest(b.addr, b.size), 0, b.size);
            memcpy(ipc_guest(b.addr, 16), USER_ID, 16);
        }
        return;
    }
    case 150: ipc_out_u32(rs, 0); return; // IsUserAccountSwitchLocked (recorded 0)
    default: ipc_unimplemented(o, rq, rs);
    }
}

// ---------------------------------------------------------------- sm: name table

void services_init(void) {
    void services_more_init(void);
    void ipc_selftest(const char *vectors);
    plat_mutex_init(&g_am_lock);
    am_push(15);   // FocusStateChanged: the first message the recorded ReceiveMessage returned
    time_init();
    restart_read();
    services_more_init();   // hid, vi, audio (services_hid.c)
    const char *t = plat_getenv("FF_IPC_SELFTEST");   // replay the recorded startup IPC and exit (test_ipc_conformance.c)
    if (t && *t) ipc_selftest(t);
}

IpcObject *services_open(const char *name) {
    static const struct { const char *name; IpcHandler h; } table[] = {
        {"lm", lm_service}, {"apm", apm_service}, {"apm:am", apm_service}, {"apm:sys", apm_service},
        {"appletOE", am_service}, {"aoc:u", aoc_service}, {"ectx:aw", ectx_service}, {"pctl", pctl_service},
        {"pctl:s", pctl_service}, {"pctl:a", pctl_service}, {"pctl:r", pctl_service}, {"time:u", time_service},
        {"time:a", time_service}, {"time:s", time_service}, {"set", set_service}, {"set:sys", set_sys_service},
        {"nifm:u", nifm_service}, {"bsd:s", bsd_service}, {"bsd:u", bsd_service}, {"acc:u0", acc_service},
    };
    for (unsigned i = 0; i < sizeof table / sizeof *table; i++)
        if (!strcmp(table[i].name, name)) return ipc_object_new(table[i].name, table[i].h, NULL, NULL);
    if (!strcmp(name, "fsp-srv")) return fs_open_service();
    IpcObject *services_open_more(const char *name);
    IpcObject *o = services_open_more(name);
    if (o) return o;
    return NULL;
}
