#include "qemu_peripherals.h"
#include "console.h"
#include "cpu.h"
#include "font8x8.h"
#include "framebuffer.h"
#include "process.h"
#include <string.h>

enum { WINDOWS=4,WIDTH=672,HEIGHT=384,TITLE=26,BAR=36,
       COLS=WIDTH/8,ROWS=HEIGHT/16,SURFACE_BYTES=WIDTH*HEIGHT*4,PAGES=SURFACE_BYTES/PAGE_SIZE };
struct window {
    int x,y;
    uint64_t physical;
    struct fb_terminal terminal;
    uint16_t cells[COLS*ROWS];
};
static struct {
    struct fb_mode mode;
    uint64_t composition;
    struct window windows[WINDOWS];
    unsigned order[WINDOWS],focus;
    int x,y,drag_x,drag_y,pending;
    uint64_t redraw_at;
    bool active,dirty,pressed,dragging;
} desktop;

static int clamp(int n,int low,int high)
{ return n<low ? low : n>high ? high : n; }

static volatile uint32_t *row(int y)
{ return (volatile uint32_t *)(uintptr_t)(desktop.composition+(uint64_t)y*desktop.mode.stride); }

static uint32_t over(uint32_t old,uint32_t rgb,unsigned alpha)
{
    unsigned behind=255-alpha;
    unsigned rb=(((old&0xff00ff)*behind+(rgb&0xff00ff)*alpha)>>8)&0xff00ff;
    unsigned g=(((old&0xff00)*behind+(rgb&0xff00)*alpha)>>8)&0xff00;
    return 0xff000000|rb|g;
}

static void rectangle(int x,int y,int w,int h,uint32_t rgb,unsigned alpha)
{
    int wide=(int)desktop.mode.width,high=(int)desktop.mode.height;
    int left=clamp(x,0,wide),right=clamp(x+w,0,wide),end=clamp(y+h,0,high);
    for (int j=clamp(y,0,high);j<end;++j) {
        volatile uint32_t *p=row(j);
        for (int i=left;i<right;++i) { p[i]=alpha==255 ? 0xff000000|rgb : over(p[i],rgb,alpha); }
    }
}

static void title(int x,int y,const char *text)
{
    for (;*text;++text,x+=8) {
        for (int j=0;j<8;++j) {
            unsigned bits=font[(unsigned char)*text-32][j];
            for (int i=0;i<8;++i) { if ((bits>>i)&1) { rectangle(x+i,y+j,1,1,0xf1f5ff,255); } }
        }
    }
}

static void blit(const struct window *window)
{
    const uint32_t *source=(const void *)(uintptr_t)window->physical;
    int x=window->x,y=window->y+TITLE;
    int width=clamp((int)desktop.mode.width-x,0,WIDTH);
    int height=clamp((int)desktop.mode.height-y,0,HEIGHT);
    for (int j=0;j<height;++j) {
        volatile uint32_t *dest=row(y+j)+x;
        for (int i=0;i<width;++i) { dest[i]=source[j*WIDTH+i]; }
    }
}

static void draw(void)
{
    static const char *const labels[]={"Terminal 1","Terminal 2","Terminal 3","Terminal 4"};
    int w=(int)desktop.mode.width,h=(int)desktop.mode.height;
    for (int y=0;y<h;y+=32) {
        unsigned shade=(unsigned)y*24/(unsigned)h;
        rectangle(0,y,w,32,0x16243c+shade*0x010101,255);
    }
    for (unsigned i=0;i<WINDOWS;++i) {
        unsigned slot=desktop.order[i];
        const struct window *window=&desktop.windows[slot];
        int x=window->x,y=window->y;
        rectangle(x+7,y+7,WIDTH+4,HEIGHT+TITLE+4,0x03050c,160);
        rectangle(x-1,y-1,WIDTH+2,HEIGHT+TITLE+2,0x6689b3,255);
        rectangle(x,y,WIDTH,TITLE,slot==desktop.focus ? 0x26548a : 0x32465c,255);
        title(x+12,y+9,labels[slot]);blit(window);
    }
    rectangle(0,h-BAR,w,BAR,0x101a29,236);
    for (unsigned i=0;i<WINDOWS;++i) {
        int x=12+(int)i*131;
        rectangle(x,h-BAR+5,121,BAR-10,i==desktop.focus ? 0x2d5a94 : 0x26374d,255);
        title(x+12,h-BAR+14,labels[i]);
    }
    for (int j=0;j<16;++j) {
        int width=j<11 ? 1+j/2 : (j<14 ? 5 : 2);
        rectangle(desktop.x+1,desktop.y+j+1,width+1,1,0,208);
        rectangle(desktop.x,desktop.y+j,width,1,0xffffff,255);
    }
}

bool qemu_desktop_active(void) { return desktop.active; }

bool qemu_desktop_start(void)
{
    if (desktop.active) { return true; }
    if (!framebuffer_qemu_ramfb() || !framebuffer_device_mode(&desktop.mode) ||
        desktop.mode.width<WIDTH+160 || desktop.mode.height<HEIGHT+TITLE+BAR+160) { return false; }
    unsigned pages=(unsigned)((desktop.mode.size+PAGE_SIZE-1)/PAGE_SIZE);
    if (!page_alloc_run(pages,&desktop.composition)) { return false; }
    for (unsigned i=0;i<WINDOWS;++i) {
        struct window *window=&desktop.windows[i];
        if (!page_alloc_run(PAGES,&window->physical)) { qemu_desktop_stop();return false; }
        struct fb_mode mode={window->physical,SURFACE_BYTES,WIDTH,HEIGHT,WIDTH*4,FB_XRGB8888};
        if (!fb_terminal_attach(&window->terminal,&mode,(void *)(uintptr_t)mode.base,window->cells,COLS*ROWS)) {
            qemu_desktop_stop();return false;
        }
        fb_terminal_clear(&window->terminal);
        window->x=46+115*(int)i;window->y=40+68*(int)i;
        desktop.order[i]=(i+1)%WINDOWS;
    }
    desktop.active=true;desktop.dirty=true;desktop.pending=CONSOLE_NO_INPUT;
    desktop.x=(int)desktop.mode.width/2;desktop.y=(int)desktop.mode.height/2;
    desktop.redraw_at=0;desktop.focus=0;
    return true;
}

void qemu_desktop_stop(void)
{
    desktop.active=false;
    for (unsigned i=0;i<WINDOWS;++i) {
        if (desktop.windows[i].physical) { (void)page_free_run(desktop.windows[i].physical,PAGES); }
    }
    if (desktop.composition) {
        unsigned pages=(unsigned)((desktop.mode.size+PAGE_SIZE-1)/PAGE_SIZE);
        (void)page_free_run(desktop.composition,pages);
    }
    memset(&desktop,0,sizeof(desktop));
}

void qemu_desktop_service(void)
{
    if (!desktop.active || !desktop.dirty) { return; }
    uint64_t now=timer_ticks();
    if (now<desktop.redraw_at) { return; }
    draw();
    memcpy((void *)(uintptr_t)desktop.mode.base,(const void *)(uintptr_t)desktop.composition,(size_t)desktop.mode.size);
    __asm__ volatile("dsb sy" ::: "memory");
    desktop.dirty=false;desktop.redraw_at=timer_ticks()+timer_frequency()/30;
}

void qemu_desktop_focus(unsigned focus)
{
    if (!desktop.active || focus>=WINDOWS || desktop.focus==focus) { return; }
    for (unsigned i=0;i<WINDOWS;++i) {
        if (desktop.order[i]==focus) {
            for (;i+1<WINDOWS;++i) { desktop.order[i]=desktop.order[i+1]; }
            break;
        }
    }
    desktop.order[WINDOWS-1]=focus;desktop.focus=focus;desktop.dirty=true;
}

static void select(unsigned slot)
{
    if (slot==desktop.focus) { return; }
    qemu_desktop_focus(slot);
    desktop.pending=CONSOLE_KEY_VT1+(int)slot;
}

void qemu_desktop_pointer(int x,int y,bool absolute,bool down)
{
    if (!desktop.active) { return; }
    int w=(int)desktop.mode.width,h=(int)desktop.mode.height;
    desktop.x=clamp(absolute ? x*(w-1)/32767 : desktop.x+x,0,w-1);
    desktop.y=clamp(absolute ? y*(h-1)/32767 : desktop.y+y,0,h-1);
    x=desktop.x;y=desktop.y;
    if (down && !desktop.pressed) {
        if (y>=h-BAR && x>=12 && x<12+131*WINDOWS) { select((unsigned)(x-12)/131); }
        else for (unsigned i=WINDOWS;i>0;--i) {
            unsigned slot=desktop.order[i-1];
            struct window *window=&desktop.windows[slot];
            if (x<window->x || x>=window->x+WIDTH || y<window->y || y>=window->y+HEIGHT+TITLE) { continue; }
            select(slot);
            desktop.dragging=y<window->y+TITLE;
            desktop.drag_x=x-window->x;desktop.drag_y=y-window->y;
            break;
        }
    }
    if (down && desktop.dragging) {
        struct window *window=&desktop.windows[desktop.focus];
        window->x=clamp(x-desktop.drag_x,0,w-WIDTH);
        window->y=clamp(y-desktop.drag_y,0,h-TITLE-BAR-20);
    }
    if (!down) { desktop.dragging=false; }
    desktop.pressed=down;desktop.dirty=true;
}

int qemu_desktop_focus_key(void)
{
    if (!desktop.active) { return CONSOLE_NO_INPUT; }
    int key=desktop.pending;desktop.pending=CONSOLE_NO_INPUT;return key;
}

void qemu_desktop_output(unsigned vt,char c)
{
    if (vt==WINDOWS) { vt=desktop.focus; }
    if (vt<WINDOWS) { fb_terminal_putc(&desktop.windows[vt].terminal,c);desktop.dirty=true; }
}
void qemu_desktop_clear(unsigned vt)
{
    if (vt==WINDOWS) { vt=desktop.focus; }
    if (vt<WINDOWS) { fb_terminal_clear(&desktop.windows[vt].terminal);desktop.dirty=true; }
}
bool qemu_desktop_size(unsigned *columns,unsigned *rows)
{ *columns=COLS;*rows=ROWS;return true; }

bool qemu_desktop_command(const char *line)
{
    if (qemu_command_is(line,"desktop off")) {
        qemu_desktop_stop();framebuffer_console_refresh();return true;
    }
    bool preview=qemu_command_is(line,"desktop on");
    if (!preview && !qemu_command_is(line,"desktop")) { return false; }
    if (!qemu_desktop_start()) { console_write("Desktop requires QEMU ramfb and sufficient RAM.\n");return true; }
    if (preview) { console_write("QEMU desktop active.\n");return true; }
    (void)process_shell_vts();
    qemu_desktop_stop();framebuffer_console_refresh();return true;
}
