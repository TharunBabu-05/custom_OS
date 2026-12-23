#include "host_assert.h"
#include "ps2_keyboard.h"
#include <stdio.h>

int main(void)
{
    struct ps2_keyboard keyboard = {0};
    assert(ps2_keyboard_byte(&keyboard, 1, 0x1e) == 'a');
    assert(ps2_keyboard_byte(&keyboard, 1, 0x3a) < 0);
    assert(ps2_keyboard_byte(&keyboard, 1, 0x3a) < 0);
    assert(ps2_keyboard_byte(&keyboard, 1, 0x1e) == 'A');
    assert(ps2_keyboard_byte(&keyboard, 1, 0x2a) < 0);
    assert(ps2_keyboard_byte(&keyboard, 1, 0x36) < 0);
    assert(ps2_keyboard_byte(&keyboard, 1, 0xaa) < 0);
    assert(ps2_keyboard_byte(&keyboard, 1, 0x1e) == 'a');
    assert(ps2_keyboard_byte(&keyboard, 1, 2) == '!');
    assert(ps2_keyboard_byte(&keyboard, 1, 0xb6) < 0);
    assert(ps2_keyboard_byte(&keyboard, 1, 2) == '1');

    const uint8_t special[] = {0xe1, 0x1d, 0x45, 0xe1, 0x9d, 0xc5, 0xe0, 0x2a, 0xe0, 0x37, 0xe0, 0xb7, 0xe0, 0xaa};
    for (unsigned i = 0; i < sizeof(special); ++i) { assert(ps2_keyboard_byte(&keyboard, 1, special[i]) < 0); }
    assert(ps2_keyboard_byte(&keyboard, 1, 0xe0) < 0);
    assert(ps2_keyboard_byte(&keyboard, 0x21, 0x1e) < 0);
    assert(ps2_keyboard_byte(&keyboard, 1, 0x1c) == '\r');
    assert(ps2_keyboard_byte(&keyboard, 1, 0xe0) < 0);
    assert(ps2_keyboard_byte(&keyboard, 1, 0x35) == '/');
    assert(ps2_keyboard_byte(&keyboard, 1, 0xe1) < 0);
    assert(ps2_keyboard_byte(&keyboard, 1, 0x1e) == 'A');
    assert(ps2_keyboard_byte(&keyboard, 1, 0x2a) < 0);
    assert(ps2_keyboard_byte(&keyboard, 0x81, 0xaa) < 0);
    assert(ps2_keyboard_byte(&keyboard, 1, 0x1e) == 'A');
    assert(ps2_keyboard_byte(&keyboard, 1, 0xba) < 0);
    assert(ps2_keyboard_byte(&keyboard, 1, 0x3a) < 0);
    assert(ps2_keyboard_byte(&keyboard, 1, 0x1e) == 'a');
    puts("PASS: PS/2 shifts, Caps Lock, keypad keys, special sequences and receive-error recovery.");
    return 0;
}
