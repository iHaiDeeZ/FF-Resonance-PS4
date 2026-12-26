// The game's button pictures as PS4 buttons (buttons.c). Used by fs.c only.
#ifndef BUTTONS_H
#define BUTTONS_H
#include <stdint.h>

// Reads the pictures made by tools/ps4_buttons/make_buttons.py and compares them with this game: toc_read reads bytes of
// FFRS-Switch.utoc. 0 when they are not wanted (setting button_icons), missing or made for other game data, with a line
// in the log. Else the bytes to serve at `at` of FFRS-Switch.ucas, an offset past the container's own data, and
// buttons_toc() changes what is read of the .utoc from then on.
uint64_t buttons_init(uint64_t toc_size, uint64_t ucas_size, uint64_t at, void (*toc_read)(uint64_t, uint8_t *, uint64_t),
                      uint8_t **data);
void buttons_toc(uint64_t off, uint8_t *out, uint64_t n);   // [off, off+n) of the .utoc has just been read into out
#endif
