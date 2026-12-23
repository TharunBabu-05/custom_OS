#include "terminal.h"
#include "console.h"
#include "user_abi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) \
    do { \
        if (!(x)) { \
            fprintf(stderr, "terminal check failed at %d\n", __LINE__); \
            exit(1); \
        } \
    } while (0)
static int sequence(struct terminal_keys *keys, const char *text)
{
    int final = CONSOLE_NO_INPUT;
    while (*text) { final = terminal_key(keys, (unsigned char)*text++); }
    return final;
}
int main(void)
{
    struct terminal_keys keys = {0};
    CHECK(terminal_key(&keys, 27) == CONSOLE_NO_INPUT);
    CHECK(terminal_key(&keys, '[') == CONSOLE_NO_INPUT);
    CHECK(terminal_key(&keys, 'D') == CONSOLE_KEY_LEFT);
    CHECK(terminal_key(&keys, CONSOLE_KEY_LEFT) == CONSOLE_KEY_LEFT);
    CHECK(terminal_key(&keys, 27) == CONSOLE_NO_INPUT);
    CHECK(terminal_key(&keys, '[') == CONSOLE_NO_INPUT);
    CHECK(terminal_key(&keys, '3') == CONSOLE_NO_INPUT);
    CHECK(terminal_key(&keys, '~') == CONSOLE_KEY_DELETE);
    CHECK(terminal_key(&keys, 27) == CONSOLE_NO_INPUT);
    CHECK(terminal_key(&keys, '[') == CONSOLE_NO_INPUT);
    CHECK(terminal_key(&keys, '1') == CONSOLE_NO_INPUT);
    CHECK(terminal_key(&keys, ';') == CONSOLE_NO_INPUT);
    CHECK(terminal_key(&keys, '5') == CONSOLE_NO_INPUT);
    CHECK(terminal_key(&keys, 'D') == CONSOLE_NO_INPUT);
    CHECK(terminal_key(&keys, 'a') == 'a');
    CHECK(sequence(&keys, "\033[<0;41;7M") == (UOS_KEY_POINTER | (7 << UOS_POINTER_ROW_SHIFT) | 41));
    CHECK(
        sequence(&keys, "\033[<2;3;4m") ==
        (UOS_KEY_POINTER | UOS_POINTER_RELEASE | (2 << UOS_POINTER_BUTTON_SHIFT) | (4 << UOS_POINTER_ROW_SHIFT) | 3));
    CHECK(sequence(&keys, "\033[<0;200000;1M") == CONSOLE_NO_INPUT);
    CHECK(sequence(&keys, "\033[<0;0;1M") == CONSOLE_NO_INPUT);
    struct terminal_line l;
    CHECK(!terminal_begin(NULL, 4));
    CHECK(!terminal_begin(&l, 1));
    CHECK(terminal_feed(&l, 'x') == TERM_NONE);
    CHECK(!terminal_begin(&l, 129));
    CHECK(terminal_begin(&l, 4));
    CHECK(terminal_feed(&l, 'a') == TERM_ECHO);
    CHECK(terminal_feed(&l, 'b') == TERM_ECHO);
    CHECK(terminal_feed(&l, 8) == TERM_ERASE && !strcmp(l.bytes, "a"));
    CHECK(terminal_feed(&l, 127) == TERM_ERASE);
    CHECK(terminal_feed(&l, 8) == TERM_NONE);
    CHECK(terminal_feed(&l, 4) == TERM_EOF);
    CHECK(terminal_feed(&l, 'x') == TERM_NONE);
    CHECK(terminal_begin(&l, 4));
    terminal_feed(&l, 'a');
    terminal_feed(&l, 'b');
    terminal_feed(&l, 'c');
    CHECK(terminal_feed(&l, 'd') == TERM_NONE && l.overflow);
    CHECK(terminal_feed(&l, 8) == TERM_NONE);
    CHECK(terminal_feed(&l, '\n') == TERM_REJECT && !strcmp(l.bytes, "abc"));
    CHECK(terminal_begin(&l, 4));
    terminal_feed(&l, 'a');
    terminal_feed(&l, 'b');
    terminal_feed(&l, 'c');
    terminal_feed(&l, 'd');
    CHECK(terminal_feed(&l, 21) == TERM_CLEAR && !l.length && !l.overflow);
    CHECK(terminal_feed(&l, 'z') == TERM_ECHO);
    CHECK(terminal_feed(&l, 4) == TERM_NONE);
    CHECK(terminal_feed(&l, '\r') == TERM_LINE && !strcmp(l.bytes, "z"));
    CHECK(terminal_begin(&l, 128));
    CHECK(terminal_feed(&l, 3) == TERM_CANCEL && l.done);
    CHECK(terminal_begin(&l, 128));
    CHECK(terminal_feed(&l, 'a') == TERM_ECHO);
    CHECK(terminal_feed(&l, CONSOLE_RX_ERROR) == TERM_RX_REJECT && l.done);
    CHECK(terminal_feed(&l, '\n') == TERM_NONE);
    CHECK(terminal_begin(&l, 16));
    terminal_feed(&l, 'a');
    terminal_feed(&l, 'c');
    terminal_feed(&l, 27);
    terminal_feed(&l, '[');
    CHECK(terminal_feed(&l, 'D') == TERM_REDRAW && l.cursor == 1);
    CHECK(terminal_feed(&l, 'b') == TERM_REDRAW && !strcmp(l.bytes, "abc"));
    CHECK(terminal_feed(&l, 1) == TERM_REDRAW && l.cursor == 0);
    terminal_feed(&l, 27);
    terminal_feed(&l, '[');
    terminal_feed(&l, '3');
    CHECK(terminal_feed(&l, '~') == TERM_REDRAW && !strcmp(l.bytes, "bc"));
    terminal_feed(&l, 27);
    terminal_feed(&l, 'O');
    CHECK(terminal_feed(&l, 'F') == TERM_REDRAW && l.cursor == 2);
    terminal_feed(&l, 27);
    terminal_feed(&l, '[');
    CHECK(terminal_feed(&l, 'A') == TERM_UP);
    terminal_feed(&l, 27);
    terminal_feed(&l, '[');
    CHECK(terminal_feed(&l, 'B') == TERM_DOWN);
    CHECK(terminal_feed(&l, '\t') == TERM_COMPLETE && !l.done);
    CHECK(terminal_feed(&l, CONSOLE_KEY_LEFT) == TERM_REDRAW && l.cursor == 1);
    CHECK(terminal_feed(&l, 11) == TERM_REDRAW && !strcmp(l.bytes, "b"));
    terminal_feed(&l, ' ');
    terminal_feed(&l, 'd');
    CHECK(terminal_feed(&l, 23) == TERM_REDRAW && !strcmp(l.bytes, "b "));
    unsigned seed = 17;
    for (unsigned round = 0; round < 20000; ++round) {
        unsigned cap = 2 + round % 127;
        CHECK(terminal_begin(&l, cap));
        for (unsigned i = 0; i < 300; ++i) {
            seed = seed * 1664525 + 1013904223;
            int ch = (int)(seed >> 24);
            struct terminal_line previous = l;
            enum terminal_action a = terminal_feed(&l, ch);
            CHECK(l.cursor <= l.length && l.length < cap && l.bytes[l.length] == 0 && l.capacity == cap);
            if (previous.done) { CHECK(a == TERM_NONE && !memcmp(&l, &previous, sizeof(l))); }
            if (a == TERM_LINE) { CHECK(!l.overflow && l.done); }
            if (a == TERM_REJECT) { CHECK(l.overflow && l.done); }
        }
    }
    puts(
        "PASS: terminal editing, clear, overflow rejection, EOF/cancel, frozen completed state and 20000 bounded input traces.");
    return 0;
}
