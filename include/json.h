#ifndef OUROS_JSON_H
#define OUROS_JSON_H
#include <stdbool.h>
#include <stddef.h>

enum { JSON_DEPTH = 32, JSON_TOKEN = 4096 };
enum json_event {
    JSON_OBJECT,
    JSON_ARRAY,
    JSON_END_OBJECT,
    JSON_END_ARRAY,
    JSON_KEY,
    JSON_STRING,
    JSON_NUMBER,
    JSON_LITERAL,
    JSON_COLON,
    JSON_COMMA
};
typedef bool (*json_emit)(void *, enum json_event, unsigned, const char *, size_t);
struct json_parser {
    json_emit emit;
    void *context;
    unsigned depth, lex, escape, utf8;
    unsigned char state[JSON_DEPTH + 1], low, high;
    size_t used;
    char token[JSON_TOKEN];
    bool failed;
};
void json_init(struct json_parser *, json_emit, void *);
bool json_feed(struct json_parser *, const void *, size_t);
bool json_finish(struct json_parser *);
/* Serialize one byte string, escaping JSON punctuation and control bytes. */
bool json_quote(const void *, size_t, bool (*)(void *, const void *, size_t), void *);
#endif
