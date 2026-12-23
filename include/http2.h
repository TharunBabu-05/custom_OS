#ifndef OS_HTTP2_H
#define OS_HTTP2_H
#include "http1.h"

enum { HTTP2_STREAMS = 2, HTTP2_FRAME = 16384, HTTP2_HEADERS = 4096 };
struct http2_workspace {
    uint8_t frame[HTTP2_FRAME];
    uint8_t headers[HTTP2_HEADERS];
};
bool http2_get_pair(
    struct http1_io *, struct http2_workspace *, const char *authority, const char *const paths[HTTP2_STREAMS],
    bool (*output)(void *, unsigned, const void *, size_t), void *);
#endif
