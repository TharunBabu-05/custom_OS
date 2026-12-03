#include "host_assert.h"
#include "local_socket.h"
#include "heap.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned allocated,discarded;
static bool deny;

void *kcalloc(size_t count,size_t bytes)
{
    if (deny) { return NULL; }
    void *p=calloc(count,bytes);
    if (p) { ++allocated; }
    return p;
}
bool kfree(void *pointer)
{
    if (pointer) { --allocated;free(pointer); }
    return true;
}
static void dispose(struct local_control *control) { assert(control);++discarded; }

int main(void)
{
    int64_t listener=local_socket_open(1,UOS_SOCK_STREAM),client=local_socket_open(2,UOS_SOCK_STREAM);
    assert(listener>0 && client>0 && !local_socket_bind(listener,"/tmp/host"));
    assert(!local_socket_listen(listener,1) && local_socket_accept(listener)==UOS_EAGAIN);
    deny=true;
    assert(local_socket_connect(client,"/tmp/host")==UOS_ENOMEM);
    deny=false;
    assert(!local_socket_ready(listener) && !local_socket_connect(client,"/tmp/host"));
    assert(local_socket_ready(listener)==UOS_EVENT_READ);
    int64_t server=local_socket_accept(listener);
    assert(server>0 && local_socket_accept(listener)==UOS_EAGAIN);
    struct local_control file={.dispose=dispose,.files=1};
    const struct local_packet send={.data=(const unsigned char *)"abc",.bytes=3,.control=&file};
    for (unsigned i=0;i<4;++i) { assert(local_socket_send(client,&send)==3); }
    assert(local_socket_send(client,&send)==UOS_EAGAIN && !local_socket_ready(client));
    struct local_packet view;
    assert(local_socket_peek(server,&view)==1 && view.control==&file && view.bytes==3);
    assert(local_socket_pending_files(1)==4 && !local_socket_pending_files(2));
    local_socket_consume(server,1);
    assert(discarded==1 && local_socket_peek(server,&view)==1 && view.bytes==2 &&
           !view.control && !memcmp(view.data,"bc",2));
    local_socket_close(client);
    assert(local_socket_ready(server)&UOS_EVENT_HANGUP);
    local_socket_close(server);
    local_socket_close(listener);
    assert(!allocated && discarded==4);
    puts("PASS: local backlog rollback, backpressure, stream offsets and ancillary cleanup.");
    client=local_socket_open(1,UOS_SOCK_DGRAM);
    server=local_socket_open(2,UOS_SOCK_DGRAM);
    assert(!local_socket_bind(client,"client") && !local_socket_bind(server,"server"));
    struct local_control to_client={.dispose=dispose,.targets=1,.sockets={(uint64_t)client}};
    struct local_control to_server={.dispose=dispose,.targets=1,.sockets={(uint64_t)server}};
    assert(!local_socket_send(client,&(struct local_packet){.name="server",.control=&to_client}));
    assert(!local_socket_send(server,&(struct local_packet){.name="client",.control=&to_server}));
    local_socket_close(client);
    assert(allocated==2 && local_socket_peek(client,&view)==1 && view.control==&to_server);
    local_socket_close(server);
    assert(!allocated && discarded==6);
    puts("PASS: local ancillary reachability and collection of cycles.");
    return 0;
}
