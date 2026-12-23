
#ifndef OUROS_DESKTOP_CLIPBOARD_H
#define OUROS_DESKTOP_CLIPBOARD_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "desktop_canvas.h"
#include "utf8.h"
#define CLIP_NAME "desktop.clipboard"
#define CLIP_OWNER (UINT64_MAX - 9)
enum { CLIP_GET = 1, CLIP_SET, CLIP_CLEAR, CLIP_SET_TYPED, CLIP_GET_TYPED, CLIP_CAPACITY = 511 };
struct clip_reply {
    uint32_t bytes;
    int32_t status;
    uint32_t mime;
};
static inline bool clip_valid(unsigned mime, const void *text, size_t bytes)
{
    const unsigned char *p = text;
    if (bytes > CLIP_CAPACITY || (bytes && !p) || !utf8_text(p, bytes)) { return false; }
    if (mime == CLIP_TEXT_UTF8) { return true; }
    if (mime != CLIP_FILE_PATH || bytes < 2 || p[0] != '/') { return false; }
    size_t start = 1;
    for (size_t i = 1; i <= bytes; ++i) {
        if (i < bytes && (p[i] == '\t' || p[i] == '\r' || p[i] == '\n' || p[i] == '\\')) { return false; }
        if (i < bytes && p[i] != '/') { continue; }
        size_t n = i - start;
        if (!n || (p[start] == '.' && (n == 1 || (n == 2 && p[start + 1] == '.')))) { return false; }
        start = i + 1;
    }
    return true;
}
bool desktop_clip_start(void);
void desktop_clip_stop(void);
void desktop_clip_poll(void);
void desktop_clip_clear(void);
bool desktop_clip_set_typed(unsigned, const void *, size_t);
bool desktop_clip_set(const void *, size_t);
unsigned desktop_clip_get(void *, unsigned);
#endif
