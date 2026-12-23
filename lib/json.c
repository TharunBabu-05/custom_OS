#include "json.h"
#include <string.h>

enum { ROOT, DONE, KEY_OR_END, KEY_ONLY, COLON, OBJECT_VALUE, OBJECT_NEXT, ARRAY_OR_END, ARRAY_VALUE, ARRAY_NEXT };
enum { IDLE, STRING, ATOM };
static bool digit(unsigned char c) { return c >= '0' && c <= '9'; }
static bool hex(unsigned char c) { return digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static bool space(unsigned char c) { return c == ' ' || c == '\r' || c == '\n' || c == '\t'; }

static bool event(struct json_parser *p, enum json_event type, const char *text, size_t bytes)
{ return !p->emit || p->emit(p->context, type, p->depth, text, bytes); }

static bool value(struct json_parser *p)
{
    unsigned char *state = &p->state[p->depth];
    switch (*state) {
        case ROOT: *state = DONE; return true;
        case OBJECT_VALUE: *state = OBJECT_NEXT; return true;
        case ARRAY_OR_END:
        case ARRAY_VALUE: *state = ARRAY_NEXT; return true;
        default: return false;
    }
}

static bool number(const char *s, size_t size)
{
    const char *end = s + size;
    if (*s == '-') { ++s; }
    if (s == end || !digit((unsigned char)*s)) { return false; }
    if (*s++ != '0') {
        while (s < end && digit((unsigned char)*s)) { ++s; }
    }
    if (s < end && *s == '.') {
        ++s;
        if (s == end || !digit((unsigned char)*s)) { return false; }
        while (s < end && digit((unsigned char)*s)) { ++s; }
    }
    if (s < end && (*s == 'e' || *s == 'E')) {
        ++s;
        if (s < end && (*s == '+' || *s == '-')) { ++s; }
        if (s == end || !digit((unsigned char)*s)) { return false; }
        while (s < end && digit((unsigned char)*s)) { ++s; }
    }
    return s == end;
}
static bool atom(struct json_parser *p)
{
    const char *s = p->token;
    size_t n = p->used;
    p->lex = IDLE;
    if ((n == 4 && (!memcmp(s, "true", 4) || !memcmp(s, "null", 4))) || (n == 5 && !memcmp(s, "false", 5))) {
        return event(p, JSON_LITERAL, s, n);
    }
    return number(s, n) && event(p, JSON_NUMBER, s, n);
}
static bool append(struct json_parser *p, unsigned char c)
{
    if (p->used == sizeof(p->token)) { return false; }
    p->token[p->used++] = (char)c;
    return true;
}
static bool quoted(struct json_parser *p, unsigned char c)
{
    if (!append(p, c)) { return false; }
    if (p->utf8) {
        if (c < p->low || c > p->high) { return false; }
        --p->utf8;
        p->low = 0x80;
        p->high = 0xbf;
        return true;
    }
    if (p->escape > 1) {
        --p->escape;
        if (p->escape == 1) { p->escape = 0; }
        return hex(c);
    }
    if (p->escape) {
        p->escape = c == 'u' ? 5 : 0;
        return c && strchr("\"\\/bfnrtu", c);
    }
    if (c == '\\') {
        p->escape = 1;
        return true;
    }
    if (c == '"') {
        p->lex = IDLE;
        unsigned char *state = &p->state[p->depth];
        bool key = *state == KEY_ONLY || *state == KEY_OR_END;
        if (key) { *state = COLON; }
        return event(p, key ? JSON_KEY : JSON_STRING, p->token, p->used);
    }
    if (c >= 128) {
        if (c < 0xc2 || c > 0xf4) { return false; }
        p->utf8 = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        p->low = c == 0xe0 ? 0xa0 : c == 0xf0 ? 0x90 : 0x80;
        p->high = c == 0xed ? 0x9f : c == 0xf4 ? 0x8f : 0xbf;
    }
    return c >= 32;
}
static bool byte(struct json_parser *p, unsigned char c)
{
    if (p->lex == STRING) { return quoted(p, c); }
    if (p->lex == ATOM) {
        if (!space(c) && c != ',' && c != ']' && c != '}') { return append(p, c); }
        if (!atom(p)) { return false; }
    }
    if (space(c)) { return true; }
    unsigned char *state = &p->state[p->depth];
    char punctuation = (char)c;
    if (c == '}' || c == ']') {
        if (!p->depth ||
            (c == '}' ? *state != KEY_OR_END && *state != OBJECT_NEXT
                      : *state != ARRAY_OR_END && *state != ARRAY_NEXT)) {
            return false;
        }
        --p->depth;
        return event(p, c == '}' ? JSON_END_OBJECT : JSON_END_ARRAY, &punctuation, 1);
    }
    if (c == ':') {
        if (*state != COLON) { return false; }
        *state = OBJECT_VALUE;
        return event(p, JSON_COLON, &punctuation, 1);
    }
    if (c == ',') {
        if (*state != ARRAY_NEXT && *state != OBJECT_NEXT) { return false; }
        *state = *state == ARRAY_NEXT ? ARRAY_VALUE : KEY_ONLY;
        return event(p, JSON_COMMA, &punctuation, 1);
    }
    if (c == '"') {
        if (*state != KEY_OR_END && *state != KEY_ONLY && !value(p)) { return false; }
        p->used = 0;
        p->lex = STRING;
        return append(p, c);
    }
    if (!value(p)) { return false; }
    if (c == '{' || c == '[') {
        if (p->depth == JSON_DEPTH || !event(p, c == '{' ? JSON_OBJECT : JSON_ARRAY, &punctuation, 1)) { return false; }
        p->state[++p->depth] = c == '{' ? KEY_OR_END : ARRAY_OR_END;
        return true;
    }
    if (!digit(c) && c != '-' && c != 't' && c != 'f' && c != 'n') { return false; }
    p->lex = ATOM;
    p->used = 0;
    return append(p, c);
}
void json_init(struct json_parser *p, json_emit emit, void *context)
{
    memset(p, 0, sizeof(*p));
    p->emit = emit;
    p->context = context;
}
bool json_feed(struct json_parser *p, const void *data, size_t size)
{
    const unsigned char *text = data;
    while (size && !p->failed) {
        if (!byte(p, *text++)) { p->failed = true; }
        --size;
    }
    return !p->failed;
}
bool json_finish(struct json_parser *p)
{
    if (p->failed || p->lex == STRING || (p->lex == ATOM && !atom(p))) { return false; }
    return !p->depth && p->state[0] == DONE;
}
bool json_quote(const void *data, size_t size, bool (*write)(void *, const void *, size_t), void *context)
{
    const unsigned char *text = data;
    static const char hexes[] = "0123456789abcdef";
    if (!write(context, "\"", 1)) { return false; }
    for (size_t i = 0; i < size; ++i) {
        unsigned char c = text[i];
        if (c < 32) {
            char escape[] = {'\\', 'u', '0', '0', hexes[c >> 4], hexes[c & 15]};
            if (!write(context, escape, sizeof(escape))) { return false; }
        } else {
            if ((c == '"' || c == '\\') && !write(context, "\\", 1)) { return false; }
            if (!write(context, &c, 1)) { return false; }
        }
    }
    return write(context, "\"", 1);
}
