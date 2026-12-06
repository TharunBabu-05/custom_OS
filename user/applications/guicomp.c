#include "gui_client.h"
#include "libc.h"
#include "../../drivers/display/font8x8.h"

enum { TITLE=10 };
struct window {
    char peer[UOS_LOCAL_NAME_MAX+1],title[24];
    const uint16_t *pixels;
    struct ui_rect rect;
    uint64_t order;
    int64_t activity;
    bool live;
};
static struct {
    struct window windows[GUI_WINDOWS];
    uint32_t pixels[CANVAS_WIDTH*CANVAS_HEIGHT];
    uint64_t sequence;
    int focus,drag,x,y;
    unsigned buttons,opened,closed,peak;
    bool resize;
    char clipboard[GUI_CLIPBOARD_BYTES];
} desktop;
static const struct ui_rect screen={0,0,CANVAS_WIDTH,CANVAS_HEIGHT};

static int clamp(int n,int min,int max) { return n<min ? min : n>max ? max : n; }
static void reply(unsigned socket,const char *peer,struct gui_message *body)
{
    struct uos_local_message msg={.data=(uintptr_t)body,.bytes=sizeof(*body),.fd=-1};
    memcpy(msg.name,peer,strlen(peer)+1);
    (void)uos_sendmsg(socket,&msg);
}
static int find(const char *peer)
{
    for (unsigned i=0;i<GUI_WINDOWS;++i) {
        if (desktop.windows[i].live && !strcmp(peer,desktop.windows[i].peer)) { return (int)i; }
    }
    return -1;
}
static unsigned count_windows(void)
{
    unsigned count=0;
    for (unsigned i=0;i<GUI_WINDOWS;++i) { count+=desktop.windows[i].live; }
    return count;
}
static int top(void)
{
    int position=-1;
    for (unsigned i=0;i<GUI_WINDOWS;++i) {
        if (desktop.windows[i].live && (position<0 || desktop.windows[i].order>desktop.windows[position].order)) {
            position=(int)i;
        }
    }
    return position;
}
static bool render(int canvas,struct ui_rect damage)
{
    struct ui_rect clip=ui_intersect(screen,damage);
    for (int y=clip.y;y<clip.y+clip.h;++y) {
        for (int x=clip.x;x<clip.x+clip.w;++x) {
            const struct window *front=NULL;
            for (unsigned i=0;i<GUI_WINDOWS;++i) {
                const struct window *win=&desktop.windows[i];
                if (win->live && ui_contains(win->rect,x,y) && (!front || win->order>front->order)) { front=win; }
            }
            uint32_t pixel=0xff14202c;
            if (front) {
                int lx=x-front->rect.x,ly=y-front->rect.y;
                if (ly<TITLE) {
                    pixel=desktop.focus>=0 && front==&desktop.windows[desktop.focus] ? 0xff28569a : 0xff243044;
                    if (lx>=3 && ly>=1 && ly<=8 && (size_t)(lx-3)/8<strlen(front->title)) {
                        unsigned ch=(unsigned char)front->title[(lx-3)/8];
                        if (ch>=32 && ch<=126 && (font[ch-32][ly-1]&(1u<<((lx-3)%8)))) { pixel=0xffffffff; }
                    }
                }
                else if (lx==0 || lx==front->rect.w-1 || ly==front->rect.h-1) { pixel=0xff7090a0; }
                else {
                    unsigned u=(unsigned)((lx-1)*GUI_WIDTH/(front->rect.w-2));
                    unsigned v=(unsigned)((ly-TITLE)*GUI_HEIGHT/(front->rect.h-TITLE-1));
                    uint16_t sample=front->pixels[v*GUI_WIDTH+u];
                    pixel=0xff000000u|((uint32_t)(sample&0xf800)<<8)|((uint32_t)(sample&0x7e0)<<5)|((sample&31u)<<3);
                }
            }
            desktop.pixels[(unsigned)y*CANVAS_WIDTH+(unsigned)x]=pixel;
        }
    }
    if (canvas<0) { return true; }
    if (uos_nfd_seek((unsigned)canvas,0,UOS_SEEK_SET)) { return false; }
    const char *pixels=(const char *)desktop.pixels;
    for (unsigned offset=0;offset<CANVAS_BYTES;offset+=512) {
        if (uos_nfd_write((unsigned)canvas,pixels+offset,512)!=512) { return false; }
    }
    return !uos_ioctl((unsigned)canvas,UOS_IOCTL_CANVAS_PRESENT,NULL,0);
}
static void close_window(int slot)
{
    struct window *win=&desktop.windows[slot];
    (void)uos_munmap((void *)win->pixels,GUI_BYTES);
    *win=(struct window){0};
    if (desktop.drag==slot) { desktop.drag=-1; }
    if (desktop.focus==slot) { desktop.focus=top(); }
    ++desktop.closed;
}
static int open_window(const char *peer,const struct gui_message *request,int fd)
{
    if (fd<0 || find(peer)>=0) { return -1; }
    unsigned slot=0;
    while (slot<GUI_WINDOWS && desktop.windows[slot].live) { ++slot; }
    if (slot==GUI_WINDOWS) { return -1; }
    int64_t map=uos_mmap_fd(NULL,GUI_BYTES,UOS_READ,UOS_MAP_SHARED,(unsigned)fd,0);
    if (map<=0) { return -1; }
    struct window *win=&desktop.windows[slot];
    *win=(struct window){.pixels=(const void *)(uintptr_t)map,.rect={10+(int)slot*34,10+(int)slot*24,118,74},
        .order=++desktop.sequence,.activity=uos_time_ms(),.live=true};
    memcpy(win->peer,peer,strlen(peer)+1);
    memcpy(win->title,request->text,sizeof(win->title));win->title[sizeof(win->title)-1]=0;
    desktop.focus=(int)slot;
    ++desktop.opened;
    unsigned live=count_windows();
    if (live>desktop.peak) { desktop.peak=live; }
    return (int)slot;
}
static struct ui_rect damage_rect(const struct window *win,const struct gui_message *request)
{
    int w=win->rect.w-2,h=win->rect.h-TITLE-1;
    int left=request->x*w/GUI_WIDTH,top=request->y*h/GUI_HEIGHT;
    int right=((request->x+request->w)*w+GUI_WIDTH-1)/GUI_WIDTH;
    int bottom=((request->y+request->h)*h+GUI_HEIGHT-1)/GUI_HEIGHT;
    return (struct ui_rect){win->rect.x+left+1,win->rect.y+top+TITLE,right-left,bottom-top};
}
static bool receive(unsigned socket,int canvas)
{
    struct gui_message request;
    struct uos_local_message msg={.data=(uintptr_t)&request,.bytes=sizeof(request),.fd=-1};
    int64_t bytes=uos_recvmsg(socket,&msg);
    if (bytes<0) { return bytes==UOS_EAGAIN; }
    bool good=false,healthy=true;
    if (bytes==sizeof(request) && !msg.flags && *msg.name && request.version==GUI_VERSION) {
        int slot=find(msg.name);
        struct gui_message result={.version=GUI_VERSION,.op=GUI_REPLY,.x=(int32_t)request.op};
        if (request.op==GUI_OPEN) {
            slot=open_window(msg.name,&request,msg.fd);
            if (slot>=0) { healthy=good=render(canvas,screen); }
        } else if (slot>=0 && msg.fd<0) {
            desktop.windows[slot].activity=uos_time_ms();
            if (request.op==GUI_PING) { return true; }
            if (request.op==GUI_CLIPBOARD_GET) {
                memcpy(result.text,desktop.clipboard,sizeof(result.text));good=true;
            } else if (request.op==GUI_CLIPBOARD_SET) {
                request.text[sizeof(request.text)-1]=0;
                memcpy(desktop.clipboard,request.text,sizeof(desktop.clipboard));good=true;
            } else if (request.op==GUI_CLOSE) {
                close_window(slot);healthy=good=render(canvas,screen);
            } else if (request.op==GUI_PRESENT && request.x>=0 && request.x<GUI_WIDTH &&
                       request.y>=0 && request.y<GUI_HEIGHT && request.w>0 && request.w<=GUI_WIDTH-request.x &&
                       request.h>0 && request.h<=GUI_HEIGHT-request.y) {
                healthy=good=render(canvas,damage_rect(&desktop.windows[slot],&request));
            }
        }
        result.status=!good;
        reply(socket,msg.name,&result);
    }
    if (msg.fd>=0) { (void)uos_nfd_close((unsigned)msg.fd); }
    return healthy;
}
static bool input(unsigned socket,int canvas,struct canvas_input event)
{
    bool repaint=false;
    if (event.kind==CANVAS_POINTER) {
        bool pressed=(event.buttons&1)!=0;
        if (pressed && !(desktop.buttons&1)) {
            int slot=-1;
            for (unsigned i=0;i<GUI_WINDOWS;++i) {
                struct window *win=&desktop.windows[i];
                if (win->live && ui_contains(win->rect,event.x,event.y) &&
                    (slot<0 || win->order>desktop.windows[slot].order)) { slot=(int)i; }
            }
            desktop.focus=slot;
            if (slot>=0) {
                struct window *win=&desktop.windows[slot];
                win->order=++desktop.sequence;
                desktop.resize=event.x>=win->rect.x+win->rect.w-8 && event.y>=win->rect.y+win->rect.h-8;
                if (desktop.resize || event.y<win->rect.y+TITLE) {
                    desktop.drag=slot;desktop.x=event.x-win->rect.x;desktop.y=event.y-win->rect.y;
                }
            }
            repaint=true;
        }
        if (pressed && desktop.drag>=0) {
            struct ui_rect *win=&desktop.windows[desktop.drag].rect;
            if (desktop.resize) {
                win->w=clamp(event.x-win->x+1,48,CANVAS_WIDTH-win->x);
                win->h=clamp(event.y-win->y+1,32,CANVAS_HEIGHT-win->y);
            } else {
                win->x=clamp(event.x-desktop.x,0,CANVAS_WIDTH-win->w);
                win->y=clamp(event.y-desktop.y,0,CANVAS_HEIGHT-win->h);
            }
            repaint=true;
        }
        if (!pressed) { desktop.drag=-1; }
        desktop.buttons=event.buttons;
    }
    if (desktop.focus>=0 && desktop.drag<0) {
        struct window *win=&desktop.windows[desktop.focus];
        if (event.kind==CANVAS_POINTER) {
            event.x=clamp((event.x-win->rect.x-1)*GUI_WIDTH/(win->rect.w-2),0,GUI_WIDTH-1);
            event.y=clamp((event.y-win->rect.y-TITLE)*GUI_HEIGHT/(win->rect.h-TITLE-1),0,GUI_HEIGHT-1);
        }
        struct gui_message message={.version=GUI_VERSION,.op=GUI_INPUT,.event=event};
        reply(socket,win->peer,&message);
    }
    return !repaint || render(canvas,screen);
}
int app_main(void)
{
    char option[12];
    bool headless=uos_argc()==2 && uos_arg(1,option,sizeof(option))>0 && !strcmp(option,"check");
    if (uos_argc()!=1 && !headless) { return 2; }
    int64_t socket=uos_socket(UOS_AF_UNIX,UOS_SOCK_DGRAM,0),canvas=-1;
    if (socket<0 || uos_bind((unsigned)socket,GUI_SERVER)) { return 1; }
    if (!headless) {
        canvas=uos_nfd_open("/dev/canvas",UOS_WRITE|UOS_CLOEXEC);
        if (canvas<0 || uos_ioctl((unsigned)canvas,UOS_IOCTL_CANVAS_BEGIN,NULL,0)) { return 1; }
    }
    desktop.focus=desktop.drag=-1;
    bool ok=render((int)canvas,screen);
    uos_puts("guicomp: ready\n");
    int64_t deadline=headless ? uos_time_ms()+9000 : INT64_MAX;
    while (ok && uos_time_ms()<deadline && (!headless || desktop.closed<2)) {
        struct uos_poll_fd poll={.fd=(unsigned)socket,.events=UOS_EVENT_READ};
        int64_t ready=uos_poll(&poll,1,20);
        if (ready<0) { break; }
        if (ready) { ok=receive((unsigned)socket,(int)canvas); }
        int64_t now=uos_time_ms();
        for (unsigned i=0;i<GUI_WINDOWS;++i) {
            if (desktop.windows[i].live && now-desktop.windows[i].activity>6000) {
                close_window((int)i);ok=ok && render((int)canvas,screen);
            }
        }
        if (canvas>=0) {
            struct canvas_input event;
            while (ok && !uos_ioctl((unsigned)canvas,UOS_IOCTL_CANVAS_INPUT,&event,sizeof(event))) {
                ok=input((unsigned)socket,(int)canvas,event);
            }
        }
    }
    bool passed=ok && desktop.peak>=2 && desktop.closed==2;
    for (unsigned i=0;i<GUI_WINDOWS;++i) { if (desktop.windows[i].live) { close_window((int)i); } }
    (void)uos_nfd_close((unsigned)socket);
    if (canvas>=0) { (void)uos_nfd_close((unsigned)canvas); }
    if (headless && passed) { uos_puts("PASS: two GUI clients shared surfaces and closed cleanly.\n"); }
    return (headless ? passed : ok) ? 0 : 1;
}
