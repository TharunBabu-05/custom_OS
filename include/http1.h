#ifndef OS_HTTP1_H
#define OS_HTTP1_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { HTTP1_BODY_MAX=16*1024*1024,HTTP1_PATH_MAX=240,HTTP1_REDIRECT_MAX=5 };
struct http1_io {
    void *context;
    int64_t (*read)(void *,void *,size_t);
    bool (*write)(void *,const void *,size_t);
    size_t first,last;
    unsigned char buffer[512];
};
struct http1_message {
    char path[HTTP1_PATH_MAX];
    char websocket_key[29];
    char location[512];
    size_t length;
    unsigned status;
    uint32_t age;
    bool chunked,close,has_length,dns_message,websocket,content_encoded;
};
int http1_headers(struct http1_io *,struct http1_message *,bool request);
bool http1_body(struct http1_io *,const struct http1_message *,bool (*)(void *,const void *,size_t),void *);
bool http1_chunk(struct http1_io *,const void *,size_t);
bool http1_websocket_request(struct http1_io *,const char *host,const char *path,const char *key);
bool http1_get(struct http1_io *,const char *host,const char *path,bool close);
bool http1_redirect(const struct http1_message *,const char *host,unsigned port,
    char next_host[254],unsigned *next_port,char target[HTTP1_PATH_MAX]);
bool http1_dns_post(struct http1_io *,const char *host,const char *path,const void *,size_t,bool close);
bool http1_read_exact(struct http1_io *,void *,size_t);
#endif
