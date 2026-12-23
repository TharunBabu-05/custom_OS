
#include "desktop_clipboard.h"
#include "native_dev.h"

int app_main(void)
{
    char action[12];
    unsigned argc = uos_argc();
    if (argc < 2 || argc > 3 || uos_arg(1, action, sizeof(action)) <= 0) { goto usage; }
    unsigned char payload[CLIP_CAPACITY + 1];
    unsigned bytes = 1;
    if (argc == 2 && !strcmp(action, "get")) {
        payload[0] = CLIP_GET;
    } else if (argc == 2 && !strcmp(action, "type")) {
        payload[0] = CLIP_GET_TYPED;
    } else if (argc == 2 && !strcmp(action, "clear")) {
        payload[0] = CLIP_CLEAR;
    } else if (argc == 3 && !strcmp(action, "set")) {
        int64_t n = uos_arg(2, (char *)payload + 1, CLIP_CAPACITY);
        if (n < 0) { goto usage; }
        payload[0] = CLIP_SET;
        bytes += (unsigned)n;
    } else if (argc == 3 && !strcmp(action, "set-path")) {
        int64_t n = uos_arg(2, (char *)payload + 2, sizeof(payload) - 2);
        if (n < 0) { goto usage; }
        payload[0] = CLIP_SET_TYPED;
        payload[1] = CLIP_FILE_PATH;
        bytes = 2 + (unsigned)n;
    } else {
        goto usage;
    }
    int64_t socket = uos_socket(UOS_AF_UNIX, UOS_SOCK_DGRAM, 0);
    if (socket < 0) { return 1; }
    unsigned fd = (unsigned)socket;
    char name[40];
    snprintf(name, sizeof(name), "clip.%llu", (unsigned long long)uos_getpid());
    struct uos_local_message msg = {.data = (uintptr_t)payload, .bytes = bytes, .fd = -1, .name = CLIP_NAME};
    struct clip_reply reply;
    size_t reply_bytes = payload[0] == CLIP_GET_TYPED || payload[0] == CLIP_SET_TYPED
        ? sizeof(reply)
        : offsetof(struct clip_reply, mime);
    bool ok = !uos_bind(fd, name) && uos_sendmsg(fd, &msg) == bytes;
    int received = -1;
    if (ok) {
        struct uos_poll_fd poll = {.fd = fd, .events = UOS_EVENT_READ};
        msg = (struct uos_local_message){.data = (uintptr_t)&reply, .bytes = sizeof(reply), .fd = -1};
        ok = uos_poll(&poll, 1, 1000) > 0 && uos_recvmsg(fd, &msg) == (int64_t)reply_bytes;
        if (ok) {
            received = msg.fd;
            ok = !strcmp(msg.name, CLIP_NAME) && !reply.status && reply.bytes <= CLIP_CAPACITY;
        }
    }
    if (ok && payload[0] == CLIP_GET_TYPED) {
        uos_puts(
            reply.mime == CLIP_FILE_PATH       ? "file-path\n"
                : reply.mime == CLIP_TEXT_UTF8 ? "text/plain UTF-8\n"
                                               : "empty\n");
    }
    if (ok && payload[0] == CLIP_GET && reply.bytes) {
        int64_t map =
            received >= 0 ? uos_mmap_fd(NULL, reply.bytes, UOS_READ, UOS_MAP_SHARED, (unsigned)received, 0) : UOS_ERROR;
        if (map < 0) {
            ok = false;
        } else {
            void *text = (void *)(uintptr_t)map;
            ok = uos_write(text, reply.bytes) == reply.bytes;
            if (uos_munmap(text, reply.bytes)) { ok = false; }
        }
    }
    if (received >= 0) { (void)uos_nfd_close((unsigned)received); }
    (void)uos_nfd_close(fd);
    if (!ok) { uos_puts("clipd: desktop clipboard unavailable or request rejected\n"); }
    return ok ? 0 : 1;
usage:
    uos_puts("Usage: clipd get | type | clear | set TEXT | set-path PATH\n");
    return 2;
}
