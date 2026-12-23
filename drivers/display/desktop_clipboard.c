
#include "desktop_clipboard.h"
#include "kfile.h"
#include "local_socket.h"
#include "process.h"
#include "fb_desktop.h"
#include <string.h>

static uint64_t listener, snapshot;
static unsigned length, mime;

bool desktop_clip_start(void)
{
    int64_t fd = local_socket_open(CLIP_OWNER, UOS_SOCK_DGRAM);
    if (fd < 0) { return false; }
    listener = (uint64_t)fd;
    if (local_socket_bind(listener, CLIP_NAME)) {
        desktop_clip_stop();
        return false;
    }
    return true;
}

void desktop_clip_clear(void)
{
    if (snapshot) {
        (void)kfile_close(CLIP_OWNER, snapshot);
        snapshot = 0;
    }
    length = mime = 0;
    struct local_packet packet;
    while (listener && local_socket_peek(listener, &packet) > 0) { local_socket_consume(listener, packet.bytes); }
}

void desktop_clip_stop(void)
{
    desktop_clip_clear();
    if (listener) {
        local_socket_close(listener);
        listener = 0;
    }
}

bool desktop_clip_set_typed(unsigned type, const void *text, size_t bytes)
{
    if (!listener || fb_desktop_locked() || !clip_valid(type, text, bytes)) { return false; }
    uint64_t next = 0;
    if (bytes && kfile_snapshot(CLIP_OWNER, text, (uint32_t)bytes, &next) != FS_OK) { return false; }
    if (snapshot) { (void)kfile_close(CLIP_OWNER, snapshot); }
    snapshot = next;
    length = (unsigned)bytes;
    mime = bytes ? type : 0;
    return true;
}

bool desktop_clip_set(const void *text, size_t bytes) { return desktop_clip_set_typed(CLIP_TEXT_UTF8, text, bytes); }

unsigned desktop_clip_get(void *text, unsigned cap)
{
    size_t actual = 0;
    if (!fb_desktop_locked() && snapshot) { (void)kfile_pread(CLIP_OWNER, snapshot, text, cap, 0, &actual); }
    return (unsigned)actual;
}

void desktop_clip_poll(void)
{
    if (!listener) { return; }
    for (unsigned i = 0; i < 4; ++i) {
        struct local_packet packet;
        if (local_socket_peek(listener, &packet) <= 0) { break; }
        if (packet.bytes && packet.name[0] && !packet.control) {
            struct clip_reply reply = {length, UOS_ERROR, mime};
            unsigned op = packet.data[0];
            size_t bytes =
                op == CLIP_SET_TYPED || op == CLIP_GET_TYPED ? sizeof(reply) : offsetof(struct clip_reply, mime);
            struct local_packet out = {
                .name = packet.name, .data = (const unsigned char *)&reply, .bytes = bytes, .reply_to = packet.sender};
            if (fb_desktop_locked()) {
                reply = (struct clip_reply){.status = UOS_EACCES};
            } else if ((packet.data[0] == CLIP_GET || packet.data[0] == CLIP_GET_TYPED) && packet.bytes == 1) {
                reply.status = 0;
                if (snapshot && process_send_file(listener, &out, CLIP_OWNER, snapshot) == (int64_t)bytes) {
                    local_socket_consume(listener, packet.bytes);
                    continue;
                }
                reply.status = snapshot ? UOS_ENOSPC : 0;
            } else if (packet.data[0] == CLIP_SET || (packet.data[0] == CLIP_CLEAR && packet.bytes == 1)) {
                reply.status = desktop_clip_set(packet.data + 1, packet.bytes - 1) ? 0 : UOS_ERROR;
                reply.bytes = length;
                reply.mime = mime;
            } else if (packet.data[0] == CLIP_SET_TYPED && packet.bytes >= 2) {
                reply.status =
                    desktop_clip_set_typed(packet.data[1], packet.data + 2, packet.bytes - 2) ? 0 : UOS_ERROR;
                reply.bytes = length;
                reply.mime = mime;
            }
            (void)local_socket_send(listener, &out);
        }
        local_socket_consume(listener, packet.bytes);
    }
}
