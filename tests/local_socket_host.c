#include "host_assert.h"
#include "desktop_clipboard.h"
#include "local_socket.h"
#include "heap.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned allocated, discarded;
static bool deny;

void *kcalloc(size_t count, size_t bytes)
{
    if (deny) { return NULL; }
    void *p = calloc(count, bytes);
    if (p) { ++allocated; }
    return p;
}
bool kfree(void *pointer)
{
    if (pointer) {
        --allocated;
        free(pointer);
    }
    return true;
}
static void dispose(struct local_control *control)
{
    assert(control);
    ++discarded;
}

int main(void)
{
    int64_t listener = local_socket_open(1, UOS_SOCK_STREAM), client = local_socket_open(2, UOS_SOCK_STREAM);
    assert(listener > 0 && client > 0 && !local_socket_bind(listener, "/tmp/host"));
    assert(!local_socket_listen(listener, 1) && local_socket_accept(listener) == UOS_EAGAIN);
    deny = true;
    assert(local_socket_connect(client, "/tmp/host") == UOS_ENOMEM);
    deny = false;
    assert(!local_socket_ready(listener) && !local_socket_connect(client, "/tmp/host"));
    assert(local_socket_ready(listener) == UOS_EVENT_READ);
    int64_t server = local_socket_accept(listener);
    assert(server > 0 && local_socket_accept(listener) == UOS_EAGAIN);
    char received[3];
    int64_t result;
    assert(local_socket_slice_io(server, received, sizeof(received), true, &result) && result == UOS_EAGAIN);
    assert(local_socket_slice_io(client, "xyz", 3, false, &result) && result == 3);
    assert(local_socket_slice_io(server, received, 1, true, &result) && result == 1);
    assert(local_socket_slice_io(server, received + 1, 2, true, &result) && result == 2);
    assert(!memcmp(received, "xyz", 3));
    struct local_control file = {.dispose = dispose, .files = 1};
    const struct local_packet send = {.data = (const unsigned char *)"abc", .bytes = 3, .control = &file};
    for (unsigned i = 0; i < 4; ++i) { assert(local_socket_send(client, &send) == 3); }
    result = 0;
    assert(!local_socket_slice_io(server, received, sizeof(received), true, &result) && result == 0);
    assert(local_socket_slice_io(client, "x", 1, false, &result) && result == UOS_EAGAIN);
    assert(local_socket_send(client, &send) == UOS_EAGAIN && !local_socket_ready(client));
    struct local_packet view;
    assert(local_socket_peek(server, &view) == 1 && view.control == &file && view.bytes == 3);
    assert(local_socket_pending_files(1) == 4 && !local_socket_pending_files(2));
    local_socket_consume(server, 1);
    assert(
        discarded == 1 && local_socket_peek(server, &view) == 1 && view.bytes == 2 && !view.control &&
        !memcmp(view.data, "bc", 2));
    local_socket_close(client);
    assert(local_socket_ready(server) & UOS_EVENT_HANGUP);
    local_socket_close(server);
    local_socket_close(listener);
    assert(!allocated && discarded == 4);
    puts("PASS: local backlog rollback, backpressure, stream offsets and ancillary cleanup.");
    client = local_socket_open(1, UOS_SOCK_DGRAM);
    server = local_socket_open(2, UOS_SOCK_DGRAM);
    assert(!local_socket_bind(client, "client") && !local_socket_bind(server, "server"));
    struct local_control to_client = {.dispose = dispose, .targets = 1, .sockets = {(uint64_t)client}};
    struct local_control to_server = {.dispose = dispose, .targets = 1, .sockets = {(uint64_t)server}};
    assert(!local_socket_send(client, &(struct local_packet){.name = "server", .control = &to_client}));
    assert(!local_socket_send(server, &(struct local_packet){.name = "client", .control = &to_server}));
    local_socket_close(client);
    assert(allocated == 2 && local_socket_peek(client, &view) == 1 && view.control == &to_server);
    local_socket_close(server);
    assert(!allocated && discarded == 6);
    puts("PASS: local ancillary reachability and collection of cycles.");
    client = local_socket_open(1, UOS_SOCK_DGRAM);
    server = local_socket_open(CLIP_OWNER, UOS_SOCK_DGRAM);
    assert(client > 0 && server > 0 && local_socket_bind(client, CLIP_NAME) == UOS_EACCES);
    assert(!local_socket_bind(server, CLIP_NAME) && !local_socket_bind(client, "clip-test"));
    struct local_packet request = {.name = CLIP_NAME, .data = (const unsigned char *)"r", .bytes = 1};
    assert(local_socket_send(client, &request) == UOS_EACCES);
    request.desktop_clipboard = true;
    assert(
        local_socket_send(client, &request) == 1 && local_socket_peek(server, &view) == 1 &&
        view.sender == (uint64_t)client);
    struct local_packet reply = {
        .name = "clip-test", .data = (const unsigned char *)"a", .bytes = 1, .reply_to = view.sender};
    assert(local_socket_send(server, &reply) == 1);
    local_socket_close(client);
    client = local_socket_open(1, UOS_SOCK_DGRAM);
    assert(client > 0 && !local_socket_bind(client, "clip-test") && local_socket_send(server, &reply) == UOS_EPIPE);
    local_socket_close(client);
    local_socket_close(server);
    assert(!allocated);
    puts("PASS: desktop socket access and stale reply rejection.");
    uint64_t terminal[2];
    assert(!local_socket_pty(1, terminal));
    struct uos_tty_size size = {100, 40};
    assert(local_socket_pty_ioctl(terminal[1], UOS_IOCTL_PTY_RESIZE, &size) == UOS_EACCES);
    assert(!local_socket_pty_ioctl(terminal[0], UOS_IOCTL_PTY_RESIZE, &size));
    size = (struct uos_tty_size){0};
    assert(!local_socket_pty_ioctl(terminal[1], UOS_IOCTL_TTY_SIZE, &size) && size.columns == 100 && size.rows == 40);
    assert(local_socket_pty_events(terminal[0]) == (1u << UOS_SIGWINCH));
    assert(!local_socket_pty_events(terminal[0]));
    assert(local_socket_pty_mode(terminal[1], 0, false) == UOS_TTY_DEFAULT);
    assert(!local_socket_pty_mode(terminal[1], 0, true));
    const struct local_packet key = {.data = (const unsigned char *)"x", .bytes = 1};
    assert(local_socket_send(terminal[0], &key) == 1);
    assert(!local_socket_pty_ioctl(terminal[0], UOS_IOCTL_PTY_EOF, NULL));
    assert(local_socket_send(terminal[0], &key) == UOS_EPIPE);
    assert(local_socket_peek(terminal[1], &view) == 1 && view.bytes == 1 && *view.data == 'x');
    local_socket_consume(terminal[1], 1);
    assert(local_socket_peek(terminal[1], &view) == 0 && local_socket_send(terminal[1], &key) == 1);
    assert(local_socket_peek(terminal[0], &view) == 1 && view.bytes == 1);
    local_socket_close(terminal[1]);
    local_socket_close(terminal[0]);
    assert(!allocated);
    puts("PASS: pseudo-terminal geometry, master write EOF, slave output and cleanup.");
    return 0;
}
