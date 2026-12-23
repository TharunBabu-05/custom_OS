#include "user.h"
#include <string.h>

static const char stream_name[] = "/tmp/thread-stream";
static const char datagram_name[] = "/tmp/thread-datagram";
static const char sender_name[] = "/tmp/thread-sender";

static int fail(unsigned line)
{
    char digits[12];
    unsigned at = sizeof(digits) - 1;
    digits[at] = 0;
    do {
        digits[--at] = (char)('0' + line % 10);
        line /= 10;
    } while (line);
    uos_puts("FAIL: LOCALCHK line ");
    uos_puts(digits + at);
    uos_puts("\n");
    return 1;
}
#define CHECK(test) \
    do { \
        if (!(test)) { return fail(__LINE__); } \
    } while (0)

static bool readable(unsigned fd)
{
    struct uos_event event = {.object = fd, .source = UOS_EVENT_FD, .events = UOS_EVENT_READ};
    return uos_event_wait(&event, 1, 5000) == 1 && (event.revents & UOS_EVENT_READ);
}

static int accept_queue(unsigned listener)
{
    unsigned client[3], server[3];
    for (unsigned i = 0; i < 3; ++i) {
        int64_t fd = uos_socket(UOS_AF_UNIX, UOS_SOCK_STREAM, 0);
        CHECK(fd >= 0);
        client[i] = (unsigned)fd;
        CHECK(uos_connect(client[i], stream_name) == (i < 2 ? 0 : UOS_EAGAIN));
    }
    CHECK(readable(listener));
    for (unsigned i = 0; i < 3; ++i) {
        int64_t fd = uos_accept(listener);
        CHECK(fd >= 0);
        server[i] = (unsigned)fd;
        if (!i) { CHECK(!uos_connect(client[2], stream_name)); }
    }
    CHECK(uos_accept(listener) == UOS_EAGAIN);
    for (unsigned i = 0; i < 3; ++i) {
        char out[] = "abc", in[2];
        out[0] = (char)('a' + i);
        CHECK(uos_nfd_write(client[i], out, sizeof(out) - 1) == 3);
        CHECK(uos_nfd_read(server[i], in, 1) == 1 && in[0] == out[0]);
        CHECK(uos_nfd_read(server[i], in, sizeof(in)) == 2 && in[0] == 'b' && in[1] == 'c');
        CHECK(!uos_nfd_close(client[i]) && readable(server[i]) && uos_nfd_read(server[i], in, 1) == 0);
        CHECK(uos_nfd_write(server[i], out, 1) == UOS_EPIPE && !uos_nfd_close(server[i]));
    }
    return 0;
}

static int send_file(void)
{
    int64_t socket = uos_socket(UOS_AF_UNIX, UOS_SOCK_STREAM, UOS_CLOEXEC);
    CHECK(socket >= 0 && !uos_connect((unsigned)socket, stream_name));
    int64_t file = uos_nfd_open("/boot/HELLO.ELF", UOS_READ);
    CHECK(file >= 0);
    struct uos_local_message msg = {.data = (uintptr_t)"X", .bytes = 1, .fd = (int32_t)file, .rights = UOS_WRITE};
    CHECK(uos_sendmsg((unsigned)socket, &msg) == UOS_EACCES);
    msg.rights = UOS_READ;
    CHECK(uos_sendmsg((unsigned)socket, &msg) == 1 && uos_sendmsg((unsigned)socket, &msg) == 1);
    CHECK(!uos_nfd_close((unsigned)file) && !uos_nfd_close((unsigned)socket));
    return 0;
}

static int receive_file(unsigned listener)
{
    int64_t peer = uos_fork();
    CHECK(peer >= 0);
    if (!peer) {
        (void)uos_call2(UOS_SYS_EXIT, (unsigned)send_file(), 0);
        for (;;) {}
    }
    CHECK(readable(listener));
    int64_t socket = uos_accept(listener);
    CHECK(socket >= 0 && readable((unsigned)socket));
    char byte;
    struct uos_local_message msg = {.data = (uintptr_t)&byte, .bytes = 1, .fd = -1};
    CHECK(uos_recvmsg((unsigned)socket, &msg) == 1 && byte == 'X' && msg.fd >= 0 && msg.rights == UOS_READ);
    CHECK(uos_nfd_read((unsigned)msg.fd, &byte, 1) == 1 && byte == 0x7f);
    CHECK(uos_nfd_write((unsigned)msg.fd, "!", 1) < 0 && !uos_nfd_close((unsigned)msg.fd));
    CHECK(uos_nfd_read((unsigned)socket, &byte, 1) == 1 && byte == 'X');
    CHECK(!uos_wait((uint64_t)peer) && uos_nfd_read((unsigned)socket, &byte, 1) == 0);
    CHECK(!uos_nfd_close((unsigned)socket));
    return 0;
}

static int datagrams(void)
{
    int64_t receiver = uos_socket(UOS_AF_UNIX, UOS_SOCK_DGRAM, 0);
    int64_t sender = uos_socket(UOS_AF_UNIX, UOS_SOCK_DGRAM, 0);
    CHECK(receiver >= 0 && sender >= 0 && !uos_bind((unsigned)receiver, datagram_name));
    CHECK(uos_bind((unsigned)sender, datagram_name) == UOS_EEXIST && !uos_bind((unsigned)sender, sender_name));
    struct uos_local_message message = {.data = (uintptr_t)"abcd", .bytes = 4, .fd = -1};
    memcpy(message.name, datagram_name, sizeof(datagram_name));
    CHECK(uos_sendmsg((unsigned)sender, &message) == 4);
    CHECK(!uos_connect((unsigned)sender, datagram_name) && uos_nfd_write((unsigned)sender, "e", 1) == 1);
    char bytes[3];
    message = (struct uos_local_message){.data = (uintptr_t)bytes, .bytes = sizeof(bytes), .fd = -1};
    CHECK(readable((unsigned)receiver) && uos_recvmsg((unsigned)receiver, &message) == 3);
    CHECK(
        message.flags == UOS_MSG_TRUNC && message.fd == -1 && !memcmp(bytes, "abc", 3) &&
        !strcmp(message.name, sender_name));
    CHECK(uos_nfd_read((unsigned)receiver, bytes, sizeof(bytes)) == 1 && bytes[0] == 'e');
    CHECK(uos_nfd_read((unsigned)receiver, bytes, sizeof(bytes)) == UOS_EAGAIN);
    CHECK(!uos_nfd_close((unsigned)receiver) && uos_nfd_write((unsigned)sender, "z", 1) == UOS_EPIPE);
    CHECK(!uos_nfd_close((unsigned)sender));
    return 0;
}

static int send_vector(void)
{
    int64_t route = uos_socket(UOS_AF_UNIX, UOS_SOCK_DGRAM, 0);
    int64_t local = uos_socket(UOS_AF_UNIX, UOS_SOCK_DGRAM, 0);
    int64_t file = uos_nfd_open("/boot/HELLO.ELF", UOS_READ), timer = uos_nfd_timer_open();
    CHECK(route >= 0 && local >= 0 && file >= 0 && timer >= 0);
    CHECK(!uos_bind((unsigned)local, sender_name) && !uos_connect((unsigned)route, datagram_name));
    CHECK(!uos_connect((unsigned)local, datagram_name) && !uos_nfd_timer_arm_us((unsigned)timer, 10000, 0));
    struct uos_local_msgvec msg = {
        .message = {.data = (uintptr_t)"v", .bytes = 1, .fd = -1},
        .count = 4,
        .entries = {{(int32_t)file, UOS_READ}, {(int32_t)timer, 0}, {(int32_t)local, 0}, {UOS_NUMBERED_FD_MAX, 0}}};
    CHECK(uos_sendmsgv((unsigned)route, &msg) == UOS_EBADF);
    msg.count = 3;
    CHECK(uos_sendmsgv((unsigned)route, &msg) == 1);
    return 0;
}

static int descriptor_vector(void)
{
    int64_t route = uos_socket(UOS_AF_UNIX, UOS_SOCK_DGRAM, 0);
    CHECK(route >= 0 && !uos_bind((unsigned)route, datagram_name));
    int64_t peer = uos_fork();
    CHECK(peer >= 0);
    if (!peer) {
        (void)uos_call2(UOS_SYS_EXIT, (unsigned)send_vector(), 0);
        for (;;) {}
    }
    CHECK(!uos_wait((uint64_t)peer) && readable((unsigned)route));
    char byte;
    struct uos_local_msgvec vec = {.message = {.data = (uintptr_t)&byte, .bytes = 1, .fd = -1}, .count = 2};
    CHECK(uos_recvmsgv((unsigned)route, &vec) == UOS_ENOSPC);
    vec.count = 3;
    CHECK(uos_recvmsgv((unsigned)route, &vec) == 1 && vec.count == 3 && byte == 'v');
    unsigned file = (unsigned)vec.entries[0].fd, timer = (unsigned)vec.entries[1].fd,
             local = (unsigned)vec.entries[2].fd;
    CHECK(vec.entries[0].rights == UOS_READ && uos_nfd_read(file, &byte, 1) == 1 && byte == 0x7f);
    uint64_t expires;
    CHECK(readable(timer) && uos_nfd_read(timer, &expires, sizeof(expires)) == sizeof(expires) && expires == 1);
    CHECK(uos_nfd_write(local, "x", 1) == 1 && uos_nfd_read((unsigned)route, &byte, 1) == 1 && byte == 'x');
    CHECK(!uos_nfd_close(file) && !uos_nfd_close(timer) && !uos_nfd_close(local) && !uos_nfd_close((unsigned)route));
    uos_puts("PASS: ancillary vectors preserve files, timers and local sockets after sender exit.\n");
    return 0;
}

static int poll_check(void)
{
    int64_t receiver = uos_socket(UOS_AF_UNIX, UOS_SOCK_DGRAM, 0);
    int64_t sender = uos_socket(UOS_AF_UNIX, UOS_SOCK_DGRAM, 0);
    int64_t file = uos_nfd_open("/boot/HELLO.ELF", UOS_READ), timer = uos_nfd_timer_open();
    CHECK(receiver >= 0 && sender >= 0 && file >= 0 && timer >= 0);
    CHECK(!uos_bind((unsigned)receiver, datagram_name) && !uos_connect((unsigned)sender, datagram_name));
    int64_t address = uos_alloc_pages(2);
    CHECK(address > 0);
    struct uos_poll_fd *items = (void *)(uintptr_t)address;
    unsigned count = 180;
    for (unsigned i = 0; i < count; ++i) { items[i] = (struct uos_poll_fd){.fd = -1, .revents = UOS_EVENT_ERROR}; }
    items[0] = (struct uos_poll_fd){.fd = (int32_t)receiver, .events = UOS_EVENT_READ, .flags = UOS_POLL_EDGE};
    items[1] = (struct uos_poll_fd){.fd = (int32_t)timer, .events = UOS_EVENT_READ};
    items[count - 2] = (struct uos_poll_fd){.fd = (int32_t)file, .events = UOS_EVENT_READ};
    items[count - 1] = (struct uos_poll_fd){.fd = UOS_NUMBERED_FD_MAX, .events = UOS_EVENT_READ};
    CHECK(uos_poll(items, count, 0) == 2 && items[0].cursor && !items[0].revents && !items[1].revents);
    CHECK(
        !items[count - 3].revents && items[count - 2].revents == UOS_EVENT_READ &&
        items[count - 1].revents == UOS_EVENT_ERROR);

    CHECK(uos_nfd_write((unsigned)sender, "a", 1) == 1 && uos_poll(items, count, 0) == 3);
    CHECK(items[0].revents == UOS_EVENT_READ && uos_poll(items, count, 0) == 2 && !items[0].revents);
    struct uos_poll_fd level = {.fd = (int32_t)receiver, .events = UOS_EVENT_READ};
    CHECK(uos_poll(&level, 1, 0) == 1 && uos_poll(&level, 1, 0) == 1 && level.revents == UOS_EVENT_READ);
    char byte;
    CHECK(uos_nfd_read((unsigned)receiver, &byte, 1) == 1 && byte == 'a');
    CHECK(
        uos_nfd_write((unsigned)sender, "b", 1) == 1 && uos_poll(items, count, 0) == 3 &&
        items[0].revents == UOS_EVENT_READ);
    CHECK(uos_nfd_read((unsigned)receiver, &byte, 1) == 1 && byte == 'b');
    CHECK(!uos_nfd_close((unsigned)receiver) && uos_poll(items, 1, 0) == 1 && items[0].revents == UOS_EVENT_ERROR);
    CHECK(uos_nfd_timer_arm_us((unsigned)timer, 20000, 0) == 0 && uos_poll(items + 1, 1, 1000) == 1);
    uint64_t expirations;
    CHECK(
        items[1].revents == UOS_EVENT_READ &&
        uos_nfd_read((unsigned)timer, &expirations, sizeof(expirations)) == sizeof(expirations));
    CHECK(expirations == 1 && uos_poll(items + 1, 1, 20) == 0 && !items[1].revents);
    CHECK(
        uos_poll(NULL, 0, 10) == 0 && uos_poll(NULL, 1, 0) == UOS_EFAULT && uos_poll(items, SIZE_MAX, 0) == UOS_ERROR);
    CHECK(
        !uos_free_pages(items) && !uos_nfd_close((unsigned)file) && !uos_nfd_close((unsigned)timer) &&
        !uos_nfd_close((unsigned)sender));
    uos_puts("PASS: mixed poll array, repeated edges, level readiness, deadlines and closed descriptors.\n");
    return 0;
}

static int poll_hold(void)
{
    int64_t timer = uos_nfd_timer_open();
    CHECK(timer >= 0);
    struct uos_poll_fd item = {.fd = (int32_t)timer, .events = UOS_EVENT_READ, .flags = UOS_POLL_EDGE};
    (void)uos_poll(&item, 1, 5000);
    return fail(__LINE__);
}

int app_main(void)
{
    if (uos_argc() > 1) {
        char mode[16];
        CHECK(uos_arg(1, mode, sizeof(mode)) > 0);
        if (!strcmp(mode, "poll")) { return poll_check(); }
        CHECK(!strcmp(mode, "poll-hold"));
        return poll_hold();
    }
    int64_t listener = uos_socket(UOS_AF_UNIX, UOS_SOCK_STREAM, 0);
    CHECK(listener >= 0 && !uos_bind((unsigned)listener, stream_name) && !uos_listen((unsigned)listener, 2));
    CHECK(!accept_queue((unsigned)listener) && !receive_file((unsigned)listener));
    CHECK(!uos_nfd_close((unsigned)listener) && !datagrams());
    uos_puts("PASS: local stream backlog, stream EOF, datagrams and numbered file passing.\n");
    return descriptor_vector();
}
