// The in-game quick menu's model and input (quickmenu.c): its tabs and rows, which one is selected, what the pad does
// while it is open, the slide and the "Settings saved" note's timing. No graphics here: the present path
// (gfx/overlay.c) draws a snapshot of it (quickmenu_view) on top of the game's image. Built into both runtimes (with
// and without the graphics layer).
//
// The menu is a side panel sliding in from the left over
// the dimmed game; tabs VIDEO / PERFORMANCE / FRAME GEN / OVERLAY / DIAGNOSTICS / ABOUT switched with L1 / R1; rows
// that are choices (left / right, position marks; numbers without marks), switches (pill) or actions; the selected
// row's description with a NEXT START tag for settings read at start; the settings saved when it closes, then a note.
//
// Controls (Switch button names as services_host.h maps the DS4: A is the console's confirm button, FF_PAD_LAYOUT):
//   menu_combo (default L3+R3) opens and closes it; while it is open the game sees a neutral pad, and after it closes
//   the game sees nothing until every button is released.
//   Up / Down (D-pad or left stick): select, held: repeat.  Left / Right: change.  A: change forward, switch, or run
//   the action.  L / R (L1 / R1): previous / next tab.  B or Plus (Options): close.
// Scripted input (FF_INPUT_SCRIPT, Linux tests): MENU toggles it, MENU_UP MENU_DOWN MENU_LEFT MENU_RIGHT MENU_OK
// MENU_BACK MENU_L1 MENU_R1 act on it; those never reach the game.
#pragma once
#include <stdint.h>

#include "services_host.h"

#define QM_MAX_ROWS 24
#define QM_TABS 6

enum { QM_CHOICE, QM_SWITCH, QM_ACTION, QM_INFO };

typedef struct {
    // always filled
    int open;                   // the menu has the pad
    float slide;                // 0 hidden .. 1 open, eased; between while it slides in or out
    float toast;                // the note's opacity after the menu closed (0: none)
    char toast_text[48];
    int toast_ok;               // 0: the note reports a failure
    int animating;              // the slide or the note changes: drawn at every present
    // the menu (when slide > 0)
    int tab;
    const char *tab_name[QM_TABS];
    int sel;                    // selected row, -1: none selectable
    int nrows;
    struct {
        char label[40];
        char value[72];
        uint8_t kind;           // QM_*
        uint8_t restart;        // read at start: NEXT START
        uint8_t pending;        // changed since start: the game still runs with the old value
        uint8_t nopt, opt;      // a choice's number of options and the current one (the position marks)
        uint8_t on;             // a switch's state
    } row[QM_MAX_ROWS];
    char help[224];             // what the selected row does
    char status[96];            // the last action's result, for a few seconds
    int confirm_circle;         // the DS4's confirm button: 1 Circle, 0 Cross, -1 unknown (A / B)
    char combo[24];             // what opens it, "L3 + R3"
    char version[24];           // the build
} QmView;

// The hid sampling thread, after host_input_pad / host_input_script: handles the combo and the menu's controls and,
// while the menu is open (or its buttons are still held), leaves `pad` neutral and returns 1.
int quickmenu_filter(HostPad *pad);
// A snapshot for drawing (any thread). Returns 1 when there is something to draw (the panel or the note).
int quickmenu_view(QmView *out);
int quickmenu_is_open(void);
// 1 while the panel slides or the note fades in (the virtual window's tests wait for a still picture).
int quickmenu_animating(void);
// Changes since the menu last opened or anything was changed: the virtual window's tests dump a frame on each.
uint32_t quickmenu_generation(void);

// What the ABOUT tab shows that only the graphics layer knows (gfx/overlay.c sets them once).
enum { QM_INFO_GPU, QM_INFO_SHADERS, QM_INFO_COUNT };
void quickmenu_set_info(int which, const char *text);
