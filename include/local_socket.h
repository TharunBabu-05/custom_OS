#ifndef OUROS_LOCAL_SOCKET_H
#define OUROS_LOCAL_SOCKET_H
#include "user_abi.h"
#include <stdbool.h>

#define LOCAL_FILE_ESCROW (UINT64_MAX - 8)
struct local_control {
    void (*dispose)(struct local_control *);
    unsigned targets, files;
    uint64_t sockets[UOS_LOCAL_RIGHTS_MAX];
};
struct local_packet {
    const unsigned char *data;
    const char *name;
    struct local_control *control;
    unsigned bytes;
    bool datagram;
    bool desktop_clipboard;
    uint64_t sender, reply_to;
};

/* Only the boot CPU modifies endpoints. Tokens are validated by the
 * caller's numbered descriptor table before reaching this layer. */
int64_t local_socket_open(uint64_t owner, unsigned type);
int64_t local_socket_open_in(uint64_t owner, unsigned type, uint64_t domain);
int64_t local_socket_pair(uint64_t owner, uint64_t ends[2]);
/* Task 579: a pipe end's peer and the packets queued at both ends. */
int64_t local_socket_pipe_state(uint64_t token, uint64_t *peer, unsigned *queued);
int64_t local_socket_pty(uint64_t owner, uint64_t ends[2]);
int64_t local_socket_ptmx(uint64_t owner);
int64_t local_socket_pty_peer(uint64_t token, bool claim);
unsigned local_socket_pty_events(uint64_t);
int64_t local_socket_pty_mode(uint64_t, unsigned, bool);
bool local_socket_pty_slave(uint64_t);
int64_t local_socket_pty_read(uint64_t, void *, size_t);
int64_t local_socket_pty_ioctl(uint64_t token, unsigned request, struct uos_tty_size *);
bool local_socket_retain(uint64_t token);
void local_socket_close(uint64_t token);
int64_t local_socket_bind(uint64_t token, const char *name);
int64_t local_socket_listen(uint64_t token, unsigned backlog);
int64_t local_socket_connect(uint64_t token, const char *name);
int64_t local_socket_accept(uint64_t token);
int64_t local_socket_send(uint64_t token, const struct local_packet *);
/* Caller owns a scheduler round with endpoint lifetimes frozen. A true
 * return sets result, including EAGAIN for an empty or full queue. A false
 * return leaves result untouched and asks the caller to use the broker. */
bool local_socket_slice_io(uint64_t token, void *data, size_t bytes, bool reading, int64_t *result);
typedef int64_t (*local_pipe_fill)(void *, void *, size_t);
int64_t local_pipe_write_from(uint64_t token, size_t bytes, local_pipe_fill, void *);
/* One queued message or stream segment, zero on EOF, negative on error. */
int64_t local_socket_peek(uint64_t token, struct local_packet *);
void local_socket_consume(uint64_t token, unsigned bytes);
unsigned local_socket_ready(uint64_t token);
unsigned local_socket_pending_files(uint64_t owner);
#endif
