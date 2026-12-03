#include "host_assert.h"
#include "local_socket.h"
#include "heap.h"
#include "kfile.h"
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
enum fs_result kfile_close(uint64_t owner,uint64_t file)
{
    assert(owner==LOCAL_FILE_ESCROW && file==42);
    ++discarded;
    return FS_OK;
}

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
    const struct local_packet send={.data=(const unsigned char *)"abc",.bytes=3,.file=42,.rights=UOS_READ};
    for (unsigned i=0;i<4;++i) { assert(local_socket_send(client,&send)==3); }
    assert(local_socket_send(client,&send)==UOS_EAGAIN && !local_socket_ready(client));
    struct local_packet view;
    assert(local_socket_peek(server,&view)==1 && view.file==42 && view.bytes==3);
    assert(local_socket_pending_files(1)==4 && !local_socket_pending_files(2));
    local_socket_consume(server,1,false);
    assert(discarded==1 && local_socket_peek(server,&view)==1 && view.bytes==2 &&
           !view.file && !memcmp(view.data,"bc",2));
    local_socket_close(client);
    assert(local_socket_ready(server)&UOS_EVENT_HANGUP);
    local_socket_close(server);
    local_socket_close(listener);
    assert(!allocated && discarded==4);
    puts("PASS: local backlog rollback, backpressure, stream offsets and ancillary cleanup.");
    return 0;
}
