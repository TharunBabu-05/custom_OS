#include "local_socket.h"
#include "heap.h"
#include "desktop_clipboard.h"
#if defined(__aarch64__) && !__STDC_HOSTED__
#include "cpu.h"
#include "smp.h"
#include "smp_lock.h"
#endif
#include <string.h>

enum { ENDPOINT_LIMIT = 64, PACKET_LIMIT = 4 };
struct packet {
    struct local_control *control;
    uint64_t sender;
    unsigned bytes, offset;
    char from[UOS_LOCAL_NAME_MAX + 1];
    unsigned char data[UOS_LOCAL_MSG_MAX];
};
struct endpoint {
    struct endpoint *next, *peer, *listener;
    uint64_t token, destination, owner, domain;
    char name[UOS_LOCAL_NAME_MAX + 1];
    unsigned type, backlog, head, count, roots;
    struct uos_tty_size terminal_size;
    bool connected, reachable, tty, master, write_closed, unclaimed, soft_eof;
    unsigned tty_mode, tty_events, tty_bytes;
    uint8_t tty_line[UOS_LOCAL_MSG_MAX];
    struct packet packets[PACKET_LIMIT];
};
static struct endpoint *endpoints;
static unsigned endpoint_count;
static uint64_t sequence;

static struct endpoint *lookup(uint64_t token)
{
    for (struct endpoint *socket = endpoints; socket; socket = socket->next) {
        if (socket->token == token) { return socket; }
    }
    return NULL;
}

static unsigned name_bytes(const char *name)
{
    if (!name || !*name) { return 0; }
    for (unsigned i = 0; i <= UOS_LOCAL_NAME_MAX; ++i) {
        unsigned char ch = (unsigned char)name[i];
        if (!ch) { return i; }
        if (ch < 33 || ch > 126) { return 0; }
    }
    return 0;
}

static struct endpoint *named(const char *name, uint64_t domain)
{
    for (struct endpoint *socket = endpoints; socket; socket = socket->next) {
        const char *a = socket->name, *b = name;
        while (*a && *a == *b) {
            ++a;
            ++b;
        }
        if (*a == *b && socket->domain == domain) { return socket; }
    }
    return NULL;
}

int64_t local_socket_open_in(uint64_t owner, unsigned type, uint64_t domain)
{
    if (type != UOS_SOCK_STREAM && type != UOS_SOCK_DGRAM) { return UOS_ERROR; }
    if (endpoint_count >= ENDPOINT_LIMIT || sequence >= INT64_MAX) { return UOS_ENOSPC; }
    struct endpoint *socket = kcalloc(1, sizeof(*socket));
    if (!socket) { return UOS_ENOMEM; }
    socket->type = type;
    socket->roots = 1;
    socket->owner = owner;
    socket->domain = domain;
    socket->token = ++sequence;
    socket->next = endpoints;
    endpoints = socket;
    ++endpoint_count;
    return (int64_t)socket->token;
}
int64_t local_socket_open(uint64_t owner, unsigned type) { return local_socket_open_in(owner, type, 0); }

static void discard(struct endpoint *socket)
{
    struct endpoint **link = &endpoints;
    while (*link != socket) { link = &(*link)->next; }
    *link = socket->next;
    if (socket->peer) { socket->peer->peer = NULL; }
    for (unsigned i = 0; i < PACKET_LIMIT; ++i) {
        struct local_control *control = socket->packets[i].control;
        if (control) { control->dispose(control); }
    }
    --endpoint_count;
    (void)kfree(socket);
}

/* File and network objects cannot own local sockets. Mark the only graph
 * with cycles, the local socket descriptors carried in receive queues. */
static void collect(void)
{
    for (struct endpoint *row = endpoints; row; row = row->next) { row->reachable = row->roots != 0; }
    bool progress;
    do {
        progress = false;
        for (struct endpoint *row = endpoints; row; row = row->next) {
            if (!row->reachable &&
                ((row->listener && row->listener->reachable) ||
                 (row->unclaimed && row->peer && row->peer->reachable))) {
                row->reachable = true;
                progress = true;
            }
            if (!row->reachable) { continue; }
            for (unsigned i = 0; i < PACKET_LIMIT; ++i) {
                const struct local_control *control = row->packets[i].control;
                if (!control) { continue; }
                for (unsigned j = 0; j < control->targets; ++j) {
                    struct endpoint *target = lookup(control->sockets[j]);
                    if (target && !target->reachable) {
                        target->reachable = true;
                        progress = true;
                    }
                }
            }
        }
    } while (progress);
    struct endpoint *row = endpoints;
    while (row) {
        struct endpoint *next = row->next;
        if (!row->reachable) { discard(row); }
        row = next;
    }
}

bool local_socket_retain(uint64_t token)
{
    struct endpoint *socket = lookup(token);
    if (!socket || socket->roots == UINT32_MAX) { return false; }
    ++socket->roots;
    return true;
}

void local_socket_close(uint64_t token)
{
    struct endpoint *socket = lookup(token);
    if (socket && socket->roots && !--socket->roots) { collect(); }
}

int64_t local_socket_bind(uint64_t token, const char *name)
{
    struct endpoint *socket = lookup(token);
    if (!socket) { return UOS_EBADF; }
    unsigned bytes = name_bytes(name);
    if (!bytes || socket->name[0] || socket->connected) { return UOS_ERROR; }
    if (!socket->domain && socket->owner != CLIP_OWNER && bytes == sizeof(CLIP_NAME) - 1) {
        const char *reserved = CLIP_NAME, *part = name;
        while (*reserved && *reserved == *part) {
            ++reserved;
            ++part;
        }
        if (!*reserved) { return UOS_EACCES; }
    }
    if (named(name, socket->domain)) { return UOS_EEXIST; }
    memcpy(socket->name, name, bytes + 1);
    return 0;
}

int64_t local_socket_listen(uint64_t token, unsigned backlog)
{
    struct endpoint *socket = lookup(token);
    if (!socket) { return UOS_EBADF; }
    if (socket->type != UOS_SOCK_STREAM || !socket->name[0] || socket->connected || !backlog ||
        backlog > UOS_LOCAL_BACKLOG_MAX) {
        return UOS_ERROR;
    }
    socket->backlog = backlog;
    return 0;
}

static struct endpoint *pending(const struct endpoint *listener, unsigned *count)
{
    struct endpoint *first = NULL;
    *count = 0;
    for (struct endpoint *socket = endpoints; socket; socket = socket->next) {
        if (socket->listener != listener) { continue; }
        ++*count;
        if (!first || socket->token < first->token) { first = socket; }
    }
    return first;
}

int64_t local_socket_connect(uint64_t token, const char *name)
{
    struct endpoint *socket = lookup(token);
    if (!socket) { return UOS_EBADF; }
    if (!name_bytes(name) || socket->connected || socket->backlog) { return UOS_ERROR; }
    struct endpoint *target = named(name, socket->domain);
    if (!target || target->type != socket->type) { return UOS_ENOENT; }
    if (socket->type == UOS_SOCK_DGRAM) {
        socket->destination = target->token;
        return 0;
    }
    if (!target->backlog) { return UOS_ENOENT; }
    unsigned count;
    (void)pending(target, &count);
    if (count >= target->backlog) { return UOS_EAGAIN; }
    int64_t peer = local_socket_open_in(target->owner, UOS_SOCK_STREAM, target->domain);
    if (peer < 0) { return peer; }
    struct endpoint *accepted = endpoints;
    accepted->listener = target;
    accepted->roots = 0;
    accepted->connected = true;
    accepted->peer = socket;
    socket->connected = true;
    socket->peer = accepted;
    return 0;
}

int64_t local_socket_accept(uint64_t token)
{
    struct endpoint *socket = lookup(token);
    if (!socket || !socket->backlog) { return UOS_EBADF; }
    unsigned count;
    struct endpoint *next = pending(socket, &count);
    if (!next) { return UOS_EAGAIN; }
    next->listener = NULL;
    next->roots = 1;
    return (int64_t)next->token;
}
int64_t local_socket_pair(uint64_t owner, uint64_t ends[2])
{
    int64_t first = local_socket_open(owner, UOS_SOCK_STREAM);
    if (first < 0) { return first; }
    int64_t second = local_socket_open(owner, UOS_SOCK_STREAM);
    if (second < 0) {
        local_socket_close((uint64_t)first);
        return second;
    }
    struct endpoint *read = lookup((uint64_t)first), *write = lookup((uint64_t)second);
    read->connected = write->connected = true;
    read->peer = write;
    write->peer = read;
    ends[0] = (uint64_t)first;
    ends[1] = (uint64_t)second;
    return 0;
}
/* Task 579: a connected stream end's peer and the packets queued at both
 * ends, so a checkpoint can tell an empty pipe held at both ends. */
int64_t local_socket_pipe_state(uint64_t token, uint64_t *peer, unsigned *queued)
{
    const struct endpoint *socket = lookup(token);
    if (!socket || !socket->peer || socket->tty || socket->type != UOS_SOCK_STREAM || socket->write_closed ||
        socket->peer->write_closed) {
        return UOS_EBADF;
    }
    *peer = socket->peer->token;
    *queued = socket->count + socket->peer->count;
    return 0;
}
int64_t local_socket_pty(uint64_t owner, uint64_t ends[2])
{
    int64_t result = local_socket_pair(owner, ends);
    if (result) { return result; }
    struct endpoint *master = lookup(ends[0]), *slave = lookup(ends[1]);
    master->tty = slave->tty = master->master = true;
    master->tty_mode = slave->tty_mode = UOS_TTY_DEFAULT;
    master->terminal_size = slave->terminal_size = (struct uos_tty_size){80, 24};
    return 0;
}
int64_t local_socket_ptmx(uint64_t owner)
{
    uint64_t pair[2];
    int64_t result = local_socket_pty(owner, pair);
    if (result) { return result; }
    struct endpoint *slave = lookup(pair[1]);
    slave->unclaimed = true;
    slave->roots = 0;
    return (int64_t)pair[0];
}
int64_t local_socket_pty_peer(uint64_t token, bool claim)
{
    struct endpoint *master = lookup(token);
    if (!master || !master->master || !master->peer) { return UOS_ENOTTY; }
    struct endpoint *slave = master->peer;
    if (claim) {
        if (!slave->unclaimed) { return UOS_EBUSY; }
        slave->roots = 1;
        slave->unclaimed = false;
    }
    return (int64_t)slave->token;
}
unsigned local_socket_pty_events(uint64_t token)
{
    struct endpoint *master = lookup(token);
    if (!master || !master->master) { return 0; }
    unsigned events = master->tty_events;
    master->tty_events = 0;
    return events;
}
bool local_socket_pty_slave(uint64_t token)
{
    struct endpoint *tty = lookup(token);
    return tty && tty->tty && !tty->master;
}
static unsigned tty_room(const struct endpoint *tty)
{
    unsigned tail = tty->count ? tty->packets[(tty->head + tty->count - 1) % PACKET_LIMIT].bytes : UOS_LOCAL_MSG_MAX;
    return (PACKET_LIMIT - tty->count) * UOS_LOCAL_MSG_MAX + UOS_LOCAL_MSG_MAX - tail;
}
static void tty_put(struct endpoint *receiver, const uint8_t *data, unsigned n)
{
    while (n) {
        struct packet *tail =
            receiver->count ? &receiver->packets[(receiver->head + receiver->count - 1) % PACKET_LIMIT] : NULL;
        if (!tail || tail->bytes == UOS_LOCAL_MSG_MAX) {
            tail = &receiver->packets[(receiver->head + receiver->count++) % PACKET_LIMIT];
            tail->bytes = tail->offset = 0;
            tail->control = NULL;
            tail->from[0] = 0;
        }
        unsigned size = UOS_LOCAL_MSG_MAX - tail->bytes;
        if (size > n) { size = n; }
        memcpy(tail->data + tail->bytes, data, size);
        tail->bytes += size;
        data += size;
        n -= size;
    }
}
static void tty_record(struct endpoint *receiver, const uint8_t *data, unsigned n)
{
    struct packet *row = &receiver->packets[(receiver->head + receiver->count++) % PACKET_LIMIT];
    row->bytes = n;
    row->offset = 0;
    row->control = NULL;
    row->from[0] = 0;
    memcpy(row->data, data, n);
}
int64_t local_socket_pty_mode(uint64_t token, unsigned mode, bool set)
{
    struct endpoint *tty = lookup(token);
    if (!tty || !tty->tty) { return UOS_ENOTTY; }
    if (!set) { return tty->tty_mode; }
    if (mode > UOS_TTY_DEFAULT) { return UOS_ERROR; }
    struct endpoint *master = tty->master ? tty : tty->peer;
    if (master && !(mode & UOS_TTY_ICANON) && master->tty_bytes && master->peer) {
        if (master->peer->count == PACKET_LIMIT) { return UOS_EAGAIN; }
        tty_record(master->peer, master->tty_line, master->tty_bytes);
        master->tty_bytes = 0;
    }
    tty->tty_mode = mode;
    if (tty->peer) { tty->peer->tty_mode = mode; }
    return 0;
}

int64_t local_socket_pty_ioctl(uint64_t token, unsigned request, struct uos_tty_size *size)
{
    struct endpoint *tty = lookup(token);
    if (!tty || !tty->tty) { return UOS_ENOTTY; }
    if (request == UOS_IOCTL_TTY_SIZE && size) {
        *size = tty->terminal_size;
        return 0;
    }
    if (!tty->master) { return UOS_EACCES; }
    if (request == UOS_IOCTL_PTY_EOF) {
        if (tty->peer && tty->tty_bytes) {
            if (tty->peer->count == PACKET_LIMIT) { return UOS_EAGAIN; }
            tty_record(tty->peer, tty->tty_line, tty->tty_bytes);
            tty->tty_bytes = 0;
        }
        tty->write_closed = true;
        return 0;
    }
    if (request != UOS_IOCTL_PTY_RESIZE || !size || !size->columns || !size->rows || size->columns > 1024 ||
        size->rows > 1024) {
        return UOS_ERROR;
    }
    if (tty->terminal_size.rows != size->rows || tty->terminal_size.columns != size->columns) {
        tty->tty_events |= 1u << UOS_SIGWINCH;
    }
    tty->terminal_size = *size;
    if (tty->peer) { tty->peer->terminal_size = *size; }
    return 0;
}

static bool tty_input(struct endpoint *tty, uint8_t ch)
{
    struct endpoint *slave = tty->peer;
    bool echo = (tty->tty_mode & UOS_TTY_ECHO) != 0, canonical = (tty->tty_mode & UOS_TTY_ICANON) != 0;
    static const uint8_t erase[] = "\b \b", line[] = "\r\n";
    if ((tty->tty_mode & UOS_TTY_ISIG) && (ch == 3 || ch == 26)) {
        tty->tty_bytes = 0;
        tty->tty_events |= 1u << (ch == 3 ? UOS_SIGINT : UOS_SIGTSTP);
        return true;
    }
    if (echo && tty_room(tty) < 3) { return false; }
    if (canonical) {
        if (ch == 127 || ch == 8 || ch == 21) {
            if (!tty->tty_bytes) { return true; }
            if (ch == 21) {
                tty->tty_bytes = 0;
            } else {
                do {
                    --tty->tty_bytes;
                } while (tty->tty_bytes && (tty->tty_line[tty->tty_bytes] & 0xc0) == 0x80);
            }
            if (echo) { tty_put(tty, erase, 3); }
            return true;
        }
        if (ch == '\r') { ch = '\n'; }
        if (ch == '\n' || ch == 4) {
            unsigned total = tty->tty_bytes + (ch == '\n');
            if (slave->count == PACKET_LIMIT || slave->soft_eof) { return false; }
            if (!total) {
                slave->soft_eof = true;
            } else {
                if (ch == '\n') { tty->tty_line[tty->tty_bytes] = ch; }
                tty_record(slave, tty->tty_line, total);
            }
            tty->tty_bytes = 0;
        } else if (tty->tty_bytes < sizeof(tty->tty_line) - 1) {
            tty->tty_line[tty->tty_bytes++] = ch;
        } else {
            return true;
        }
    } else {
        if (!tty_room(slave)) { return false; }
        tty_put(slave, &ch, 1);
    }
    if (echo && ch != 4) {
        if (ch == '\n' && (tty->tty_mode & UOS_TTY_OPOST)) {
            tty_put(tty, line, 2);
        } else {
            tty_put(tty, &ch, 1);
        }
    }
    return true;
}
static int64_t tty_send(struct endpoint *tty, const struct local_packet *packet)
{
    if (packet->control) { return UOS_EACCES; }
    if (!tty->master) {
        unsigned bytes = packet->bytes;
        if (tty->tty_mode & UOS_TTY_OPOST) {
            for (unsigned i = 0; i < packet->bytes; ++i) { bytes += packet->data[i] == '\n'; }
        }
        if (bytes > tty_room(tty->peer)) { return UOS_EAGAIN; }
    }
    unsigned n = 0;
    while (n < packet->bytes) {
        uint8_t ch = packet->data[n];
        if (tty->master) {
            if (!tty_input(tty, ch)) { break; }
        } else {
            bool newline = ch == '\n' && (tty->tty_mode & UOS_TTY_OPOST);
            if (tty_room(tty->peer) < 1u + newline) { break; }
            if (newline) { tty_put(tty->peer, (const uint8_t *)"\r", 1); }
            tty_put(tty->peer, &ch, 1);
        }
        ++n;
    }
    return n ? (int64_t)n : UOS_EAGAIN;
}

int64_t local_socket_send(uint64_t token, const struct local_packet *packet)
{
    struct endpoint *socket = lookup(token);
    if (!socket || socket->backlog) { return UOS_EBADF; }
    if (packet->bytes > UOS_LOCAL_MSG_MAX) { return UOS_EMSGSIZE; }
    struct endpoint *peer;
    if (socket->type == UOS_SOCK_STREAM) {
        if (!socket->connected || (packet->name && *packet->name)) { return UOS_ERROR; }
        if (socket->write_closed) { return UOS_EPIPE; }
        if (!packet->bytes) { return packet->control ? UOS_ERROR : 0; }
        peer = socket->peer;
    } else if (packet->name && *packet->name) {
        if (!name_bytes(packet->name)) { return UOS_ERROR; }
        peer = named(packet->name, socket->domain);
        if (!peer || peer->type != UOS_SOCK_DGRAM) { return UOS_ENOENT; }
    } else {
        peer = lookup(socket->destination);
    }
    if (!peer || (packet->reply_to && peer->token != packet->reply_to)) { return UOS_EPIPE; }
    if (peer->owner == CLIP_OWNER && !packet->desktop_clipboard) { return UOS_EACCES; }
    if (peer->owner == CLIP_OWNER && !packet->bytes) { return UOS_ERROR; }
    if (socket->tty) { return tty_send(socket, packet); }
    if (peer->count == PACKET_LIMIT) { return UOS_EAGAIN; }
    struct packet *row = &peer->packets[(peer->head + peer->count) % PACKET_LIMIT];
    row->bytes = packet->bytes;
    row->offset = 0;
    row->control = packet->control;
    row->sender = socket->token;
    memcpy(row->from, socket->name, sizeof(row->from));
    if (row->bytes) { memcpy(row->data, packet->data, row->bytes); }
    ++peer->count;
    return packet->bytes;
}

int64_t local_pipe_write_from(uint64_t token, size_t bytes, local_pipe_fill fill, void *context)
{
    struct endpoint *socket = lookup(token);
    if (!socket || socket->tty || !socket->connected || socket->type != UOS_SOCK_STREAM) { return UOS_EBADF; }
    if (!socket->peer || socket->write_closed) { return UOS_EPIPE; }
    struct endpoint *peer = socket->peer;
    if (peer->count == PACKET_LIMIT) { return UOS_EAGAIN; }
    struct packet *row = &peer->packets[(peer->head + peer->count) % PACKET_LIMIT];
    if (bytes > sizeof(row->data)) { bytes = sizeof(row->data); }
    int64_t result = fill(context, row->data, bytes);
    if (result > (int64_t)bytes) { return UOS_ERROR; }
    if (result > 0) {
        row->bytes = (unsigned)result;
        row->offset = 0;
        row->control = NULL;
        row->sender = socket->token;
        row->from[0] = 0;
        ++peer->count;
    }
    return result;
}

int64_t local_socket_peek(uint64_t token, struct local_packet *packet)
{
    struct endpoint *socket = lookup(token);
    if (!socket || socket->backlog) { return UOS_EBADF; }
    if (!socket->count) {
        if (socket->soft_eof) {
            socket->soft_eof = false;
            return 0;
        }
        return socket->type == UOS_SOCK_STREAM && socket->connected && (!socket->peer || socket->peer->write_closed)
            ? 0
            : UOS_EAGAIN;
    }
    const struct packet *row = &socket->packets[socket->head];
    *packet = (struct local_packet){
        .data = row->data + row->offset,
        .name = row->from,
        .control = row->control,
        .bytes = row->bytes - row->offset,
        .datagram = socket->type == UOS_SOCK_DGRAM,
        .sender = row->sender};
    return 1;
}

void local_socket_consume(uint64_t token, unsigned bytes)
{
    struct endpoint *socket = lookup(token);
    struct packet *row = &socket->packets[socket->head];
    struct local_control *control = row->control;
    row->control = NULL;
    row->offset += bytes;
    if (socket->type == UOS_SOCK_DGRAM || row->offset == row->bytes) {
        socket->head = (socket->head + 1) % PACKET_LIMIT;
        --socket->count;
    }
    if (control) {
        control->dispose(control);
        collect();
    }
}

bool local_socket_slice_io(uint64_t token, void *data, size_t bytes, bool reading, int64_t *result)
{
    struct endpoint *socket = lookup(token);
    if (!socket || !socket->connected || socket->backlog || socket->tty || socket->type != UOS_SOCK_STREAM ||
        !socket->peer || socket->peer->tty) {
        return false;
    }
    if (!bytes) {
        *result = 0;
        return true;
    }
#if defined(__aarch64__) && !__STDC_HOSTED__
    static struct smp_lock locks[16];
    uint64_t queue_owner = reading ? socket->token : socket->peer->token;
    struct smp_lock *lock = &locks[queue_owner % (sizeof(locks) / sizeof(*locks))];
    enum io_lock_rank previous;
    if (!smp_io_lock_acquire(lock, IO_SOCKET, &previous)) { return false; }
#endif
    bool local = true;
    if (reading) {
        struct local_packet packet;
        int64_t ready = local_socket_peek(token, &packet);
        if (ready > 0 && packet.control) {
            local = false;
        } else if (ready <= 0) {
            *result = ready;
        } else {
            unsigned count = bytes < packet.bytes ? (unsigned)bytes : packet.bytes;
            memcpy(data, packet.data, count);
            local_socket_consume(token, count);
            *result = count;
        }
    } else {
        *result = local_socket_send(token, &(struct local_packet){.data = data, .bytes = (unsigned)bytes});
    }
#if defined(__aarch64__) && !__STDC_HOSTED__
    smp_io_lock_release(lock, IO_SOCKET, previous);
#endif
    return local;
}

unsigned local_socket_ready(uint64_t token)
{
    const struct endpoint *socket = lookup(token);
    if (!socket) { return UOS_EVENT_HANGUP; }
    if (socket->backlog) {
        unsigned count;
        return pending(socket, &count) ? UOS_EVENT_READ : 0;
    }
    unsigned ready = (socket->count || socket->soft_eof) ? UOS_EVENT_READ : 0;
    if (socket->type == UOS_SOCK_STREAM) {
        if (socket->connected && !socket->peer) { return ready | UOS_EVENT_READ | UOS_EVENT_HANGUP; }
        if (socket->peer && socket->peer->write_closed) { ready |= UOS_EVENT_READ; }
        if (socket->write_closed) {
            ready |= UOS_EVENT_WRITE_CLOSED;
        } else if (socket->peer &&
                   (socket->tty ? tty_room(socket->peer) >= 2 &&
                            (!socket->master || !(socket->tty_mode & UOS_TTY_ECHO) || tty_room(socket) >= 3)
                                : socket->peer->count < PACKET_LIMIT)) {
            ready |= UOS_EVENT_WRITE;
        }
    } else {
        const struct endpoint *peer = lookup(socket->destination);
        if (!socket->destination || (peer && peer->count < PACKET_LIMIT)) { ready |= UOS_EVENT_WRITE; }
        if (socket->destination && !peer) { ready |= UOS_EVENT_HANGUP; }
    }
    return ready;
}
int64_t local_socket_pty_read(uint64_t token, void *data, size_t bytes)
{
    if (!bytes) { return 0; }
    struct local_packet packet;
    int64_t result = local_socket_peek(token, &packet);
    if (result <= 0) { return result; }
    unsigned count = bytes < packet.bytes ? (unsigned)bytes : packet.bytes;
    memcpy(data, packet.data, count);
    local_socket_consume(token, count);
    return count;
}

unsigned local_socket_pending_files(uint64_t owner)
{
    unsigned count = 0;
    for (const struct endpoint *socket = endpoints; socket; socket = socket->next) {
        if (socket->owner != owner) { continue; }
        for (unsigned i = 0; i < PACKET_LIMIT; ++i) {
            const struct local_control *control = socket->packets[i].control;
            if (control) { count += control->files; }
        }
    }
    return count;
}
