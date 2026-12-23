#ifndef OUROS_PS2_KEYBOARD_H
#define OUROS_PS2_KEYBOARD_H
#include <stdbool.h>
#include <stdint.h>

struct ps2_keyboard {
    uint8_t shifts, pause_index;
    bool extended, caps, caps_held;
};

/* Translated set 1 from the firmware-initialized i8042. Returns -1 for
 * prefixes, releases and keys outside the console's ASCII interface. */
int ps2_keyboard_byte(struct ps2_keyboard *, uint8_t status, uint8_t code);
#endif
