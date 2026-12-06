#include "gui_client.h"
#include "libc.h"
#include "../../drivers/display/font8x8.h"

static bool send(const struct gui_client *client,const struct gui_message *message,int file)
{
    struct uos_local_message packet={
        .data=(uintptr_t)message,.bytes=sizeof(*message),.fd=file,
        .rights=file<0 ? 0 : UOS_READ,.name=GUI_SERVER
    };
    return uos_sendmsg((unsigned)client->socket,&packet)==sizeof(*message);
}
static bool receive(const struct gui_client *client,struct gui_message *message,unsigned ms)
{
    struct uos_poll_fd ready={.fd=client->socket,.events=UOS_EVENT_READ};
    if (uos_poll(&ready,1,ms)<=0) { return false; }
    struct uos_local_message packet={.data=(uintptr_t)message,.bytes=sizeof(*message),.fd=-1};
    int64_t bytes=uos_recvmsg((unsigned)client->socket,&packet);
    if (packet.fd>=0) { (void)uos_nfd_close((unsigned)packet.fd); }
    return bytes==sizeof(*message) && !packet.flags && packet.fd<0 &&
        !strcmp(packet.name,GUI_SERVER) && message->version==GUI_VERSION;
}
static void queue_input(struct gui_client *client,struct canvas_input event)
{
    unsigned capacity=sizeof(client->events)/sizeof(*client->events);
    if (client->event_count==capacity) {
        client->event_head=(client->event_head+1)%capacity;--client->event_count;
    }
    client->events[(client->event_head+client->event_count++)%capacity]=event;
}
static bool accepted(struct gui_client *client,unsigned operation,char *text)
{
    int64_t end=uos_time_ms()+1500;
    do {
        struct gui_message reply;
        if (!receive(client,&reply,100)) { continue; }
        if (reply.op==GUI_INPUT) { queue_input(client,reply.event);continue; }
        if (reply.op==GUI_REPLY && (unsigned)reply.x==operation) {
            if (text && !reply.status) { memcpy(text,reply.text,sizeof(reply.text)); }
            return reply.status==0;
        }
    } while (uos_time_ms()<end);
    return false;
}
bool gui_open(struct gui_client *client,const char *title)
{
    *client=(struct gui_client){.socket=-1,.file=-1};
    unsigned long long pid=(unsigned long long)uos_getpid();
    char endpoint[40];
    snprintf(endpoint,sizeof(endpoint),"ourgui.%llu",pid);
    char path[48];
    snprintf(path,sizeof(path),"/tmp/gui.%llu",pid);
    int64_t socket=uos_socket(UOS_AF_UNIX,UOS_SOCK_DGRAM,0);
    if (socket<0) { return false; }
    client->socket=(int)socket;
    if (uos_bind((unsigned)socket,endpoint)) { goto fail; }
    int64_t file=uos_nfd_open(path,UOS_READ|UOS_WRITE|UOS_CREATE|UOS_EXCL|UOS_CLOEXEC);
    if (file<0) { goto fail; }
    strcpy(client->path,path);
    client->file=(int)file;
    const unsigned char blank[512]={0};
    for (unsigned offset=0;offset<GUI_BYTES;offset+=sizeof(blank)) {
        if (uos_nfd_write((unsigned)file,blank,sizeof(blank))!=sizeof(blank)) { goto fail; }
    }
    int64_t pixels=uos_mmap_fd(NULL,GUI_BYTES,UOS_READ|UOS_WRITE,UOS_MAP_SHARED,(unsigned)file,0);
    if (pixels<=0) { goto fail; }
    client->pixels=(void *)(uintptr_t)pixels;
    struct gui_message request={.version=GUI_VERSION,.op=GUI_OPEN};
    snprintf(request.text,sizeof(request.text),"%s",title);
    if (send(client,&request,(int)file) && accepted(client,GUI_OPEN,NULL)) { return true; }
fail:
    gui_close(client);return false;
}
bool gui_present(struct gui_client *client,struct ui_rect damage)
{
    const struct gui_message request={
        .version=GUI_VERSION,.op=GUI_PRESENT,.x=damage.x,.y=damage.y,.w=damage.w,.h=damage.h
    };
    return send(client,&request,-1) && accepted(client,GUI_PRESENT,NULL);
}
bool gui_next(struct gui_client *client,struct canvas_input *event,unsigned ms)
{
    if (client->event_count) {
        *event=client->events[client->event_head];
        client->event_head=(client->event_head+1)%(sizeof(client->events)/sizeof(*client->events));
        --client->event_count;return true;
    }
    struct gui_message message;
    if (!receive(client,&message,ms) || message.op!=GUI_INPUT) {
        int64_t now=uos_time_ms();
        if (now>=client->next_ping) {
            const struct gui_message ping={.version=GUI_VERSION,.op=GUI_PING};
            if (send(client,&ping,-1)) { client->next_ping=now+1000; }
        }
        return false;
    }
    *event=message.event;return true;
}
bool gui_clipboard(struct gui_client *client,char text[GUI_CLIPBOARD_BYTES],bool copy)
{
    struct gui_message request={.version=GUI_VERSION,.op=copy ? GUI_CLIPBOARD_SET : GUI_CLIPBOARD_GET};
    if (copy) { snprintf(request.text,sizeof(request.text),"%s",text); }
    return send(client,&request,-1) && accepted(client,request.op,copy ? NULL : text);
}
void gui_close(struct gui_client *client)
{
    if (client->socket>=0) {
        const struct gui_message request={.version=GUI_VERSION,.op=GUI_CLOSE};
        if (send(client,&request,-1)) { (void)accepted(client,GUI_CLOSE,NULL); }
        (void)uos_nfd_close((unsigned)client->socket);
    }
    if (client->pixels) { (void)uos_munmap(client->pixels,GUI_BYTES); }
    if (client->file>=0) { (void)uos_nfd_close((unsigned)client->file); }
    if (*client->path) { (void)uos_remove(client->path,0); }
    *client=(struct gui_client){.socket=-1,.file=-1};
}
void gui_text(uint16_t *pixels,unsigned x,unsigned y,const char *text,uint16_t ink)
{
    for (;*text && x+8<=GUI_WIDTH && y+8<=GUI_HEIGHT;++text,x+=8) {
        unsigned ch=(unsigned char)*text;
        if (ch<32 || ch>126) { ch='?'; }
        for (unsigned row=0;row<8;++row) {
            for (unsigned col=0;col<8;++col) {
                if (font[ch-32][row]&(1u<<col)) { pixels[(y+row)*GUI_WIDTH+x+col]=ink; }
            }
        }
    }
}

void gui_text_scaled(uint16_t *pixels,unsigned x,unsigned y,const char *text,uint16_t ink,unsigned height)
{
    if ((height!=16 && height!=32) || y>GUI_HEIGHT-height) { return; }
    unsigned scale=height/16;
    for (;*text && x<GUI_WIDTH;++text) {
        unsigned ch=(unsigned char)*text;
        if (ch<32 || ch>126) { ch='?'; }
        const uint8_t *glyph=font[ch-32];
        unsigned mask=0;
        for (unsigned row=0;row<8;++row) { mask|=glyph[row]; }
        if (!mask) { x+=4*scale;continue; }
        unsigned left=0,right=7;
        while (!(mask&(1u<<left))) { ++left; }
        while (!(mask&(1u<<right))) { --right; }
        unsigned width=(right-left+1)*scale;
        for (unsigned row=0;row<height;++row) {
            for (unsigned col=0;col<width && x+col<GUI_WIDTH;++col) {
                if (glyph[row/(2*scale)]&(1u<<(left+col/scale))) { pixels[(y+row)*GUI_WIDTH+x+col]=ink; }
            }
        }
        x+=width+scale;
    }
}
