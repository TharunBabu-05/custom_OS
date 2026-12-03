#include "local_socket.h"
#include "heap.h"
#include "kfile.h"
#include <string.h>

enum { ENDPOINT_LIMIT=64, PACKET_LIMIT=4 };
struct packet {
    uint64_t file;
    unsigned bytes,offset,rights;
    char from[UOS_LOCAL_NAME_MAX+1];
    unsigned char data[UOS_LOCAL_MSG_MAX];
};
struct endpoint {
    struct endpoint *next,*peer,*listener;
    uint64_t token,destination,owner;
    char name[UOS_LOCAL_NAME_MAX+1];
    unsigned type,backlog,head,count;
    bool connected;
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
        if (socket->packets[i].file) { (void)kfile_close(LOCAL_FILE_ESCROW,socket->packets[i].file); }
    }
    --endpoint_count;
    (void)kfree(socket);
}

void local_socket_close(uint64_t token)
{
    struct endpoint *socket=lookup(token);
    if (!socket) { return; }
    struct endpoint *candidate=endpoints;
    while (candidate) {
        struct endpoint *next=candidate->next;
        if (candidate->listener==socket) { discard(candidate); }
        candidate=next;
    }
    discard(socket);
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
    return (int64_t)next->token;
}

int64_t local_socket_send(uint64_t token,const struct local_packet *packet)
{
    struct endpoint *socket=lookup(token);
    if (!socket || socket->backlog) { return UOS_EBADF; }
    if (packet->bytes>UOS_LOCAL_MSG_MAX) { return UOS_EMSGSIZE; }
    struct endpoint *peer;
    if (socket->type==UOS_SOCK_STREAM) {
        if (!socket->connected || (packet->name && *packet->name)) { return UOS_ERROR; }
        if (!packet->bytes) { return packet->file ? UOS_ERROR : 0; }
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
    row->file=packet->file;
    row->rights=packet->rights;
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
        return socket->type==UOS_SOCK_STREAM && socket->connected && !socket->peer ? 0 : UOS_EAGAIN;
    }
    const struct packet *row=&socket->packets[socket->head];
    *packet=(struct local_packet){.data=row->data+row->offset,.name=row->from,.file=row->file,
        .bytes=row->bytes-row->offset,.rights=row->rights,.datagram=socket->type==UOS_SOCK_DGRAM};
    return 1;
}

void local_socket_consume(uint64_t token,unsigned bytes,bool keep_file)
{
    struct endpoint *socket=lookup(token);
    struct packet *row=&socket->packets[socket->head];
    if (row->file && !keep_file) { (void)kfile_close(LOCAL_FILE_ESCROW,row->file); }
    row->file=0;
    row->rights=0;
    row->offset+=bytes;
    if (socket->type==UOS_SOCK_DGRAM || row->offset==row->bytes) {
        socket->head=(socket->head+1)%PACKET_LIMIT;
        --socket->count;
    }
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
        if (socket->peer && socket->peer->count<PACKET_LIMIT) { ready|=UOS_EVENT_WRITE; }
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
        for (unsigned i=0;i<PACKET_LIMIT;++i) { count+=socket->packets[i].file!=0; }
    }
    return count;
}
