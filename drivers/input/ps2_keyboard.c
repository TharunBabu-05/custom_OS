#include "ps2_keyboard.h"

int ps2_keyboard_byte(struct ps2_keyboard *keyboard, uint8_t status, uint8_t code)
{
    static const char normal[128] = {
        [2] = '1',  [3] = '2',  [4] = '3',  [5] = '4',  [6] = '5',  [7] = '6',  [8] = '7',  [9] = '8',  [10] = '9',
        [11] = '0', [12] = '-', [13] = '=', [14] = 8,   [15] = 9,   [16] = 'q', [17] = 'w', [18] = 'e', [19] = 'r',
        [20] = 't', [21] = 'y', [22] = 'u', [23] = 'i', [24] = 'o', [25] = 'p', [26] = '[', [27] = ']', [28] = '\r',
        [30] = 'a', [31] = 's', [32] = 'd', [33] = 'f', [34] = 'g', [35] = 'h', [36] = 'j', [37] = 'k', [38] = 'l',
        [39] = ';', [40] = 39,  [41] = '`', [43] = 92,  [44] = 'z', [45] = 'x', [46] = 'c', [47] = 'v', [48] = 'b',
        [49] = 'n', [50] = 'm', [51] = ',', [52] = '.', [53] = '/', [57] = ' '};
    static const char shifted[128] = {[2] = '!',  [3] = '@',  [4] = '#',  [5] = '$',  [6] = '%',  [7] = '^',
                                      [8] = '&',  [9] = '*',  [10] = '(', [11] = ')', [12] = '_', [13] = '+',
                                      [26] = '{', [27] = '}', [39] = ':', [40] = 34,  [41] = '~', [43] = '|',
                                      [51] = '<', [52] = '>', [53] = '?'};
    static const uint8_t pause_tail[] = {0x1d, 0x45, 0xe1, 0x9d, 0xc5};
    if (status & 0x20) { return -1; } /* Auxiliary bytes can interleave with keyboard bytes. */
    if (status & 0xc0) {
        keyboard->extended = false;
        keyboard->pause_index = keyboard->shifts = 0;
        keyboard->caps_held = false;
        return -1;
    }
    if (keyboard->pause_index) {
        unsigned index = keyboard->pause_index - 1;
        keyboard->pause_index = 0;
        if (code == pause_tail[index]) {
            if (index + 1 < sizeof(pause_tail)) { keyboard->pause_index = index + 2; }
            return -1;
        }
    }
    if (code == 0xe1) {
        keyboard->pause_index = 1;
        keyboard->extended = false;
        return -1;
    }
    if (code == 0xe0) {
        keyboard->extended = true;
        return -1;
    }
    if (keyboard->extended) {
        keyboard->extended = false;
        if (code == 0x1c) { return '\r'; }
        if (code == 0x35) { return '/'; }
        return -1; /* Includes the synthetic shifts in Print Screen sequences. */
    }
    bool released = (code & 0x80) != 0;
    unsigned key = code & 0x7f;
    if (key == 42 || key == 54) {
        unsigned bit = key == 42 ? 1 : 2;
        if (released) {
            keyboard->shifts &= ~bit;
        } else {
            keyboard->shifts |= bit;
        }
        return -1;
    }
    if (key == 58) {
        if (!released && !keyboard->caps_held) { keyboard->caps = !keyboard->caps; }
        keyboard->caps_held = !released;
        return -1;
    }
    if (released || !normal[key]) { return -1; }
    bool shift = keyboard->shifts != 0;
    if (normal[key] >= 'a' && normal[key] <= 'z' && shift != keyboard->caps) { return normal[key] - 'a' + 'A'; }
    return shift && shifted[key] ? shifted[key] : normal[key];
}
