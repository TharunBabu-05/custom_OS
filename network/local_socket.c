#include "local_socket.h"
#include "heap.h"
#include <string.h>

enum { ENDPOINT_LIMIT=64, PACKET_LIMIT=4 };
struct packet {
    struct local_control *control;
    unsigned bytes,offset;
    char from[UOS_LOCAL_NAME_MAX+1];
    unsigned char data[UOS_LOCAL_MSG_MAX];
};
struct endpoint {
    struct endpoint *next,*peer,*listener;
    uint64_t token,destination,owner;
    char name[UOS_LOCAL_NAME_MAX+1];
    unsigned type,backlog,head,count,roots;
    struct uos_tty_size terminal_size;
    bool connected,reachable,tty,master,write_closed;
    struct packet packets[PACKET_LIMIT];
};
static struct endpoint *endpoints;
static unsigned endpoint_count;
static uint64_t sequence;

static struct endpoint *lookup(uint64_t token)
{
    for (struct endpoint *socket=endpoints;socket;socket=socket->next) {
        if (socket->token==token) { return socket; }
    }
    return NULL;
}

static unsigned name_bytes(const char *name)
{
    if (!name || !*name) { return 0; }
    for (unsigned i=0;i<=UOS_LOCAL_NAME_MAX;++i) {
        unsigned char ch=(unsigned char)name[i];
        if (!ch) { return i; }
        if (ch<33 || ch>126) { return 0; }
    }
    return 0;
}

static struct endpoint *named(const char *name)
{
    for (struct endpoint *socket=endpoints;socket;socket=socket->next) {
        const char *a=socket->name,*b=name;
        while (*a && *a==*b) { ++a;++b; }
        if (*a==*b) { return socket; }
    }
    return NULL;
}

int64_t local_socket_open(uint64_t owner,unsigned type)
{
    if (type!=UOS_SOCK_STREAM && type!=UOS_SOCK_DGRAM) { return UOS_ERROR; }
    if (endpoint_count>=ENDPOINT_LIMIT || sequence>=INT64_MAX) { return UOS_ENOSPC; }
    struct endpoint *socket=kcalloc(1,sizeof(*socket));
    if (!socket) { return UOS_ENOMEM; }
    socket->type=type;
    socket->roots=1;
    socket->owner=owner;
    socket->token=++sequence;
    socket->next=endpoints;
    endpoints=socket;
    ++endpoint_count;
    return (int64_t)socket->token;
}

static void discard(struct endpoint *socket)
{
    struct endpoint **link=&endpoints;
    while (*link!=socket) { link=&(*link)->next; }
    *link=socket->next;
    if (socket->peer) { socket->peer->peer=NULL; }
    for (unsigned i=0;i<PACKET_LIMIT;++i) {
        struct local_control *control=socket->packets[i].control;
        if (control) { control->dispose(control); }
    }
    --endpoint_count;
    (void)kfree(socket);
}

/* File and network objects cannot own local sockets. Mark the only graph
 * with cycles, the local socket descriptors carried in receive queues. */
static void collect(void)
{
    for (struct endpoint *row=endpoints;row;row=row->next) { row->reachable=row->roots!=0; }
    bool progress;
    do {
        progress=false;
        for (struct endpoint *row=endpoints;row;row=row->next) {
            if (!row->reachable && row->listener && row->listener->reachable) {
                row->reachable=true;progress=true;
            }
            if (!row->reachable) { continue; }
            for (unsigned i=0;i<PACKET_LIMIT;++i) {
                const struct local_control *control=row->packets[i].control;
                if (!control) { continue; }
                for (unsigned j=0;j<control->targets;++j) {
                    struct endpoint *target=lookup(control->sockets[j]);
                    if (target && !target->reachable) { target->reachable=true;progress=true; }
                }
            }
        }
    } while (progress);
    struct endpoint *row=endpoints;
    while (row) {
        struct endpoint *next=row->next;
        if (!row->reachable) { discard(row); }
        row=next;
    }
}

bool local_socket_retain(uint64_t token)
{
    struct endpoint *socket=lookup(token);
    if (!socket || socket->roots==UINT32_MAX) { return false; }
    ++socket->roots;
    return true;
}

void local_socket_close(uint64_t token)
{
    struct endpoint *socket=lookup(token);
    if (socket && socket->roots && !--socket->roots) { collect(); }
}

int64_t local_socket_bind(uint64_t token,const char *name)
{
    struct endpoint *socket=lookup(token);
    if (!socket) { return UOS_EBADF; }
    unsigned bytes=name_bytes(name);
    if (!bytes || socket->name[0] || socket->connected) { return UOS_ERROR; }
    if (named(name)) { return UOS_EEXIST; }
    memcpy(socket->name,name,bytes+1);
    return 0;
}

int64_t local_socket_listen(uint64_t token,unsigned backlog)
{
    struct endpoint *socket=lookup(token);
    if (!socket) { return UOS_EBADF; }
    if (socket->type!=UOS_SOCK_STREAM || !socket->name[0] || socket->connected ||
        !backlog || backlog>UOS_LOCAL_BACKLOG_MAX) { return UOS_ERROR; }
    socket->backlog=backlog;
    return 0;
}

static struct endpoint *pending(const struct endpoint *listener,unsigned *count)
{
    struct endpoint *first=NULL;
    *count=0;
    for (struct endpoint *socket=endpoints;socket;socket=socket->next) {
        if (socket->listener!=listener) { continue; }
        ++*count;
        if (!first || socket->token<first->token) { first=socket; }
    }
    return first;
}

int64_t local_socket_connect(uint64_t token,const char *name)
{
    struct endpoint *socket=lookup(token);
    if (!socket) { return UOS_EBADF; }
    if (!name_bytes(name) || socket->connected || socket->backlog) { return UOS_ERROR; }
    struct endpoint *target=named(name);
    if (!target || target->type!=socket->type) { return UOS_ENOENT; }
    if (socket->type==UOS_SOCK_DGRAM) { socket->destination=target->token;return 0; }
    if (!target->backlog) { return UOS_ENOENT; }
    unsigned count;
    (void)pending(target,&count);
    if (count>=target->backlog) { return UOS_EAGAIN; }
    int64_t peer=local_socket_open(target->owner,UOS_SOCK_STREAM);
    if (peer<0) { return peer; }
    struct endpoint *accepted=endpoints;
    accepted->listener=target;
    accepted->roots=0;
    accepted->connected=true;
    accepted->peer=socket;
    socket->connected=true;
    socket->peer=accepted;
    return 0;
}

int64_t local_socket_accept(uint64_t token)
{
    struct endpoint *socket=lookup(token);
    if (!socket || !socket->backlog) { return UOS_EBADF; }
    unsigned count;
    struct endpoint *next=pending(socket,&count);
    if (!next) { return UOS_EAGAIN; }
    next->listener=NULL;
    next->roots=1;
    return (int64_t)next->token;
}
int64_t local_socket_pair(uint64_t owner,uint64_t ends[2])
{
    int64_t first=local_socket_open(owner,UOS_SOCK_STREAM);
    if (first<0) { return first; }
    int64_t second=local_socket_open(owner,UOS_SOCK_STREAM);
    if (second<0) { local_socket_close((uint64_t)first);return second; }
    struct endpoint *read=lookup((uint64_t)first),*write=lookup((uint64_t)second);
    read->connected=write->connected=true;
    read->peer=write;write->peer=read;
    ends[0]=(uint64_t)first;ends[1]=(uint64_t)second;
    return 0;
}
int64_t local_socket_pty(uint64_t owner,uint64_t ends[2])
{
    int64_t result=local_socket_pair(owner,ends);
    if (result) { return result; }
    struct endpoint *master=lookup(ends[0]),*slave=lookup(ends[1]);
    master->tty=slave->tty=master->master=true;
    master->terminal_size=slave->terminal_size=(struct uos_tty_size){80,24};
    return 0;
}

int64_t local_socket_pty_ioctl(uint64_t token,unsigned request,struct uos_tty_size *size)
{
    struct endpoint *tty=lookup(token);
    if (!tty || !tty->tty) { return UOS_ENOTTY; }
    if (request==UOS_IOCTL_TTY_SIZE && size) { *size=tty->terminal_size;return 0; }
    if (!tty->master) { return UOS_EACCES; }
    if (request==UOS_IOCTL_PTY_EOF) { tty->write_closed=true;return 0; }
    if (request!=UOS_IOCTL_PTY_RESIZE || !size || !size->columns || !size->rows ||
        size->columns>1024 || size->rows>1024) { return UOS_ERROR; }
    tty->terminal_size=*size;
    if (tty->peer) { tty->peer->terminal_size=*size; }
    return 0;
}

int64_t local_socket_send(uint64_t token,const struct local_packet *packet)
{
    struct endpoint *socket=lookup(token);
    if (!socket || socket->backlog) { return UOS_EBADF; }
    if (packet->bytes>UOS_LOCAL_MSG_MAX) { return UOS_EMSGSIZE; }
    struct endpoint *peer;
    if (socket->type==UOS_SOCK_STREAM) {
        if (!socket->connected || (packet->name && *packet->name)) { return UOS_ERROR; }
        if (socket->write_closed) { return UOS_EPIPE; }
        if (!packet->bytes) { return packet->control ? UOS_ERROR : 0; }
        peer=socket->peer;
    } else if (packet->name && *packet->name) {
        if (!name_bytes(packet->name)) { return UOS_ERROR; }
        peer=named(packet->name);
        if (!peer || peer->type!=UOS_SOCK_DGRAM) { return UOS_ENOENT; }
    } else {
        peer=lookup(socket->destination);
    }
    if (!peer) { return UOS_EPIPE; }
    if (peer->count==PACKET_LIMIT) { return UOS_EAGAIN; }
    struct packet *row=&peer->packets[(peer->head+peer->count)%PACKET_LIMIT];
    row->bytes=packet->bytes;
    row->offset=0;
    row->control=packet->control;
    memcpy(row->from,socket->name,sizeof(row->from));
    if (row->bytes) { memcpy(row->data,packet->data,row->bytes); }
    ++peer->count;
    return packet->bytes;
}

int64_t local_socket_peek(uint64_t token,struct local_packet *packet)
{
    const struct endpoint *socket=lookup(token);
    if (!socket || socket->backlog) { return UOS_EBADF; }
    if (!socket->count) {
        return socket->type==UOS_SOCK_STREAM && socket->connected &&
            (!socket->peer || socket->peer->write_closed) ? 0 : UOS_EAGAIN;
    }
    const struct packet *row=&socket->packets[socket->head];
    *packet=(struct local_packet){.data=row->data+row->offset,.name=row->from,.control=row->control,
        .bytes=row->bytes-row->offset,.datagram=socket->type==UOS_SOCK_DGRAM};
    return 1;
}

void local_socket_consume(uint64_t token,unsigned bytes)
{
    struct endpoint *socket=lookup(token);
    struct packet *row=&socket->packets[socket->head];
    struct local_control *control=row->control;
    row->control=NULL;
    row->offset+=bytes;
    if (socket->type==UOS_SOCK_DGRAM || row->offset==row->bytes) {
        socket->head=(socket->head+1)%PACKET_LIMIT;
        --socket->count;
    }
    if (control) { control->dispose(control);collect(); }
}

unsigned local_socket_ready(uint64_t token)
{
    const struct endpoint *socket=lookup(token);
    if (!socket) { return UOS_EVENT_HANGUP; }
    if (socket->backlog) {
        unsigned count;
        return pending(socket,&count) ? UOS_EVENT_READ : 0;
    }
    unsigned ready=socket->count ? UOS_EVENT_READ : 0;
    if (socket->type==UOS_SOCK_STREAM) {
        if (socket->connected && !socket->peer) { return ready|UOS_EVENT_READ|UOS_EVENT_HANGUP; }
        if (socket->peer && socket->peer->write_closed) { ready|=UOS_EVENT_READ; }
        if (socket->write_closed) { ready|=UOS_EVENT_WRITE_CLOSED; }
        else if (socket->peer && socket->peer->count<PACKET_LIMIT) { ready|=UOS_EVENT_WRITE; }
    } else {
        const struct endpoint *peer=lookup(socket->destination);
        if (!socket->destination || (peer && peer->count<PACKET_LIMIT)) { ready|=UOS_EVENT_WRITE; }
        if (socket->destination && !peer) { ready|=UOS_EVENT_HANGUP; }
    }
    return ready;
}

unsigned local_socket_pending_files(uint64_t owner)
{
    unsigned count=0;
    for (const struct endpoint *socket=endpoints;socket;socket=socket->next) {
        if (socket->owner!=owner) { continue; }
        for (unsigned i=0;i<PACKET_LIMIT;++i) {
            const struct local_control *control=socket->packets[i].control;
            if (control) { count+=control->files; }
        }
    }
    return count;
}
