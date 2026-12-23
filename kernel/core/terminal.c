#include "terminal.h"
#include "user_abi.h"
#include "console.h"
bool terminal_begin(struct terminal_line *l, unsigned capacity)
{
    if (!l) { return false; }
    *l = (struct terminal_line){0};
    if (capacity < 2 || capacity > TERMINAL_BYTES) { return false; }
    l->capacity = capacity;
    return true;
}
static enum terminal_action delete_at(struct terminal_line *l)
{
    if (l->cursor == l->length) { return TERM_NONE; }
    --l->length;
    for (unsigned i = l->cursor; i <= l->length; ++i) { l->bytes[i] = l->bytes[i + 1]; }
    return TERM_REDRAW;
}
int terminal_key(struct terminal_keys *keys, int ch)
{
    if (ch >= CONSOLE_KEY_UP && ch <= CONSOLE_KEY_VT4) {
        keys->escape = 0;
        return ch;
    }
    if (ch == 27) {
        keys->escape = 1;
        keys->parameter = 0;
        return CONSOLE_NO_INPUT;
    }
    if (keys->escape == 4) {
        if (ch >= '0' && ch <= '9') {
            unsigned *value = &keys->mouse[keys->parameter];
            *value = *value <= UOS_POINTER_COORD_MASK ? *value * 10 + (unsigned)(ch - '0') : 1024;
            return CONSOLE_NO_INPUT;
        }
        if (ch == ';' && keys->parameter < 2) {
            ++keys->parameter;
            return CONSOLE_NO_INPUT;
        }
        keys->escape = 0;
        if ((ch == 'M' || ch == 'm') && keys->parameter == 2 && keys->mouse[0] <= 2 && keys->mouse[1] &&
            keys->mouse[1] <= UOS_POINTER_COORD_MASK && keys->mouse[2] && keys->mouse[2] <= UOS_POINTER_COORD_MASK) {
            return (int)(UOS_KEY_POINTER | (ch == 'm' ? UOS_POINTER_RELEASE : 0) |
                         keys->mouse[0] << UOS_POINTER_BUTTON_SHIFT | keys->mouse[2] << UOS_POINTER_ROW_SHIFT |
                         keys->mouse[1]);
        }
        return CONSOLE_NO_INPUT;
    }
    if (keys->escape == 1) {
        keys->escape = 0;
        if (ch == '[' || ch == 'O') {
            keys->escape = 2;
            return CONSOLE_NO_INPUT;
        }
    } else if (keys->escape) {
        if (keys->escape == 2 && ch == '<') {
            keys->escape = 4;
            keys->parameter = 0;
            for (unsigned i = 0; i < 3; ++i) { keys->mouse[i] = 0; }
            return CONSOLE_NO_INPUT;
        }
        if (ch >= ' ' && ch < '@') {
            keys->parameter = keys->escape == 2 ? (unsigned char)ch : 255;
            keys->escape = 3;
            return CONSOLE_NO_INPUT;
        }
        keys->escape = 0;
        if (ch >= '@' && ch <= '~') {
            if (!keys->parameter && ch >= 'A' && ch <= 'D') { return CONSOLE_KEY_UP + ch - 'A'; }
            if ((!keys->parameter && ch == 'H') || (ch == '~' && (keys->parameter == '1' || keys->parameter == '7'))) {
                return CONSOLE_KEY_HOME;
            }
            if ((!keys->parameter && ch == 'F') || (ch == '~' && (keys->parameter == '4' || keys->parameter == '8'))) {
                return CONSOLE_KEY_END;
            }
            if (ch == '~' && keys->parameter == '3') { return CONSOLE_KEY_DELETE; }
            if (ch == '~' && keys->parameter == '5') { return CONSOLE_KEY_PAGE_UP; }
            if (ch == '~' && keys->parameter == '6') { return CONSOLE_KEY_PAGE_DOWN; }
            return CONSOLE_NO_INPUT;
        }
    }
    return ch;
}

static enum terminal_action cursor_key(struct terminal_line *l, int ch)
{
    unsigned was = l->cursor;
    switch (ch) {
        case CONSOLE_KEY_UP: return TERM_UP;
        case CONSOLE_KEY_DOWN: return TERM_DOWN;
        case CONSOLE_KEY_RIGHT:
            if (l->cursor < l->length) { ++l->cursor; }
            break;
        case CONSOLE_KEY_LEFT:
            if (l->cursor) { --l->cursor; }
            break;
        case CONSOLE_KEY_HOME: l->cursor = 0; break;
        case CONSOLE_KEY_END: l->cursor = l->length; break;
        case CONSOLE_KEY_DELETE: return delete_at(l);
    }
    return was == l->cursor ? TERM_NONE : TERM_REDRAW;
}
enum terminal_action terminal_feed(struct terminal_line *l, int ch)
{
    if (!l || !l->capacity || l->done) { return TERM_NONE; }
    if (ch == CONSOLE_RX_ERROR) {
        l->done = true;
        return TERM_RX_REJECT;
    }
    if (ch == 3) {
        l->done = true;
        return TERM_CANCEL;
    }
    if (ch == 4 && !l->length && !l->overflow) {
        l->done = true;
        return TERM_EOF;
    }
    if (ch == '\n' || ch == '\r') {
        l->done = true;
        return l->overflow ? TERM_REJECT : TERM_LINE;
    }
    if (ch == 21) {
        for (unsigned i = 0; i < TERMINAL_BYTES; ++i) { l->bytes[i] = 0; }
        l->length = l->cursor = 0;
        l->keys = (struct terminal_keys){0};
        l->overflow = false;
        return TERM_CLEAR;
    }
    if (l->overflow) { return TERM_NONE; }
    int key = terminal_key(&l->keys, ch);
    if (key == CONSOLE_NO_INPUT || key >= UOS_KEY_POINTER) { return TERM_NONE; }
    if (key >= CONSOLE_KEY_UP && key <= CONSOLE_KEY_DELETE) { return cursor_key(l, key); }
    if (ch == 1 || ch == 5) { return cursor_key(l, ch == 1 ? CONSOLE_KEY_HOME : CONSOLE_KEY_END); }
    if (ch == 11) {
        if (l->cursor == l->length) { return TERM_NONE; }
        l->bytes[l->cursor] = 0;
        l->length = l->cursor;
        return TERM_REDRAW;
    }
    if (ch == 23) {
        unsigned end = l->cursor;
        while (l->cursor && l->bytes[l->cursor - 1] == ' ') { --l->cursor; }
        while (l->cursor && l->bytes[l->cursor - 1] != ' ') { --l->cursor; }
        if (end == l->cursor) { return TERM_NONE; }
        unsigned removed = end - l->cursor;
        l->length -= removed;
        for (unsigned i = l->cursor; i <= l->length; ++i) { l->bytes[i] = l->bytes[i + removed]; }
        return TERM_REDRAW;
    }
    if (ch == '\t') { return TERM_COMPLETE; }
    if (ch == 8 || ch == 127) {
        if (!l->cursor) { return TERM_NONE; }
        bool at_end = l->cursor == l->length;
        --l->cursor;
        enum terminal_action action = delete_at(l);
        return at_end ? TERM_ERASE : action;
    }
    if (ch < 32 || ch > 126) { return TERM_NONE; }
    if (l->length == l->capacity - 1) {
        l->overflow = true;
        return TERM_NONE;
    }
    bool at_end = l->cursor == l->length;
    for (unsigned i = ++l->length; i > l->cursor; --i) { l->bytes[i] = l->bytes[i - 1]; }
    l->bytes[l->cursor++] = (char)ch;
    return at_end ? TERM_ECHO : TERM_REDRAW;
}
