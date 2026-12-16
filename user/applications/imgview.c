#include "image_decode.h"
#include "gui_client.h"
#include "text_io.h"
#include "native_dev.h"

static void *reserve(size_t bytes)
{
    if (!bytes) { return NULL; }
    int64_t address=uos_mmap(NULL,bytes,UOS_READ|UOS_WRITE,UOS_MAP_ANON|UOS_MAP_PRIVATE,0,0);
    return address>0 ? (void *)(uintptr_t)address : NULL;
}
static uint32_t to_pixel(uint32_t p,unsigned format)
{
    unsigned a=p>>24,r=(p>>16&255)*a/255,g=(p>>8&255)*a/255,b=(p&255)*a/255;
    if (!format) { return (r>>3)<<11|(g>>2)<<5|b>>3; }
    if (format>=3) { unsigned temp=r;r=b;b=temp; }
    return 0xff000000u|r<<16|g<<8|b;
}
static bool paint(unsigned fd,const struct uos_fb_mode *mode,const struct image_info *image,const uint32_t *data,bool cover)
{
    unsigned w=mode->width,h=mode->height,bpp=mode->format ? 4 : 2;
    if (!w || !h || w>8192 || h>8192 || mode->format>4 || mode->stride<w*bpp) { return false; }
    unsigned dw=w,dh=h;
    bool wide=(uint64_t)image->width*h>(uint64_t)image->height*w;
    if (wide!=cover) { dh=(unsigned)((uint64_t)image->height*w/image->width); }
    else { dw=(unsigned)((uint64_t)image->width*h/image->height); }
    if (!dw) { dw=1; }if (!dh) { dh=1; }
    int left=((int)w-(int)dw)/2,top=((int)h-(int)dh)/2;
    for (unsigned y=0;y<h;++y) {
        if (uos_nfd_seek(fd,(int64_t)y*mode->stride,UOS_SEEK_SET)<0) { return false; }
        int sy=(int)y-top;
        for (unsigned x=0;x<w;) {
            unsigned char row[512];
            unsigned count=w-x<sizeof(row)/bpp ? w-x : sizeof(row)/bpp;
            for (unsigned i=0;i<count;++i) {
                int sx=(int)(x+i)-left;
                uint32_t p=0xff000000;
                if (sx>=0 && sy>=0 && (unsigned)sx<dw && (unsigned)sy<dh) {
                    unsigned yy=(unsigned)((uint64_t)sy*image->height/dh);
                    unsigned xx=(unsigned)((uint64_t)sx*image->width/dw);
                    p=data[(size_t)yy*image->width+xx];
                }
                p=to_pixel(p,mode->format);
                for (unsigned j=0;j<bpp;++j) { row[i*bpp+j]=(unsigned char)(p>>(8*j)); }
            }
            if (uos_nfd_write(fd,row,count*bpp)!=(int64_t)(count*bpp)) { return false; }
            x+=count;
        }
    }
    return true;
}
static bool window_image(const struct image_info *image,const uint32_t *data,bool check)
{
    struct gui_client window;
    if (!gui_open(&window,"Image Viewer")) { return false; }
    for (unsigned y=0;y<GUI_HEIGHT;++y) {
        for (unsigned x=0;x<GUI_WIDTH;++x) {
            unsigned sx=x*image->width/GUI_WIDTH,sy=y*image->height/GUI_HEIGHT;
            window.pixels[y*GUI_WIDTH+x]=(uint16_t)to_pixel(data[(size_t)sy*image->width+sx],0);
        }
    }
    bool ok=gui_present(&window,(struct ui_rect){0,0,GUI_WIDTH,GUI_HEIGHT});
    if (ok && check) {
        char sample[GUI_CLIPBOARD_BYTES]="ourgui-shared-clipboard";
        ok=gui_clipboard(&window,sample,true);
    }
    if (ok) {
        uos_puts("imgview: window displayed\n");
        struct canvas_input event;
        int64_t end=check ? uos_time_ms()+2800 : INT64_MAX;
        while (uos_time_ms()<end) {
            if (gui_next(&window,&event,200) && event.kind==CANVAS_KEY &&
                (event.key=='q' || event.key==CANVAS_CLOSE)) { break; }
        }
    }
    gui_close(&window);
    return ok;
}
int app_main(void)
{
    char path[256],option[16];
    int64_t argc=uos_argc();
    if (argc==2 && uos_arg(1,option,sizeof(option))>0 && text_equal(option,"--gui")) {
        struct gui_client window;
        if (!gui_open(&window,"Open Image")) { return 1; }
        bool chosen=gui_file_dialog(&window,false,path);
        gui_close(&window);
        if (!chosen) { return 0; }
        struct app_args args;
        char self[256];
        if (uos_arg(0,self,sizeof(self))<=0) { return 1; }
        args=(struct app_args){0};
        if (!dev_args_add(&args,self) || !dev_args_add(&args,"--gui") || !dev_args_add(&args,path)) { return 1; }
        return uos_exec(&args)<0 ? 1 : 0;
    }
    bool has_option=argc==3 && uos_arg(1,option,sizeof(option))>0;
    bool cover=has_option && text_equal(option,"-cover");
    bool check=has_option && text_equal(option,"--gui-check");
    bool gui=check || (has_option && text_equal(option,"--gui"));
    if ((!cover && !gui && argc!=2) || uos_arg(cover || gui ? 2 : 1,path,sizeof(path))<=0) {
        uos_puts("Usage: imgview [-cover | --gui] FILE\n");return 2;
    }
    int64_t file=uos_open(path,UOS_READ),fd=UOS_ERROR;
    struct uos_file_info stat;
    struct image_info image={0};
    size_t size=0,pixels=0;
    void *memory=NULL,*work=NULL;
    uint32_t *data=NULL;
    bool ok=false;
    if (file>=0 && !uos_fstat((uint64_t)file,&stat) && stat.bytes && stat.bytes<=16*1024*1024) {
        size=(size_t)stat.bytes;memory=reserve(size);
        size_t at=0;
        while (memory && at<size) {
            size_t n=size-at<512 ? size-at : 512;
            if (uos_read((uint64_t)file,(unsigned char *)memory+at,n)!=(int64_t)n) { break; }
            at+=n;
        }
        if (at==size && image_probe(memory,size,&image)) {
            pixels=(size_t)image.width*image.height;
            data=reserve(pixels*sizeof(*data));work=reserve(image.scratch);
            struct uos_fb_mode mode;
            if (data && (!image.scratch || work) && image_decode(memory,size,data,pixels,work,image.scratch)) {
                if (gui) { ok=window_image(&image,data,check); }
                else {
                    fd=uos_nfd_open("/dev/fb0",UOS_WRITE);
                ok=fd>=0 && !uos_ioctl((unsigned)fd,UOS_IOCTL_FB_MODE,&mode,sizeof(mode)) &&
                    paint((unsigned)fd,&mode,&image,data,cover);
                }
            }
        }
    }
    if (fd>=0) { (void)uos_nfd_close((unsigned)fd); }
    if (file>=0) { (void)uos_close((uint64_t)file); }
    if (work) { (void)uos_munmap(work,image.scratch); }
    if (data) { (void)uos_munmap(data,pixels*sizeof(*data)); }
    if (memory) { (void)uos_munmap(memory,size); }
    uos_puts(ok ? "imgview: image displayed\n" : "imgview: image or framebuffer unavailable\n");
    return ok ? 0 : 1;
}
