#ifndef OS_HTTP_NET_H
#define OS_HTTP_NET_H
#include "http1.h"
#include "tls_net.h"
struct http_net {
    struct tls_net *tcp;
    struct tls13_channel *tls;
};
struct http1_io http_net_io(struct http_net *);
#endif
