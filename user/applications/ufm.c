#include "gui_client.h"
#include "user.h"
#include "libc.h"
#include "ui.h"

enum { COLUMNS=80,ROWS=24,VISIBLE=19 };
struct pane { char path[256];unsigned row,top; };
static const struct ui terminal;

static void position(int x,int y)
{
    printf("\033[%d;%dH",y/8+1,x+1);
}

static void display_text(int x,int y,const char *text)
{
    position(x,y);
    char safe[COLUMNS];
    size_t length=0;
    for (;*text && length<sizeof(safe);++text) {
        unsigned char byte=(unsigned char)*text;
        safe[length++]=byte>=32 && byte<127 ? (char)byte : '?';
    }
    uos_write(safe,length);
}

static const struct ui terminal={.clip={0,0,COLUMNS,ROWS*8},.text=display_text};

static bool join(char out[256],const char *dir,const char *name,const char *suffix)
{
    int length=snprintf(out,256,"%s%s%s%s",dir,dir[strlen(dir)-1]=='/' ? "" : "/",name,suffix);
    return length>0 && length<256;
}

static void show(const struct pane *pane,int column,bool active)
{
    struct uos_entry entry;
    ui_label(&terminal,column,0,pane->path,39);
    for (unsigned row=0;row<VISIBLE;++row) {
        unsigned index=pane->top+row;
        int64_t result=uos_readdir(pane->path,index,&entry);
        if (result<=0) { break; }
        if (active && index==pane->row) { uos_puts("\033[7m"); }
        char name[40];
        snprintf(name,sizeof(name),"%c %.35s",entry.type==UOS_DIRECTORY ? '/' : ' ',entry.name);
        ui_label(&terminal,column,8*(row+1),name,39);
        if (active && index==pane->row) { uos_puts("\033[0m"); }
    }
}

static void parent(struct pane *pane)
{
    char *last=strrchr(pane->path,'/');
    if (last==pane->path) { last[1]=0; }
    else if (last) { *last=0; }
    pane->row=pane->top=0;
}

static bool directory(struct pane *pane,const char *path)
{
    struct uos_entry info;
    if (uos_stat(path,&info)<0 || info.type!=UOS_DIRECTORY) { return false; }
    strcpy(pane->path,path);
    size_t length=strlen(pane->path);
    while (length>1 && pane->path[length-1]=='/') { pane->path[--length]=0; }
    pane->row=pane->top=0;
    return true;
}

static int64_t key_read(void)
{
    int64_t key;
    do { key=uos_readkey(UOS_KEY_TIMEOUT_MAX_MS); } while (key==UOS_ETIMEDOUT);
    return key;
}

static bool raw_mode(void)
{
    for (unsigned i=0;i<25;++i) {
        if (!uos_terminal_set_mode(0)) { return true; }
        if (uos_sleep_ms(10)) { break; }
    }
    return false;
}

static bool preview(const char *path)
{
    int64_t handle=uos_open(path,UOS_READ);
    if (handle<0) { return false; }
    unsigned char bytes[256];
    int64_t length=uos_read((uint64_t)handle,bytes,sizeof(bytes));
    bool ok=uos_close((uint64_t)handle)==0 && length>=0;
    if (!ok) { return false; }
    uos_puts("\033[2J");
    ui_label(&terminal,0,0,path,COLUMNS);
    for (unsigned i=0;i<(unsigned)length;i+=16) {
        position(0,(int)(i/16+2)*8);
        printf("%04x ",i);
        for (unsigned j=i;j<(unsigned)length && j<i+16;++j) { printf("%02x ",(unsigned)bytes[j]); }
    }
    ui_label(&terminal,0,22*8,"Hex preview (first 256 bytes). Press a key to return.",COLUMNS);
    return key_read()>=0;
}

static bool argument(struct app_args *args,const char *value)
{
    size_t bytes=strlen(value)+1;
    if (args->count==APP_ARG_LIMIT || bytes>APP_ARG_BYTES-args->used) { return false; }
    args->offset[args->count++]=args->used;
    memcpy(args->bytes+args->used,value,bytes);
    args->used+=(unsigned)bytes;
    return true;
}

static int64_t launch(const char *program,const char *option,const char *path,const char *target,unsigned mode)
{
    struct app_args args={0};
    struct uos_stdio io={0};
    if (!argument(&args,program) || (option && (!argument(&args,option) || !argument(&args,path)))) { return -1; }
    if (target) { strcpy(io.output,target); }
    uos_puts("\033[0m\033[?25h\033[2J\033[H");
    if (uos_terminal_set_mode(mode)) { return UOS_EINTR; }
    int64_t pid=uos_spawn_ex(&args,target ? 30 : 60,target ? &io : NULL,0);
    int64_t result=pid>0 ? uos_wait((uint64_t)pid) : pid;
    if (!raw_mode()) { return UOS_EINTR; }
    if (!target && pid>0) {
        position(0,23*8);
        uos_puts("Press a key to return to the file manager.");
        if (key_read()<0) { return UOS_EINTR; }
    }
    uos_puts("\033[?25l");
    return result;
}

static int gui_browser(struct pane *pane,bool check)
{
    struct gui_client window;
    if (!gui_open(&window,"Files")) { return 1; }
    bool ok=true,shown=false;
    struct ui_widget rows[]={
        {.bounds={0,16,GUI_WIDTH,8},.kind=UI_WIDGET_BUTTON},
        {.bounds={0,24,GUI_WIDTH,8},.kind=UI_WIDGET_BUTTON},
    };
    struct ui_scene list;
    ui_scene_init(&list,rows,2);
    int64_t viewer=0;
    if (check) {
        char sample[GUI_CLIPBOARD_BYTES];
        ok=gui_clipboard(&window,sample,false) && !strcmp(sample,"ourgui-shared-clipboard");
    }
    int64_t end=check ? uos_time_ms()+2800 : INT64_MAX;
    while (ok && uos_time_ms()<end) {
        memset(window.pixels,0,GUI_BYTES);
        gui_text_scaled(window.pixels,0,0,pane->path,0x07ff,16);
        for (unsigned row=0;row<2;++row) {
            struct uos_entry entry;
            unsigned index=pane->top+row;
            if (uos_readdir(pane->path,index,&entry)<=0) { break; }
            unsigned y=16+row*8;
            if (index==pane->row) {
                for (unsigned i=y*GUI_WIDTH;i<(y+8)*GUI_WIDTH;++i) { window.pixels[i]=0x21ab; }
            }
            char label[9];
            snprintf(label,sizeof(label),"%c%.7s",entry.type==UOS_DIRECTORY ? '/' : ' ',entry.name);
            gui_text(window.pixels,0,y,label,0xffff);
        }
        ok=gui_present(&window,(struct ui_rect){0,0,GUI_WIDTH,GUI_HEIGHT});
        if (!ok) { break; }
        if (!shown) { uos_puts("ufm: window displayed\n");shown=true; }
        struct canvas_input event;
        while (!gui_next(&window,&event,200) && uos_time_ms()<end) {
            struct uos_child_info info;
            if (viewer && !uos_child_poll((uint64_t)viewer,&info) && info.finished) {
                (void)uos_wait((uint64_t)viewer);viewer=0;
            }
        }
        if (uos_time_ms()>=end) { break; }
        struct uos_entry entry;
        if (event.kind==CANVAS_POINTER) {
            unsigned row=ui_scene_pointer(&list,event.x,event.y,(event.buttons&1)!=0);
            if (row<list.count) {
                unsigned selected=pane->top+row;
                if (uos_readdir(pane->path,selected,&entry)>0) { pane->row=selected; }
            }
            continue;
        }
        if (event.kind!=CANVAS_KEY) { continue; }
        if (event.key=='q' || event.key==CANVAS_CLOSE) { break; }
        if (event.key==UOS_KEY_LEFT) { parent(pane);continue; }
        if ((event.key=='k' || event.key==UOS_KEY_UP) && pane->row) { --pane->row; }
        if ((event.key=='j' || event.key==UOS_KEY_DOWN) &&
            uos_readdir(pane->path,pane->row+1,&entry)>0) { ++pane->row; }
        if (pane->row<pane->top) { pane->top=pane->row; }
        if (pane->row>=pane->top+2) { pane->top=pane->row-1; }
        if (event.key=='c' || event.key==CANVAS_COPY || event.key=='\n' ||
            event.key=='\r' || event.key==UOS_KEY_RIGHT) {
            char target[256];
            if (uos_readdir(pane->path,pane->row,&entry)<=0 || !join(target,pane->path,entry.name,"")) { continue; }
            if (event.key=='c' || event.key==CANVAS_COPY) {
                char text[GUI_CLIPBOARD_BYTES];
                snprintf(text,sizeof(text),"%s",target);
                (void)gui_clipboard(&window,text,true);
            } else if (entry.type==UOS_DIRECTORY) {
                (void)directory(pane,target);
            } else if (!viewer) {
                const char *ext=strrchr(target,'.');
                if (ext && (!strcmp(ext,".png") || !strcmp(ext,".bmp") ||
                            !strcmp(ext,".PNG") || !strcmp(ext,".BMP"))) {
                    struct app_args args={0};
                    if (argument(&args,"/boot/IMGVIEW.ELF") && argument(&args,"--gui") && argument(&args,target)) {
                        int64_t pid=uos_spawn_ex(&args,60,NULL,0);
                        if (pid>0) { viewer=pid; }
                    }
                }
            }
        }
    }
    gui_close(&window);
    return ok ? 0 : 1;
}
int app_main(void)
{
    struct pane panes[2]={0};
    char cwd[256],other[256]="/tmp";
    int64_t argc=uos_argc();
    char option[16];
    if (argc>=2 && uos_arg(1,option,sizeof(option))>0 && (!strcmp(option,"--gui") || !strcmp(option,"--gui-check"))) {
        if (argc>3 || uos_getcwd(cwd,sizeof(cwd))<0 ||
            (argc==3 && uos_arg(2,cwd,sizeof(cwd))<=0) || !directory(&panes[0],cwd)) { return 2; }
        return gui_browser(&panes[0],!strcmp(option,"--gui-check"));
    }
    if (argc>3 || uos_getcwd(cwd,sizeof(cwd))<0 ||
        (argc>=2 && uos_arg(1,cwd,sizeof(cwd))<=0) ||
        (argc==3 && uos_arg(2,other,sizeof(other))<=0) ||
        *cwd!='/' || *other!='/' || !directory(&panes[0],cwd) || !directory(&panes[1],other)) {
        uos_puts("Usage: ufm [/left-directory [/right-directory]]\n");
        return 2;
    }
    int64_t mode=uos_terminal_mode();
    if (mode<0 || !raw_mode()) { uos_puts("ufm: interactive terminal required\n");return 1; }
    unsigned active=0;
    const char *status="";
    int result=0;
    uos_puts("\033[?25l");
    for (;;) {
        uos_puts("\033[2J");
        show(&panes[0],0,active==0);
        show(&panes[1],41,active==1);
        ui_label(&terminal,0,21*8,status,COLUMNS);
        ui_label(&terminal,0,22*8,"Arrows browse  Tab pane  Enter open  c copy  m move  r clone",COLUMNS);
        ui_label(&terminal,0,23*8,"a tar.gz directory  z gzip file  h hex preview  q quit",COLUMNS);
        int64_t key=key_read();
        if (key=='q' || key==3 || key<0) { result=key<0 ? 1 : key==3 ? 130 : 0;break; }
        status="";
        if (key=='\t') { active^=1;continue; }
        struct pane *pane=&panes[active];
        struct uos_entry entry;
        if (key==UOS_KEY_LEFT) { parent(pane);continue; }
        if (key==UOS_KEY_UP) {
            if (pane->row) { --pane->row; }
            if (pane->row<pane->top) { pane->top=pane->row; }
            continue;
        }
        if (key==UOS_KEY_DOWN) {
            if (uos_readdir(pane->path,pane->row+1,&entry)>0) { ++pane->row; }
            if (pane->row>=pane->top+VISIBLE) { pane->top=pane->row-VISIBLE+1; }
            continue;
        }
        if (uos_readdir(pane->path,pane->row,&entry)<=0) { continue; }
        char path[256],target[256];
        if (!join(path,pane->path,entry.name,"")) { status="Path too long";continue; }
        if (key=='\n' || key=='\r' || key==UOS_KEY_RIGHT) {
            if (entry.type==UOS_DIRECTORY) { (void)directory(pane,path);continue; }
            size_t length=strlen(path);
            if (length<4 || (strcmp(path+length-4,".elf") && strcmp(path+length-4,".ELF"))) {
                status="Select an ELF to launch or use h for hex preview";continue;
            }
            int64_t child=launch(path,NULL,NULL,NULL,(unsigned)mode);
            if (child==UOS_EINTR) { result=1;break; }
            status=child==0 ? "Program exited successfully" : "Program failed";
            continue;
        }
        if (key=='h') { status=preview(path) ? "" : "Preview failed";continue; }
        if (key!='a' && key!='z' && key!='r' && key!='m' && key!='c') { continue; }
        if ((key=='a')!=(entry.type==UOS_DIRECTORY) && key!='m') { status="Operation does not apply to this entry";continue; }
        const char *suffix=key=='a' ? ".tar.gz" : key=='z' ? ".gz" : "";
        if (!join(target,panes[active^1].path,entry.name,suffix)) { status="Destination path too long";continue; }
        struct uos_file_metadata metadata;
        if (uos_vfs_control(UOS_VFS_LSTAT,target,(uintptr_t)&metadata,sizeof(metadata))!=UOS_ENOENT) {
            status="Destination exists or cannot be checked";continue;
        }
        int64_t action=key=='c' ? uos_copy(path,target) : key=='m' ? uos_rename(path,target) :
            key=='r' ? uos_reflink(path,target) : key=='a' ?
            launch("/boot/TAR.ELF","create-gz",path,target,(unsigned)mode) :
            launch("/boot/COMPRESS.ELF","gzip",path,target,(unsigned)mode);
        if (action==UOS_EINTR && (key=='a' || key=='z')) { result=1;break; }
        status=action>=0 && ((key!='a' && key!='z') || !action) ? "Operation complete" : "Operation failed";
        if (!action && key=='m') { pane->row=pane->top=0; }
    }
    uos_puts("\033[0m\033[?25h\033[2J\033[H");
    return uos_terminal_set_mode((unsigned)mode) ? 1 : result;
}
