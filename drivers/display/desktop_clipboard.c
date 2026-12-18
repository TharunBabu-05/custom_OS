
#include "desktop_clipboard.h"
#include "kfile.h"
#include "local_socket.h"
#include "process.h"
#include "fb_desktop.h"
#include <string.h>

static uint64_t listener,snapshot;
static unsigned length;

bool desktop_clip_start(void)
{
    int64_t fd=local_socket_open(CLIP_OWNER,UOS_SOCK_DGRAM);
    if (fd<0) { return false; }
    listener=(uint64_t)fd;
    if (local_socket_bind(listener,CLIP_NAME)) { desktop_clip_stop();return false; }
    return true;
}

void desktop_clip_stop(void)
{
    if (listener) { local_socket_close(listener);listener=0; }
    if (snapshot) { (void)kfile_close(CLIP_OWNER,snapshot);snapshot=0; }
    length=0;
}

bool desktop_clip_set(const void *text,size_t bytes)
{
    if (!listener || fb_desktop_locked() || bytes>CLIP_CAPACITY) { return false; }
    uint64_t next=0;
    if (bytes) {
        const unsigned char *p=text;
        for (size_t i=0;i<bytes;++i) {
            if ((p[i]<32 && p[i]!='\n' && p[i]!='\t') || p[i]==127) { return false; }
        }
        if (kfile_snapshot(CLIP_OWNER,text,(uint32_t)bytes,&next)!=FS_OK) { return false; }
    }
    if (snapshot) { (void)kfile_close(CLIP_OWNER,snapshot); }
    snapshot=next;
    length=(unsigned)bytes;
    return true;
}

unsigned desktop_clip_get(void *text,unsigned cap)
{
    size_t actual=0;
    if (!fb_desktop_locked() && snapshot) { (void)kfile_pread(CLIP_OWNER,snapshot,text,cap,0,&actual); }
    return (unsigned)actual;
}

void desktop_clip_poll(void)
{
    if (!listener) { return; }
    for (unsigned i=0;i<4;++i) {
        struct local_packet packet;
        if (local_socket_peek(listener,&packet)<=0) { break; }
        if (packet.bytes && packet.name[0] && !packet.control) {
            struct clip_reply reply={length,UOS_ERROR};
            struct local_packet out={.name=packet.name,.data=(const unsigned char *)&reply,
                .bytes=sizeof(reply),.reply_to=packet.sender};
            if (fb_desktop_locked()) { reply=(struct clip_reply){0,UOS_EACCES}; }
            else if (packet.data[0]==CLIP_GET && packet.bytes==1) {
                reply.status=0;
                if (snapshot && process_send_file(listener,&out,CLIP_OWNER,snapshot)==sizeof(reply)) {
                    local_socket_consume(listener,packet.bytes);
                    continue;
                }
                reply.status=snapshot ? UOS_ENOSPC : 0;
            } else if (packet.data[0]==CLIP_SET || (packet.data[0]==CLIP_CLEAR && packet.bytes==1)) {
                reply.status=desktop_clip_set(packet.data+1,packet.bytes-1) ? 0 : UOS_ERROR;
                reply.bytes=length;
            }
            (void)local_socket_send(listener,&out);
        }
        local_socket_consume(listener,packet.bytes);
    }
}
