#include "qemu_peripherals.h"
#include "console.h"
#include "cpu.h"
#include "font8x8.h"
#include "framebuffer.h"
#include "process.h"
#include "vfs.h"
#include "heap.h"
#include "image_decode.h"
#include <string.h>

enum { WINDOWS=4,WIDTH=672,HEIGHT=384,TITLE=26,BAR=36,
       COLS=WIDTH/8,ROWS=HEIGHT/16,SURFACE_BYTES=WIDTH*HEIGHT*4,PAGES=SURFACE_BYTES/PAGE_SIZE };
struct window {
    int x,y,width,height;
    uint64_t physical;
    struct fb_terminal terminal;
    fb_cell cells[COLS*ROWS];
};
static struct {
    struct fb_mode mode;
    uint64_t composition;
    struct window windows[WINDOWS];
    unsigned order[WINDOWS],focus;
    int x,y,drag_x,drag_y,pending;
    uint64_t redraw_at;
    bool active,dirty,pressed,dragging,resizing;
} desktop;
static fb_cell resize_cells[COLS*ROWS];
struct preview { uint32_t *pixels;struct image_info info; };
static struct preview wallpaper;
static struct {
    bool open,listing,more;
    unsigned page,skip,count;
    char cwd[RAMFS_PATH_MAX],name[14][RAMFS_PATH_MAX],text[768];
    bool directory[14];
    struct preview image;
} browser;

static int clamp(int n,int low,int high)
{ return n<low ? low : n>high ? high : n; }
static size_t text_length(const char *s)
{ size_t n=0;while (s[n]) { ++n; }return n; }
static bool starts(const char *text,const char *prefix)
{ while (*prefix) { if (*text++!=*prefix++) { return false; } }return true; }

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
        unsigned char ch=(unsigned char)*text;
        if (ch<32 || ch>126) { ch='?'; }
        for (int j=0;j<8;++j) {
            unsigned bits=font[ch-32][j];
            for (int i=0;i<8;++i) { if ((bits>>i)&1) { rectangle(x+i,y+j,1,1,0xf1f5ff,255); } }
        }
    }
}
static void label(int x,int y,const char *text,unsigned columns)
{
    char name[80];
    unsigned i=0;
    for (;text[i] && i<columns && i+1<sizeof(name);++i) { name[i]=text[i]; }
    name[i]=0;title(x,y,name);
}

static bool read_image(const char *path,struct preview *view)
{
    uint32_t bytes;
    if (vfs_file_size(path,&bytes)!=FS_OK || !bytes || bytes>4*1024*1024) { return false; }
    void *input=kmalloc(bytes);
    struct image_info info;
    size_t count;
    uint32_t *pixels=NULL;
    void *work=NULL;
    bool ok=input && vfs_read(path,0,input,bytes,&count)==FS_OK && count==bytes && image_probe(input,bytes,&info);
    if (ok) {
        size_t n=(size_t)info.width*info.height;
        pixels=kmalloc(n*sizeof(*pixels));work=info.scratch ? kmalloc(info.scratch) : NULL;
        ok=pixels && (!info.scratch || work) && image_decode(input,bytes,pixels,n,work,info.scratch);
    }
    (void)kfree(input);(void)kfree(work);
    if (!ok) { (void)kfree(pixels);return false; }
    (void)kfree(view->pixels);*view=(struct preview){pixels,info};return true;
}

static void picture(const struct preview *view,int x,int y,unsigned w,unsigned h)
{
    if (!view->pixels) { return; }
    for (unsigned j=0;j<h;++j) {
        unsigned yy=j*view->info.height/h;
        const uint32_t *source=view->pixels+(size_t)yy*view->info.width;
        volatile uint32_t *dest=row(y+(int)j)+x;
        for (unsigned i=0;i<w;++i) {
            uint32_t p=source[i*view->info.width/w];
            dest[i]=(p>>24)==255 ? p : over(dest[i],p,p>>24);
        }
    }
}

enum { FILE_X=220,FILE_Y=75,FILE_W=620,FILE_H=454,FILES_BUTTON=12+131*WINDOWS };
static void draw_browser(void)
{
    int x=FILE_X,y=FILE_Y;
    rectangle(x+5,y+5,FILE_W,FILE_H,0x03050c,170);
    rectangle(x,y,FILE_W,FILE_H,0x18273a,255);
    rectangle(x,y,FILE_W,TITLE,0x26548a,255);
    title(x+12,y+9,"Files");title(x+FILE_W-20,y+9,"X");
    title(x+12,y+35,"Up");
    label(x+64,y+35,browser.cwd,60);
    if (browser.listing) {
        for (unsigned i=0;i<browser.count;++i) {
            int at=y+57+(int)i*23;
            if (!(i&1)) { rectangle(x+8,at,FILE_W-16,22,0x20354b,255); }
            title(x+16,at+7,browser.directory[i] ? "[+]" : "   ");
            label(x+50,at+7,browser.name[i],65);
        }
        if (browser.page) { title(x+12,y+FILE_H-24,"Previous"); }
        if (browser.more) { title(x+FILE_W-54,y+FILE_H-24,"Next"); }
    } else if (browser.image.pixels) {
        unsigned w=FILE_W-32,h=FILE_H-88;
        if ((uint64_t)w*browser.image.info.height>(uint64_t)h*browser.image.info.width) {
            w=h*browser.image.info.width/browser.image.info.height;
        } else { h=w*browser.image.info.height/browser.image.info.width; }
        if (w && h) { picture(&browser.image,x+16,y+59,w,h); }
    } else {
        char line[73];
        unsigned n=0,rows=0;
        for (const char *p=browser.text;rows<22;++p) {
            if (!*p || *p=='\n' || n==sizeof(line)-1) {
                line[n]=0;title(x+12,y+62+(int)rows++*16,line);n=0;
                if (!*p) { break; }
                if (*p=='\n') { continue; }
            }
            if (*p!='\r') { line[n++]=*p; }
        }
    }
}

static void directory_entry(const char *name,bool folder,size_t bytes,void *context)
{
    (void)bytes;(void)context;
    if (browser.skip) { --browser.skip;return; }
    if (browser.count==14) { browser.more=true;return; }
    size_t size=text_length(name);
    if (size>=sizeof(browser.name[0])) { return; }
    unsigned i=browser.count++;
    memcpy(browser.name[i],name,size+1);browser.directory[i]=folder;
}
static void browser_list(void)
{
    browser.listing=true;browser.count=0;browser.more=false;browser.skip=14*browser.page;
    (void)kfree(browser.image.pixels);browser.image=(struct preview){0};
    (void)vfs_list(browser.cwd,directory_entry,NULL);
}
static bool file_pointer(int x,int y)
{
    if (x>=FILES_BUTTON && x<FILES_BUTTON+100 && y>=(int)desktop.mode.height-BAR) {
        browser.open=!browser.open;
        if (browser.open) {
            if (!browser.cwd[0]) { memcpy(browser.cwd,"/",2); }
            browser_list();
        }
        return true;
    }
    if (!browser.open || x<FILE_X || x>=FILE_X+FILE_W || y<FILE_Y || y>=FILE_Y+FILE_H) { return false; }
    x-=FILE_X;y-=FILE_Y;
    if (y<TITLE && x>=FILE_W-36) { browser.open=false;return true; }
    if (y>=TITLE && y<53 && x<55) {
        if (browser.listing) {
            char path[RAMFS_PATH_MAX];bool folder;
            if (vfs_resolve(browser.cwd,"..",path,&folder)==FS_OK && folder) { memcpy(browser.cwd,path,text_length(path)+1); }
        }
        browser.page=0;browser_list();
    } else if (browser.listing && y>=57 && y<57+23*(int)browser.count) {
        unsigned i=(unsigned)(y-57)/23;
        char path[RAMFS_PATH_MAX];bool folder;
        if (vfs_resolve(browser.cwd,browser.name[i],path,&folder)!=FS_OK) { return true; }
        if (folder) { memcpy(browser.cwd,path,text_length(path)+1);browser.page=0;browser_list(); }
        else {
            size_t bytes;
            browser.listing=false;
            if (!read_image(path,&browser.image)) {
                if (vfs_read(path,0,browser.text,sizeof(browser.text)-1,&bytes)==FS_OK) { browser.text[bytes]=0; }
                else { memcpy(browser.text,"Preview unavailable",20); }
            }
        }
    } else if (browser.listing && y>=FILE_H-36) {
        if (x<100 && browser.page) { --browser.page;browser_list(); }
        else if (x>FILE_W-75 && browser.more) { ++browser.page;browser_list(); }
    }
    return true;
}

static void blit(const struct window *window)
{
    const uint32_t *source=(const void *)(uintptr_t)window->physical;
    int x=window->x,y=window->y+TITLE;
    int width=clamp((int)desktop.mode.width-x,0,window->width);
    int height=clamp((int)desktop.mode.height-y,0,window->height);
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
    picture(&wallpaper,0,0,(unsigned)w,(unsigned)h);
    for (unsigned i=0;i<WINDOWS;++i) {
        unsigned slot=desktop.order[i];
        const struct window *window=&desktop.windows[slot];
        int x=window->x,y=window->y;
        rectangle(x+7,y+7,window->width+4,window->height+TITLE+4,0x03050c,160);
        rectangle(x-1,y-1,window->width+2,window->height+TITLE+2,0x6689b3,255);
        rectangle(x,y,window->width,TITLE,slot==desktop.focus ? 0x26548a : 0x32465c,255);
        title(x+12,y+9,labels[slot]);blit(window);
        rectangle(x+window->width-8,y+TITLE+window->height-8,8,8,0x6689b3,255);
    }
    rectangle(0,h-BAR,w,BAR,0x101a29,236);
    for (unsigned i=0;i<WINDOWS;++i) {
        int x=12+(int)i*131;
        rectangle(x,h-BAR+5,121,BAR-10,i==desktop.focus ? 0x2d5a94 : 0x26374d,255);
        title(x+12,h-BAR+14,labels[i]);
    }
    rectangle(FILES_BUTTON,h-BAR+5,100,BAR-10,browser.open ? 0x2d5a94 : 0x26374d,255);
    title(FILES_BUTTON+12,h-BAR+14,"Files");
    if (browser.open) { draw_browser(); }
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
        window->width=WIDTH;window->height=HEIGHT;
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
    (void)kfree(browser.image.pixels);memset(&browser,0,sizeof(browser));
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

static void resize(struct window *window,int width,int height)
{
    struct fb_terminal *term=&window->terminal;
    width&=~7;height&=~15;
    if (width==window->width && height==window->height) { return; }
    unsigned columns=(unsigned)width/8,rows=(unsigned)height/16;
    unsigned copy=columns<term->columns ? columns : term->columns;
    for (unsigned y=0;y<rows;++y) {
        fb_cell *dst=resize_cells+y*columns;
        for (unsigned x=0;x<columns;++x) { dst[x]=' '|15u<<21; }
        if (y<term->rows) {
            const fb_cell *src=term->cells+((term->top+y)%term->rows)*term->columns;
            memcpy(dst,src,copy*sizeof(*dst));
        }
    }
    memcpy(term->cells,resize_cells,(size_t)columns*rows*sizeof(fb_cell));
    term->columns=columns;term->rows=rows;term->top=0;
    term->x=(unsigned)clamp((int)term->x,0,(int)columns-1);term->y=(unsigned)clamp((int)term->y,0,(int)rows-1);
    term->saved_x=term->x;term->saved_y=term->y;term->wrap=false;
    term->mode.width=(unsigned)width;term->mode.height=(unsigned)height;
    window->width=width;window->height=height;
    fb_terminal_repaint(term);
    process_desktop_size(desktop.focus,columns,rows);
}

void qemu_desktop_pointer(int x,int y,bool absolute,bool down)
{
    if (!desktop.active) { return; }
    int w=(int)desktop.mode.width,h=(int)desktop.mode.height;
    desktop.x=clamp(absolute ? x*(w-1)/32767 : desktop.x+x,0,w-1);
    desktop.y=clamp(absolute ? y*(h-1)/32767 : desktop.y+y,0,h-1);
    x=desktop.x;y=desktop.y;
    if (down && !desktop.pressed) {
        if (file_pointer(x,y)) { desktop.dragging=desktop.resizing=false; }
        else if (y>=h-BAR && x>=12 && x<12+131*WINDOWS) { select((unsigned)(x-12)/131); }
        else for (unsigned i=WINDOWS;i>0;--i) {
            unsigned slot=desktop.order[i-1];
            struct window *window=&desktop.windows[slot];
            if (x<window->x || x>=window->x+window->width || y<window->y || y>=window->y+window->height+TITLE) { continue; }
            select(slot);
            desktop.dragging=y<window->y+TITLE;
            desktop.resizing=x>=window->x+window->width-10 && y>=window->y+TITLE+window->height-10;
            desktop.drag_x=x-window->x;desktop.drag_y=y-window->y;
            break;
        }
    }
    if (down && desktop.dragging) {
        struct window *window=&desktop.windows[desktop.focus];
        window->x=clamp(x-desktop.drag_x,0,w-window->width);
        window->y=clamp(y-desktop.drag_y,0,h-TITLE-BAR-window->height);
    }
    if (down && desktop.resizing) {
        struct window *window=&desktop.windows[desktop.focus];
        resize(window,clamp(x-window->x+1,240,WIDTH),clamp(y-window->y-TITLE+1,128,HEIGHT));
    }
    if (!down) { desktop.dragging=desktop.resizing=false; }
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
{
    *columns=desktop.windows[desktop.focus].terminal.columns;
    *rows=desktop.windows[desktop.focus].terminal.rows;
    return true;
}

bool qemu_desktop_command(const char *line)
{
    static const char command[]="desktop wallpaper ";
    if (starts(line,command)) {
        const char *path=line+sizeof(command)-1;
        if (qemu_command_is(path,"off")) {
            (void)kfree(wallpaper.pixels);wallpaper=(struct preview){0};desktop.dirty=true;
        } else {
            char resolved[RAMFS_PATH_MAX];bool folder;
            bool ok=vfs_resolve("/",path,resolved,&folder)==FS_OK && !folder && read_image(resolved,&wallpaper);
            desktop.dirty|=ok;
            console_write(ok ? "Desktop wallpaper loaded.\n" : "Desktop wallpaper unavailable.\n");
        }
        return true;
    }
    if (qemu_command_is(line,"desktop off")) {
        qemu_desktop_stop();framebuffer_console_refresh();return true;
    }
    bool preview=qemu_command_is(line,"desktop on");
    if (!preview && !qemu_command_is(line,"desktop")) { return false; }
    if (!qemu_desktop_start()) { console_write("Desktop requires QEMU ramfb and sufficient RAM.\n");return true; }
    if (preview) { console_write("QEMU desktop active.\n");return true; }
    (void)process_shell_desktop();
    qemu_desktop_stop();framebuffer_console_refresh();return true;
}
