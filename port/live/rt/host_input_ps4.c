// PS4 controller sink (services_host.h host_input_pad): player 1's DualShock 4 through libScePad, as the game's
// docked Pro Controller. Replaces the weak default in services_host.c; FF_INPUT_SCRIPT presses still add on top
// (services_hid.c calls host_input_script after this).
//
// Face buttons (FF_PAD_LAYOUT):
//   system (default)  follow the console's "Enter button" setting (Settings > System; Japanese consoles: Circle)
//   cross             Cross = A (confirm), Circle = B (back), Triangle = X, Square = Y   (Western PS4 habit)
//   circle            Circle = A, Cross = B, Triangle = X, Square = Y   (the Switch's own positions: A is east)
// Other buttons: L1 = L, R1 = R, L2 = ZL, R2 = ZR (digital, or the trigger past FF_PAD_TRIGGER, default 64 of 255),
// L3 = left stick click, R3 = right stick click, Options = Plus, touchpad click = Minus (the left half of the pad)
// or Plus (the right half) with FF_PAD_TOUCH=split; libScePad does not report Share to games (the system owns it).
// L3+R3 together (setting menu_combo) open the quick menu (rt/quickmenu.c, called by services_hid.c after this): while
// it is open the game sees nothing pressed; Cross / Circle there follow the same layout (confirm = A).
// Motion: its accelerometer and gyroscope, turned to the Switch's axes and units (motion.c makes the rest of them).
// Sticks: radial dead zone of FF_PAD_DEADZONE percent (default the pad's own, else 10), rescaled to -32767..32767
// with up and right positive.
//
// The pad is opened on the first call (from the hid sampling thread) and again every second while it cannot be;
// while no DS4 is connected player 1 stays connected with nothing pressed, so the game shows no controller applet.
// Libraries: libScePad, libSceUserService, libSceSystemService (and libkernel).
// Compiled only by the PS4 build (FreeBSD target); empty on the Linux host, whose build takes every *.c.
#if defined(__PS4__) || defined(__ORBIS__) || defined(__FreeBSD__)
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"
#include "services_host.h"

// ---- libScePad / libSceUserService / libSceSystemService (OpenOrbis orbis/Pad.h, UserService.h, SystemService.h)
typedef struct {
    uint16_t x, y;
    uint8_t finger;
    uint8_t pad[3];
} PadTouch;
typedef struct {
    uint32_t buttons;
    uint8_t lx, ly, rx, ry;
    uint8_t l2, r2;
    uint16_t padding;
    float quat[4], acc[3], vel[3];   // vel: angular, rad/s
    struct {
        uint8_t fingers;
        uint8_t pad1[3];
        uint32_t pad2;
        PadTouch touch[2];
    } touch;
    uint8_t connected;
    uint64_t timestamp;
    uint8_t ext[16];
    uint8_t count;
    uint8_t unknown[15];
} PadData;   // OrbisPadData / ScePadData
typedef struct {
    float touchpad_density;
    uint16_t touch_w, touch_h;
    uint8_t deadzone_l, deadzone_r;
    uint8_t connection_type, count;
    int32_t connected, device_class;
    uint8_t unknown[8];
} PadInfo;   // OrbisPadInformation / ScePadControllerInformation

int32_t scePadInit(void);
int32_t scePadOpen(int32_t user, int32_t type, int32_t index, void *param);
int32_t scePadClose(int32_t handle);
int32_t scePadReadState(int32_t handle, PadData *data);
int32_t scePadGetControllerInformation(int32_t handle, PadInfo *info);
int32_t scePadSetMotionSensorState(int32_t handle, uint8_t on);
int32_t sceUserServiceInitialize(void *params);
int32_t sceUserServiceGetInitialUser(int32_t *user);
int32_t sceSystemServiceParamGetInt(int32_t id, int32_t *value);

enum {
    DS4_L3 = 0x0002, DS4_R3 = 0x0004, DS4_OPTIONS = 0x0008, DS4_UP = 0x0010, DS4_RIGHT = 0x0020, DS4_DOWN = 0x0040,
    DS4_LEFT = 0x0080, DS4_L2 = 0x0100, DS4_R2 = 0x0200, DS4_L1 = 0x0400, DS4_R1 = 0x0800, DS4_TRIANGLE = 0x1000,
    DS4_CIRCLE = 0x2000, DS4_CROSS = 0x4000, DS4_SQUARE = 0x8000, DS4_TOUCHPAD = 0x100000,
};
#define SYSTEM_PARAM_ENTER_BUTTON_ASSIGN 1000   // 0: Circle, 1: Cross
#define PAD_TYPE_STANDARD 0

static struct {
    int ready;              // configuration read
    int handle;             // < 0: not open
    uint64_t next_try_ns;
    int circle_confirms;    // 1: Circle = A
    int unknown;            // the console did not say which confirms: ask again
    int touch_split;
    int dz_percent;         // < 0: the pad's own
    float dz_l, dz_r;       // dead zones as a fraction of full deflection
    int trigger;
    uint16_t touch_w;
    int logged_disconnect;
    int logged_motion;      // the log has its first motion
} g_pad = {.handle = -1};

static int env_int(const char *name, int def) {
    const char *e = plat_getenv(name);
    return e && *e ? atoi(e) : def;
}

static void pad_config(void) {
    const char *layout = plat_getenv("FF_PAD_LAYOUT");
    if (layout && !strcmp(layout, "circle")) g_pad.circle_confirms = 1;
    else if (layout && !strcmp(layout, "cross")) g_pad.circle_confirms = 0;
    else {
        int32_t v = 1;
        int32_t r = sceSystemServiceParamGetInt(SYSTEM_PARAM_ENTER_BUTTON_ASSIGN, &v);
        g_pad.circle_confirms = r == 0 && v == 0;
        g_pad.unknown = r != 0;
        rt_log("pad: console enter button %s (%#x)", r ? "unknown" : v == 0 ? "Circle" : "Cross", (unsigned)r);
    }
    const char *touch = plat_getenv("FF_PAD_TOUCH");
    g_pad.touch_split = touch && !strcmp(touch, "split");
    g_pad.dz_percent = env_int("FF_PAD_DEADZONE", -1);
    g_pad.trigger = env_int("FF_PAD_TRIGGER", 64);
    g_pad.dz_l = g_pad.dz_r = (g_pad.dz_percent >= 0 ? g_pad.dz_percent : 10) / 100.f;
    g_pad.touch_w = 1920;
    rt_log("pad: DS4 layout %s confirms (A), dead zone %s, triggers at %d, touchpad %s", g_pad.circle_confirms ?
           "Circle" : "Cross", g_pad.dz_percent >= 0 ? "set" : "the pad's", g_pad.trigger,
           g_pad.touch_split ? "split Minus/Plus" : "Minus");
}

// Once, by the hid thread or by whoever asks first which button confirms (buttons.c, while the RomFS is opened).
static void pad_config_once(void) {
    static int state;   // 1: being read, 2: known
    int none = 0;
    if (__atomic_compare_exchange_n(&state, &none, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        pad_config();
        __atomic_store_n(&state, 2, __ATOMIC_RELEASE);
    }
    while (__atomic_load_n(&state, __ATOMIC_ACQUIRE) != 2) plat_sleep_ns(100000);
}

static void pad_open(void) {
    static int inited;
    uint64_t now = plat_now_ns();
    if (now < g_pad.next_try_ns) return;
    g_pad.next_try_ns = now + 1000000000ull;
    if (!inited) {
        int32_t r = sceUserServiceInitialize(NULL);   // an error if the eboot did it already: harmless
        int32_t p = scePadInit();
        rt_log("pad: sceUserServiceInitialize %#x, scePadInit %#x", (unsigned)r, (unsigned)p);
        inited = 1;
    }
    int32_t user = -1;
    int32_t r = sceUserServiceGetInitialUser(&user);
    if (r) {
        rt_log("pad: sceUserServiceGetInitialUser failed (%#x)", (unsigned)r);
        return;
    }
    int32_t h = scePadOpen(user, PAD_TYPE_STANDARD, 0, NULL);
    if (h < 0) {
        static int32_t last;
        if (h != last) rt_log("pad: scePadOpen(user %#x) failed (%#x); retrying every second", (unsigned)user,
                              (unsigned)h);
        last = h;
        return;
    }
    PadInfo info;
    memset(&info, 0, sizeof info);
    if (!scePadGetControllerInformation(h, &info)) {
        if (g_pad.dz_percent < 0) {
            if (info.deadzone_l) g_pad.dz_l = info.deadzone_l / 128.f;
            if (info.deadzone_r) g_pad.dz_r = info.deadzone_r / 128.f;
        }
        if (info.touch_w) g_pad.touch_w = info.touch_w;
    }
    g_pad.handle = h;
    const int32_t motion = scePadSetMotionSensorState(h, 1);
    if (motion) rt_log("pad: scePadSetMotionSensorState: %#x", (unsigned)motion);
    rt_log("pad: DS4 open for user %#x (handle %d, dead zones %.0f%%/%.0f%%, touchpad %u wide, %s)", (unsigned)user,
           h, g_pad.dz_l * 100, g_pad.dz_r * 100, g_pad.touch_w, info.connected ? "connected" : "not connected yet");
}

// Which DS4 button confirms: the quick menu's hints (quickmenu.c) and the game's button pictures (buttons.c).
int host_input_confirm_is_circle(void) {
    pad_config_once();
    return __atomic_load_n(&g_pad.circle_confirms, __ATOMIC_RELAXED);
}

// One stick: 0..255 with 128 at rest and y down -> -32767..32767, y up, radial dead zone, rescaled past it.
static void stick(uint8_t x8, uint8_t y8, float dz, int32_t *ox, int32_t *oy) {
    float x = (x8 - 127.5f) / 127.5f, y = (127.5f - y8) / 127.5f;
    float m2 = x * x + y * y;
    if (m2 <= dz * dz) {
        *ox = *oy = 0;
        return;
    }
    float m = __builtin_sqrtf(m2);
    float s = (m > 1.f ? 1.f : (m - dz) / (1.f - dz)) / m;
    x *= s;
    y *= s;
    x = x > 1.f ? 1.f : x < -1.f ? -1.f : x;
    y = y > 1.f ? 1.f : y < -1.f ? -1.f : y;
    *ox = (int32_t)(x * 32767.f);
    *oy = (int32_t)(y * 32767.f);
}

// The DS4's axes are x to the right, y out of its face, z towards the player, and its accelerometer says 1 g upwards while
// it lies flat; motion.h has the program's. A controller without sensors says 0 g.
static void motion(const PadData *d, HostPad *out) {
    if (!d->acc[0] && !d->acc[1] && !d->acc[2]) return;
    const float turns = 1 / 6.28318530718f;
    out->moves = 1;
    out->acc[0] = -d->acc[0], out->acc[1] = d->acc[2], out->acc[2] = -d->acc[1];
    out->gyro[0] = d->vel[0] * turns, out->gyro[1] = -d->vel[2] * turns, out->gyro[2] = d->vel[1] * turns;
    if (g_pad.logged_motion) return;
    g_pad.logged_motion = 1;
    rt_log("pad: motion: %.3f %.3f %.3f g (flat: 0 1 0), %.3f %.3f %.3f rad/s", d->acc[0], d->acc[1], d->acc[2], d->vel[0],
           d->vel[1], d->vel[2]);
}

void host_input_pad(int index, HostPad *out) {
    memset(out, 0, sizeof *out);
    if (index != 0) return;
    if (!g_pad.ready) {   // the hid sampling thread is the only caller
        pad_config_once();
        if (g_pad.unknown) pad_config();
        g_pad.ready = 1;
    }
    const char *none = plat_getenv("FF_PAD");
    out->connected = !(none && !strcmp(none, "none"));
    if (g_pad.handle < 0) pad_open();
    if (g_pad.handle < 0) return;
    PadData d;
    memset(&d, 0, sizeof d);
    int32_t r = scePadReadState(g_pad.handle, &d);
    if (r || !d.connected) {
        if (!g_pad.logged_disconnect) rt_log("pad: DS4 not connected (%#x)", (unsigned)r);
        g_pad.logged_disconnect = 1;
        return;
    }
    if (g_pad.logged_disconnect) rt_log("pad: DS4 connected");
    g_pad.logged_disconnect = 0;
    uint32_t b = d.buttons;
    uint64_t o = 0;
    uint64_t confirm = g_pad.circle_confirms ? DS4_CIRCLE : DS4_CROSS, back = g_pad.circle_confirms ? DS4_CROSS : DS4_CIRCLE;
    if (b & confirm) o |= PAD_A;
    if (b & back) o |= PAD_B;
    if (b & DS4_TRIANGLE) o |= PAD_X;
    if (b & DS4_SQUARE) o |= PAD_Y;
    if (b & DS4_L1) o |= PAD_L;
    if (b & DS4_R1) o |= PAD_R;
    if ((b & DS4_L2) || d.l2 >= g_pad.trigger) o |= PAD_ZL;
    if ((b & DS4_R2) || d.r2 >= g_pad.trigger) o |= PAD_ZR;
    if (b & DS4_L3) o |= PAD_STICK_L;
    if (b & DS4_R3) o |= PAD_STICK_R;
    if (b & DS4_OPTIONS) o |= PAD_PLUS;
    if (b & DS4_TOUCHPAD) {
        int right = g_pad.touch_split && d.touch.fingers && d.touch.touch[0].x >= g_pad.touch_w / 2;
        o |= right ? PAD_PLUS : PAD_MINUS;
    }
    if (b & DS4_UP) o |= PAD_UP;
    if (b & DS4_DOWN) o |= PAD_DOWN;
    if (b & DS4_LEFT) o |= PAD_LEFT;
    if (b & DS4_RIGHT) o |= PAD_RIGHT;
    out->buttons = o;
    stick(d.lx, d.ly, g_pad.dz_l, &out->lx, &out->ly);
    stick(d.rx, d.ry, g_pad.dz_r, &out->rx, &out->ry);
    motion(&d, out);
}
#endif   // PS4
