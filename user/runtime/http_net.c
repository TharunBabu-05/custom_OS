#include "http_net.h"
#include "tcp_io.h"

static int64_t read_bytes(void *context, void *out, size_t size)
{
    struct http_net *net = context;
    return net->tls ? tls13_read(net->tls, out, size) : tcp_read_until(net->tcp->socket, out, size, net->tcp->deadline);
}
static bool write_bytes(void *context, const void *in, size_t size)
{
    struct http_net *net = context;
    return net->tls ? tls13_write(net->tls, in, size) : !tcp_write_all(net->tcp->socket, in, size, net->tcp->deadline);
}
struct http1_io http_net_io(struct http_net *net)
{ return (struct http1_io){.context = net, .read = read_bytes, .write = write_bytes}; }
