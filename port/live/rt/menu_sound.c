// The cursor's click in the Options menu (01.21). A menu entry of the game (WBP_ButtonBase, "PathButton") asks its own
// switch, GetCanPlaySound, before each of its sounds. The list an entry belongs to turns the switch off while it sets
// its first entry, so that opening a menu does not click, and on again one tick later. The Options list never sets its
// first entry that way: its entries are made with the switch off, and moving the cursor up and down stays silent, in
// the pause menu and in the title screen's. That is the game's own code; nothing in it depends on the console.
// Here the switch answers "on" for the click of a row of the Options menu when the cursor comes from another row of the
// same list. So opening Options, or going back from a dialog, stays as silent as the game wants it.
// (The list that a language is picked from has no click of its own: the game never asks for one there.)
// Setting: menu_sound=off leaves the game alone (settings.ini; FF_MENU_SOUND).
#include <string.h>
#include <strings.h>

#include "cpu.h"
#include "dispatch.h"
#include "rt.h"
#include "settings.h"

#define GET_CAN_PLAY 0x700364b6e4ull   // main: bool GetCanPlaySound(widget): mov w8, #0x1311; ldrb w0, [x0, x8]; ret
#define ASKED_FROM 0x700432ac24ull     // the return address in the function that plays an entry's sound; w20: which one
#define NAME_BLOCKS 0x7007c54978ull    // the name table's blocks (FNamePool)
enum { FOCUS_GOT = 5, FOCUS_LOST = 6 };
#define OBJ_CLASS 0x10                 // UObject: class, name, outer
#define OBJ_NAME 0x18
#define OBJ_OUTER 0x20

static GuestFn g_get;
static uint64_t g_from;   // the row that lost the cursor last, 0: another widget did

static uint64_t r64(uint64_t a) { return mem_guest_readable(a, 8) ? *(const uint64_t *)(uintptr_t)a : 0; }

static int class_begins(uint64_t object, const char *with) {
    size_t n = strlen(with);
    uint64_t cls = r64(object + OBJ_CLASS);
    if (!cls || !mem_guest_readable(cls + OBJ_NAME, 4)) return 0;
    uint32_t id = *(const uint32_t *)(uintptr_t)(cls + OBJ_NAME);
    uint64_t block = r64(NAME_BLOCKS + 8ull * (id >> 16));
    uint64_t e = block + 2ull * (id & 0xffff);   // u16 (length << 6 | flags), the letters
    if (!block || !mem_guest_readable(e, 2 + n)) return 0;
    uint16_t h = *(const uint16_t *)(uintptr_t)e;
    return !(h & 1) && (size_t)(h >> 6) >= n && !strncasecmp((const char *)(uintptr_t)(e + 2), with, n);
}

// The button lies several widgets deep in its row: button, WBP_ListEntryButtonBase, WBP_LeftLineButton,
// WBP_OptionList_EntryBackGround, WBP_OP_RadioButton (or another kind), WBP_OptionList_EntryRoot, each in the widget
// tree of the next one. 0 for a button of any other menu.
static uint64_t row_of(uint64_t object) {
    for (int i = 0; i < 16 && (object = r64(object + OBJ_OUTER)); i++)
        if (class_begins(object, "WBP_OptionList_EntryRoot")) return object;
    return 0;
}

static void get_can_play(Cpu *c) {
    uint64_t button = c->x[0];
    unsigned what = c->x[30] == ASKED_FROM ? (uint8_t)c->x[20] : 0;
    g_get(c);
    if (what == FOCUS_LOST) g_from = row_of(button);
    else if (what == FOCUS_GOT && !(c->x[0] & 0xff) && g_from) {
        uint64_t to = row_of(button);
        if (to && to != g_from) c->x[0] = 1;
    }
}

void menu_sound_install(void) {
    static const uint32_t code[3] = {0x52826228, 0x38686800, 0xd65f03c0};
    if (!strcmp(settings_get("menu_sound", "on"), "off")) return;
    if (!mem_guest_readable(GET_CAN_PLAY, sizeof code) || memcmp((const void *)(uintptr_t)GET_CAN_PLAY, code, sizeof code) ||
        !(g_get = rt_dispatch_lookup(GET_CAN_PLAY)) || !rt_dispatch_reroute(GET_CAN_PLAY, get_can_play)) {
        rt_log("menu sound: not the expected game code, the Options menu stays without its click");
        return;
    }
    rt_log("menu sound: the Options menu clicks like the others");
}
