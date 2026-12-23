#ifndef OS_TERMINAL_H
#define OS_TERMINAL_H
#include <stdbool.h>
enum { TERMINAL_BYTES = 128 };
enum terminal_action {
    TERM_NONE,
    TERM_ECHO,
    TERM_ERASE,
    TERM_CLEAR,
    TERM_LINE,
    TERM_REJECT,
    TERM_CANCEL,
    TERM_EOF,
    TERM_RX_REJECT,
    TERM_REDRAW,
    TERM_UP,
    TERM_DOWN,
    TERM_COMPLETE
};
struct terminal_keys {
    unsigned char escape, parameter;
    unsigned mouse[3];
};
struct terminal_line {
    char bytes[TERMINAL_BYTES];
    unsigned length, capacity, cursor;
    struct terminal_keys keys;
    bool overflow, done;
};
/* Translate supported serial navigation sequences and USB navigation keys. */
int terminal_key(struct terminal_keys *, int ch);
bool terminal_begin(struct terminal_line *, unsigned capacity);
enum terminal_action terminal_feed(struct terminal_line *, int ch);
void terminal_redraw(const struct terminal_line *, unsigned previous_length, unsigned previous_cursor);
#endif
