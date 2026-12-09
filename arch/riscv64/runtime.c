#include "virt.h"
#include "rv_hv.h"
#include "app_args.h"
#include "cpu.h"
#include "elf_app.h"
#include "fat32.h"
#include "heap.h"
#include "memory.h"
#include "persist.h"
#include "udp.h"
#include "user_abi.h"
#include <string.h>

enum { IMAGE_PAGES=64,STACK_PAGES=16,STACK_FIRST=IMAGE_PAGES+1,USER_PAGES=STACK_FIRST+STACK_PAGES+1,
       DEPTH=4, HANDLES=8, USER_R=2,USER_W=4,USER_X=8,BOOT_CWD=-1,DATA_CWD=-2,
       PIPE_BYTES=4096,PIPE_SLICE_MS=5 };
#define USER_TOP (RV_USER_CODE+(STACK_FIRST+STACK_PAGES)*RV_PAGE)

struct file {
    struct fat32_entry entry;
    char path[RAMFS_PATH_MAX];
    size_t size,offset;
    bool fat,data,live;
};
struct rv_pipe {
    unsigned char bytes[PIPE_BYTES];
    unsigned head,used;
    bool writer_closed,reader_closed;
};
enum pipe_wait { PIPE_READY,PIPE_READ_WAIT,PIPE_WRITE_WAIT,PIPE_FINISHED };
struct app {
    _Alignas(RV_PAGE) uint64_t root[512],middle[512],leaf[512];
    uint64_t backing,entry,child,deadline;
    struct app_args args;
    struct file files[HANDLES];
    int cwd,status,child_status;
    char data_cwd[RAMFS_PATH_MAX];
    struct rv_pipe *reader,*writer;
    uint64_t context[32];
    enum pipe_wait pipe_wait;
    size_t write_needed,output_size;
    unsigned input_file;
    char *output;
    bool streaming,resumed;
    bool output_full;
    bool heap;
    bool hv_fd;
};

static struct app apps[DEPTH];
static struct app stages_pool[UOS_PIPE_STAGES];
static struct rv_pipe rings[UOS_PIPE_STAGES-1];
static bool pipeline_live;
static struct app *running;
static struct fat32_volume boot;
static struct persist_volume data_volume;
static const uint64_t *shared_root;
static uint64_t next_pid=1;
static unsigned owner_hart;
static bool skip_lf;

static uint64_t pte(uint64_t address) { return address>>2; }
static void map_page(struct app *app,unsigned slot,unsigned flags)
{
    app->leaf[slot]=pte(app->backing+slot*RV_PAGE)|0xd1|flags;
}
static void *user_buffer(struct app *app,uint64_t address,size_t size,unsigned rights)
{
    if (address<RV_USER_CODE) { return NULL; }
    uint64_t offset=address-RV_USER_CODE;
    if (offset>=USER_PAGES*RV_PAGE || size>USER_PAGES*RV_PAGE-offset) { return NULL; }
    uint64_t end=(offset+(size ? size-1 : 0))/RV_PAGE;
    for (uint64_t i=offset/RV_PAGE;i<=end;++i) {
        if ((app->leaf[i]&(1|rights))!=(1|rights)) { return NULL; }
    }
    return (void *)(uintptr_t)(app->backing+offset);
}
static bool equals(const char *a,const char *b)
{
    while (*a && *a==*b) { ++a;++b; }
    return *a==*b;
}
static bool path_copy(struct app *app,uint64_t address,uint64_t length,char path[RAMFS_PATH_MAX])
{
    if (!length || length>=RAMFS_PATH_MAX) { return false; }
    const char *data=user_buffer(app,address,(size_t)length,USER_R);
    if (!data) { return false; }
    for (size_t i=0;i<length;++i) {
        if (!data[i]) { return false; }
        path[i]=data[i];
    }
    path[length]=0;
    return true;
}
static const char *boot_path(const struct app *app,const char *path)
{
    static const char prefix[]="/boot";
    unsigned i=0;
    while (prefix[i] && prefix[i]==path[i]) { ++i; }
    if (!prefix[i] && (!path[i] || path[i]=='/')) { return path[i] ? path+i : "/"; }
    return app->cwd==BOOT_CWD && path[0]!='/' ? path : NULL;
}
static size_t text_length(const char *text)
{
    size_t n=0;
    while (text[n]) { ++n; }
    return n;
}
static bool data_route(const struct app *app,const char *path)
{
    const char prefix[]="/data";
    unsigned i=0;
    while (prefix[i] && path[i]==prefix[i]) { ++i; }
    return (!prefix[i] && (!path[i] || path[i]=='/')) || (app->cwd==DATA_CWD && path[0]!='/');
}
static const char *data_path(const struct app *app,const char *path,char result[RAMFS_PATH_MAX])
{
    unsigned length=0;
    if (path[0]=='/') { path+=5; }
    else {
        length=(unsigned)text_length(app->data_cwd);
        if (length==1) { length=0; }
        memcpy(result,app->data_cwd,length);
    }
    while (*path) {
        while (*path=='/') { ++path; }
        if (!*path) { break; }
        const char *part=path;
        unsigned n=0;
        while (*path && *path!='/') { ++path;++n; }
        if (n==1 && part[0]=='.') { continue; }
        if (n==2 && part[0]=='.' && part[1]=='.') {
            while (length && result[--length]!='/') {}
            continue;
        }
        if (n>31 || length+n+1>=RAMFS_PATH_MAX) { return NULL; }
        result[length++]='/';
        memcpy(result+length,part,n);length+=n;
    }
    if (!length) { result[length++]='/'; }
    result[length]=0;
    return result;
}

static int64_t data_error(enum fs_result r)
{
    if (r==FS_OK) { return 0; }
    if (r==FS_NOT_FOUND) { return UOS_ENOENT; }
    if (r==FS_READ_ONLY || r==FS_ACCESS) { return UOS_EACCES; }
    if (r==FS_NO_NODES || r==FS_NO_SPACE) { return UOS_ENOSPC; }
    if (r==FS_EXISTS) { return UOS_EEXIST; }
    return UOS_ERROR;
}

static bool prepare(struct app *p)
{
    if (!page_alloc_run(USER_PAGES,&p->backing)) { return false; }
    memset((void *)(uintptr_t)p->backing,0,USER_PAGES*RV_PAGE);
    memcpy(p->root,shared_root,RV_PAGE);
    p->root[RV_USER_CODE>>30]=pte((uintptr_t)p->middle)|1;
    p->middle[0]=pte((uintptr_t)p->leaf)|1;
    for (unsigned i=STACK_FIRST;i<STACK_FIRST+STACK_PAGES;++i) { map_page(p,i,USER_R|USER_W); }
    return true;
}
static void release(struct app *p)
{
    rv_hv_owner_close((uintptr_t)p);
    udp_close_owner((uintptr_t)p);
    if (p->backing && !page_free_run(p->backing,USER_PAGES)) { rv_fail("RV64 user pages leaked"); }
    memset(p,0,sizeof(*p));
}
static bool load(struct app *app,const struct app_args *args)
{
    struct fat32_entry entry;
    const char *path=boot_path(app,args->bytes);
    if (!path || fat32_lookup(&boot,path,&entry)!=FS_OK || entry.directory ||
        !entry.size || entry.size>IMAGE_PAGES*RV_PAGE) { return false; }
    void *image=kmalloc(entry.size);
    if (!image) { return false; }
    struct app_image_plan plan;
    size_t got;
    bool ok=fat32_read(&boot,&entry,0,image,entry.size,&got)==FS_OK && got==entry.size &&
        app_elf_plan(image,entry.size,&plan)==APP_ELF_OK &&
        plan.end<=RV_USER_CODE+IMAGE_PAGES*RV_PAGE && prepare(app);
    if (ok) {
        for (unsigned i=0;i<plan.count;++i) {
            const struct app_segment *seg=&plan.segments[i];
            uint64_t start=seg->vaddr-RV_USER_CODE;
            unsigned rights=USER_R|(seg->flags&APP_PF_W ? USER_W : 0)|(seg->flags&APP_PF_X ? USER_X : 0);
            for (uint64_t page=0;page<seg->memsz;page+=RV_PAGE) { map_page(app,(unsigned)((start+page)/RV_PAGE),rights); }
            memcpy((void *)(uintptr_t)(app->backing+start),(const char *)image+seg->offset,seg->filesz);
        }
        app->entry=plan.entry;
        app->args=*args;
    }
    if (!kfree(image)) { rv_fail("RV64 ELF staging release"); }
    return ok;
}
static void set_deadline(uint64_t deadline)
{
    if (rv_sbi(0x54494d45,0,deadline,0,0)) { rv_fail("RV64 user timer"); }
}
static uint64_t address_space(const struct app *app)
{ return (UINT64_C(8)<<60)|((uintptr_t)app->root>>12); }

static void execute(struct app *app,uint64_t deadline,const uint64_t *regs)
{
    unsigned long status;
    __asm__ volatile("csrrci %0,sstatus,2" : "=r"(status) :: "memory");
    struct app *parent=running;
    app->deadline=deadline;
    running=app;
    uint64_t slice=rv_time()+PIPE_SLICE_MS*(timer_frequency()/1000);
    set_deadline(app->streaming && slice<deadline ? slice : deadline);
    rv_enter(app->entry,USER_TOP,address_space(app),0,regs);
    running=parent;
    if (parent) { rv_satp(address_space(parent)); }
    set_deadline(parent ? parent->deadline : UINT64_MAX);
    if (status&2) { __asm__ volatile("csrsi sstatus,2" ::: "memory"); }
}

bool rv_runtime_active(void) { return rv_hart()==owner_hart && running; }
static unsigned finish(struct app *app,int status)
{
    app->status=status;
    if (app->streaming) {
        app->pipe_wait=PIPE_FINISHED;
        if (app->reader) { app->reader->reader_closed=true; }
        if (app->writer) { app->writer->writer_closed=true; }
    }
    rv_satp(rv_kernel_satp);
    return 1;
}
static int64_t read_line(struct app *app, char *line,size_t capacity)
{
    size_t length=0;
    bool overflow=false;
    for (;;) {
        rv_net_poll();
        if (rv_time()>=app->deadline) { return UOS_EINTR; }
        unsigned char key;
        if (!rv_console_poll(&key)) { continue; }
        if (key=='\n' && skip_lf) { skip_lf=false;continue; }
        skip_lf=key=='\r';
        if (key=='\r' || key=='\n') {
            rv_print("\r\n");
            line[length]=0;
            return overflow ? UOS_ERROR : (int64_t)length;
        }
        if (key==3) { rv_print("^C\r\n");return UOS_ERROR; }
        if (key==4 && !length) { return UOS_EOF; }
        if ((key==8 || key==127) && length && !overflow) { --length;rv_print("\b \b"); }
        if (key>=' ' && key<127 && !overflow) {
            if (length==capacity-1) { overflow=true; }
            else { line[length++]=(char)key;rv_write((const char *)&key,1); }
        }
    }
}

struct listing { unsigned remaining;bool found;struct uos_entry entry; };
static void list_ram(const char *name,bool directory,size_t bytes,void *context)
{
    struct listing *list=context;
    if (list->found || list->remaining--) { return; }
    size_t i=0;
    while (name[i] && i+1<sizeof(list->entry.name)) { list->entry.name[i]=name[i];++i; }
    list->entry.bytes=bytes;
    list->entry.type=directory ? UOS_DIRECTORY : UOS_FILE;
    list->found=true;
}
static bool list_boot(const struct fat32_entry *entry,void *context)
{
    if (!equals(entry->name,".") && !equals(entry->name,"..")) {
        list_ram(entry->alias,entry->directory,entry->size,context);
    }
    return !((const struct listing *)context)->found;
}
static int64_t stat_file(struct app *p,const char *path,struct uos_entry *out)
{
    const char *fat=boot_path(p,path);
    struct listing list={0};
    if (data_route(p,path)) {
        char relative[RAMFS_PATH_MAX];
        bool directory;
        if (!data_path(p,path,relative) || persist_stat(&data_volume,relative,&directory)!=FS_OK) { return UOS_ENOENT; }
        if (directory) { list_ram("",true,0,&list); }
        else if (persist_list(&data_volume,relative,list_ram,&list)!=FS_OK) { return UOS_ENOENT; }
    } else if (fat) {
        if (equals(fat,"/") || equals(fat,".")) { list_ram("boot",true,0,&list); }
        else {
            struct fat32_entry entry;
            if (fat32_lookup(&boot,fat,&entry)!=FS_OK) { return UOS_ENOENT; }
            list_boot(&entry,&list);
        }
    } else {
        int node;
        if (ramfs_lookup(p->cwd<0 ? 0 : p->cwd,path,&node)!=FS_OK) { return UOS_ENOENT; }
        char canonical[RAMFS_PATH_MAX];
        struct fs_metadata meta;
        if (ramfs_node_path(node,canonical,sizeof(canonical))!=FS_OK ||
            ramfs_metadata(canonical,&meta)!=FS_OK) { return UOS_ENOENT; }
        list_ram("",(meta.mode&FS_MODE_TYPE)==FS_MODE_DIR,(size_t)meta.bytes,&list);
    }
    *out=list.entry;
    return 0;
}

static int64_t open_file(struct app *app,const char *path)
{
    for (unsigned i=0;i<HANDLES;++i) {
        struct file *file=&app->files[i];
        if (file->live) { continue; }
        const char *fat=boot_path(app,path),*bytes;
        file->data=data_route(app,path);file->fat=false;
        if (file->data) {
            struct listing list={0};
            bool directory;
            if (!data_path(app,path,file->path) || persist_stat(&data_volume,file->path,&directory)!=FS_OK ||
                directory || persist_list(&data_volume,file->path,list_ram,&list)!=FS_OK) { return UOS_ENOENT; }
            file->size=(size_t)list.entry.bytes;
        } else if (fat) {
            if (fat32_lookup(&boot,fat,&file->entry)!=FS_OK || file->entry.directory) { return UOS_ENOENT; }
            file->size=file->entry.size;file->fat=true;
        } else {
            int node;
            if (ramfs_lookup(app->cwd<0 ? 0 : app->cwd,path,&node)!=FS_OK ||
                ramfs_node_path(node,file->path,sizeof(file->path))!=FS_OK ||
                ramfs_read(0,file->path,&bytes,&file->size)!=FS_OK) { return UOS_ENOENT; }
            file->fat=false;
        }
        file->offset=0;file->live=true;
        return i+1;
    }
    return UOS_ENOSPC;
}

static int64_t file_read(struct file *file,void *out,size_t capacity)
{
    size_t size=file->size-file->offset,count=0;
    if (size>capacity) { size=capacity; }
    if (!size) { return 0; }
    if (file->data) {
        if (persist_read(&data_volume,file->path,(uint32_t)file->offset,out,size,&count)!=FS_OK) { return UOS_ERROR; }
    } else if (file->fat) {
        if (fat32_read(&boot,&file->entry,(uint32_t)file->offset,out,size,&count)!=FS_OK) { return UOS_ERROR; }
    } else {
        const char *data;
        size_t available;
        if (ramfs_read(0,file->path,&data,&available)!=FS_OK ||
            file->offset>available || size>available-file->offset) { return UOS_ERROR; }
        memcpy(out,data+file->offset,size);count=size;
    }
    file->offset+=count;return (int64_t)count;
}

static int64_t pipe_chain(struct app *,const struct app_args *,unsigned,uint64_t,const struct uos_stdio *,bool);
static int64_t spawn(struct app *p,const struct app_args *args,uint64_t seconds,uint64_t io,uint64_t flags)
{
    if (!app_args_valid(args) || (flags&~(UOS_SPAWN_TERMINAL_IDLE|UOS_SPAWN_INHERIT_STREAMS|UOS_SPAWN_STDOUT_APPEND)) ||
        !seconds || seconds>UOS_SPAWN_TIMEOUT_MAX || p->child || p->streaming || p==&apps[DEPTH-1]) { return UOS_ERROR; }
    if (io) {
        const struct uos_stdio *paths=user_buffer(p,io,sizeof(*paths),USER_R);
        if (!paths) { return UOS_EFAULT; }
        int64_t result=pipe_chain(p,args,1,seconds,paths,(flags&UOS_SPAWN_STDOUT_APPEND)!=0);
        if (result<0) { return result; }
        p->child_status=(int)result;p->child=next_pid++;
        return (int64_t)p->child;
    }
    struct app *child=p+1;
    child->cwd=p->cwd;
    memcpy(child->data_cwd,p->data_cwd,sizeof(child->data_cwd));
    if (!load(child,args)) { release(child);return UOS_ENOENT; }
    uint64_t deadline=rv_time()+seconds*timer_frequency();
    execute(child,deadline<p->deadline ? deadline : p->deadline,NULL);
    p->child_status=child->status;p->child=next_pid++;
    release(child);
    return (int64_t)p->child;
}

static int64_t fork_app(struct app *p,uint64_t *regs)
{
    if (p->child || p->streaming || p==&apps[DEPTH-1]) { return UOS_EBUSY; }
    struct app *child=p+1;
    if (!prepare(child)) { return UOS_ENOSPC; }
    memcpy((void *)(uintptr_t)child->backing,(const void *)(uintptr_t)p->backing,USER_PAGES*RV_PAGE);
    for (unsigned i=0;i<USER_PAGES;++i) {
        if (p->leaf[i]&1) { map_page(child,i,(unsigned)(p->leaf[i]&(USER_R|USER_W|USER_X))); }
    }
    child->args=p->args;child->cwd=p->cwd;child->heap=p->heap;
    memcpy(child->data_cwd,p->data_cwd,sizeof(child->data_cwd));
    memcpy(child->files,p->files,sizeof(child->files));
    uint64_t copy[32];
    memcpy(copy,regs,sizeof(copy));copy[RV_A0]=0;
    child->entry=regs[RV_SEPC];
    execute(child,p->deadline,copy);
    p->child_status=child->status;p->child=next_pid++;
    release(child);
    return (int64_t)p->child;
}

static bool terminated(const char *path,size_t size)
{
    for (size_t i=0;i<size;++i) { if (!path[i]) { return true; } }
    return false;
}

static bool pipeline_runnable(struct app *p)
{
    switch (p->pipe_wait) {
    case PIPE_FINISHED:return false;
    case PIPE_READ_WAIT:return p->reader->used || p->reader->writer_closed;
    case PIPE_WRITE_WAIT:return p->writer->reader_closed || PIPE_BYTES-p->writer->used>=p->write_needed;
    case PIPE_READY:return true;
    }
    return false;
}

static int64_t pipe_chain(struct app *parent,const struct app_args *stages,unsigned count,uint64_t seconds,
                          const struct uos_stdio *io,bool append)
{
    if (!stages) { return UOS_EFAULT; }
    if (pipeline_live || parent->child || !seconds || seconds>UOS_SPAWN_TIMEOUT_MAX) { return UOS_EBUSY; }
    for (unsigned i=0;i<count;++i) { if (!app_args_valid(&stages[i])) { return UOS_ERROR; } }
    if (io && (!terminated(io->input,sizeof(io->input)) || !terminated(io->output,sizeof(io->output)))) {
        return UOS_ERROR;
    }
    char output_path[RAMFS_PATH_MAX],*output=NULL;
    size_t prefix=0;
    if (io && io->output[0]) {
        if (!data_route(parent,io->output) || !data_volume.device.write ||
            !data_path(parent,io->output,output_path)) { return UOS_EACCES; }
        bool directory;
        enum fs_result stat=persist_stat(&data_volume,output_path,&directory);
        if (stat==FS_OK && (!append || directory)) { return UOS_EEXIST; }
        if (stat!=FS_OK && stat!=FS_NOT_FOUND) { return data_error(stat); }
        output=kmalloc(DATA_V5_FILE_BYTES);
        if (!output) { return UOS_ENOMEM; }
        if (stat==FS_OK) {
            enum fs_result read=persist_read(&data_volume,output_path,0,output,DATA_V5_FILE_BYTES,&prefix);
            if (read!=FS_OK) { (void)kfree(output);return data_error(read); }
        }
    }
    pipeline_live=true;
    memset(rings,0,sizeof(rings));
    int64_t status=0;
    unsigned ready=0;
    while (ready<count) {
        struct app *child=&stages_pool[ready];
        child->cwd=parent->cwd;
        memcpy(child->data_cwd,parent->data_cwd,sizeof(child->data_cwd));
        if (!load(child,&stages[ready])) { status=UOS_ENOENT;release(child);break; }
        child->streaming=true;
        child->reader=ready ? &rings[ready-1] : NULL;
        child->writer=ready+1<count ? &rings[ready] : NULL;
        ++ready;
    }
    if (!status && io && io->input[0]) {
        int64_t file=open_file(&stages_pool[0],io->input);
        if (file<0) { status=file; }
        else { stages_pool[0].input_file=(unsigned)file; }
    }
    struct app *last=&stages_pool[count-1];
    last->output=output;last->output_size=prefix;
    if (!status) {
        uint64_t deadline=rv_time()+seconds*timer_frequency();
        if (deadline>parent->deadline) { deadline=parent->deadline; }
        unsigned finished=0;
        while (finished<count && !status) {
            bool progress=false;
            for (unsigned i=0;i<count;++i) {
                struct app *child=&stages_pool[i];
                if (rv_time()>=deadline) { status=124;break; }
                if (!pipeline_runnable(child)) { continue; }
                progress=true;child->pipe_wait=PIPE_READY;
                execute(child,deadline,child->resumed ? child->context : NULL);
                if (child->pipe_wait==PIPE_FINISHED) {
                    ++finished;
                    if (child->output_full) { status=UOS_ENOSPC;break; }
                    if (child->status==124 || child->status==125) { status=child->status;break; }
                }
            }
            if (!progress && !status) { status=UOS_ERROR; }
        }
        if (!status) {
            for (unsigned i=0;i<count;++i) {
                if (stages_pool[i].status) { status=stages_pool[i].status; }
            }
        }
        if (!status && output) {
            status=data_error(persist_write(&data_volume,output_path,output,last->output_size,false));
        }
    }
    for (unsigned i=0;i<ready;++i) { release(&stages_pool[i]); }
    if (ready<count) { last->output=NULL;last->output_size=0; }
    if (output && !kfree(output)) { rv_fail("RV64 redirection buffer release"); }
    pipeline_live=false;
    return status;
}

static int64_t pipeline_syscall(struct app *p,const uint64_t *regs,bool chain)
{
    uint64_t first=regs[RV_A0],count=chain ? regs[RV_A1] : 2,io=regs[RV_A3];
    uint64_t flags=chain ? regs[RV_A3+1] : regs[RV_A7]==UOS_SYS_PIPE_APPEND ? UOS_PIPE_APPEND : 0;
    if (count<2 || count>UOS_PIPE_STAGES || (flags&~(uint64_t)UOS_PIPE_APPEND)) { return UOS_ERROR; }
    const struct uos_stdio *paths=NULL;
    if (io) {
        paths=user_buffer(p,io,sizeof(*paths),USER_R);
        if (!paths) { return UOS_EFAULT; }
    }
    if (first%_Alignof(struct app_args)) { return UOS_EFAULT; }
    if (chain) {
        return pipe_chain(p,user_buffer(p,first,count*sizeof(struct app_args),USER_R),(unsigned)count,regs[RV_A2],
                          paths,(flags&UOS_PIPE_APPEND)!=0);
    }
    uint64_t second=regs[RV_A1];
    if (second%_Alignof(struct app_args)) { return UOS_EFAULT; }
    const struct app_args *a=user_buffer(p,first,sizeof(*a),USER_R),*b=user_buffer(p,second,sizeof(*b),USER_R);
    if (!a || !b) { return UOS_EFAULT; }
    struct app_args stages[2]={*a,*b};
    return pipe_chain(p,stages,2,regs[RV_A2],paths,(flags&UOS_PIPE_APPEND)!=0);
}

static int64_t pipe_write(struct app *p,const char *data,size_t bytes)
{
    struct rv_pipe *pipe=p->writer;
    if (pipe->reader_closed) { return UOS_EPIPE; }
    if (bytes>PIPE_BYTES-pipe->used) {
        p->write_needed=bytes;p->pipe_wait=PIPE_WRITE_WAIT;return UOS_EAGAIN;
    }
    unsigned at=(pipe->head+pipe->used)%PIPE_BYTES;
    size_t first=bytes<PIPE_BYTES-at ? bytes : PIPE_BYTES-at;
    memcpy(pipe->bytes+at,data,first);
    if (bytes>first) { memcpy(pipe->bytes,data+first,bytes-first); }
    pipe->used+=(unsigned)bytes;
    return (int64_t)bytes;
}

static int64_t pipe_read(struct app *p,char *out,size_t bytes)
{
    struct rv_pipe *pipe=p->reader;
    if (!pipe->used) {
        if (pipe->writer_closed) { return 0; }
        p->pipe_wait=PIPE_READ_WAIT;return UOS_EAGAIN;
    }
    if (bytes>pipe->used) { bytes=pipe->used; }
    size_t first=bytes<PIPE_BYTES-pipe->head ? bytes : PIPE_BYTES-pipe->head;
    memcpy(out,pipe->bytes+pipe->head,first);
    if (bytes>first) { memcpy(out+first,pipe->bytes,bytes-first); }
    pipe->head=(pipe->head+(unsigned)bytes)%PIPE_BYTES;
    pipe->used-=(unsigned)bytes;
    return (int64_t)bytes;
}

static int64_t syscall(struct app *p,uint64_t *regs)
{
    uint64_t a=regs[RV_A0],b=regs[RV_A1],c=regs[RV_A2],d=regs[RV_A3],call=regs[RV_A7];
    char path[RAMFS_PATH_MAX];
    switch (call) {
    case UOS_SYS_WRITE: {
        const char *text=b<=4096 ? user_buffer(p,a,(size_t)b,USER_R) : NULL;
        if (!text) { return UOS_EFAULT; }
        if (p->writer) { return pipe_write(p,text,(size_t)b); }
        if (p->output) {
            if (b>DATA_V5_FILE_BYTES-p->output_size) { p->output_full=true;return UOS_ENOSPC; }
            memcpy(p->output+p->output_size,text,(size_t)b);
            p->output_size+=(size_t)b;return (int64_t)b;
        }
        rv_write(text,(size_t)b);return (int64_t)b;
    }
    case UOS_SYS_STDIN: {
        if (b>512) { return UOS_ERROR; }
        if ((!p->reader && !p->input_file) || !b) { return 0; }
        char *out=user_buffer(p,a,(size_t)b,USER_W);
        if (!out) { return UOS_EFAULT; }
        return p->reader ? pipe_read(p,out,(size_t)b) : file_read(&p->files[p->input_file-1],out,(size_t)b);
    }
    case UOS_SYS_PIPE_RUN:case UOS_SYS_PIPE_APPEND:return pipeline_syscall(p,regs,false);
    case UOS_SYS_PIPE_CHAIN:return pipeline_syscall(p,regs,true);
    case UOS_SYS_UDP_OPEN: {
        const void *from=user_buffer(p,a,sizeof(struct uos_udp_peer),USER_R);
        if (!from) { return UOS_EFAULT; }
        struct uos_udp_peer peer;
        memcpy(&peer,from,sizeof(peer));
        return udp_open((uintptr_t)p,&peer);
    }
    case UOS_SYS_UDP_SEND: {
        if (c>UOS_UDP_MAX_BYTES) { return UOS_EMSGSIZE; }
        const void *data=c ? user_buffer(p,b,(size_t)c,USER_R) : NULL;
        if (c && !data) { return UOS_EFAULT; }
        int64_t bytes=udp_send((uintptr_t)p,a,data,(size_t)c,rv_time()/(timer_frequency()/1000));
        if (bytes>=0) { rv_net_poll(); }
        return bytes;
    }
    case UOS_SYS_UDP_RECV: {
        if (c>UOS_UDP_MAX_BYTES || d>UOS_UDP_MAX_WAIT_MS) { return UOS_ERROR; }
        void *data=c ? user_buffer(p,b,(size_t)c,USER_W) : NULL;
        if (c && !data) { return UOS_EFAULT; }
        uint64_t end=rv_time()+d*(timer_frequency()/1000);
        if (end>p->deadline) { end=p->deadline; }
        for (;;) {
            rv_net_poll();
            int64_t bytes=udp_recv((uintptr_t)p,a,data,(size_t)c);
            if (bytes!=UOS_EAGAIN || !d) { return bytes; }
            if (rv_time()>=end) { return UOS_ETIMEDOUT; }
        }
    }
    case UOS_SYS_UDP_CLOSE:return udp_close((uintptr_t)p,a);
    case UOS_SYS_TIME_MS:return (int64_t)(rv_time()/(timer_frequency()/1000));
    case UOS_SYS_TIME_US:return (int64_t)(rv_time()/(timer_frequency()/1000000));
    case UOS_SYS_ARGC:return p->args.count;
    case UOS_SYS_ARG: {
        if (a>=p->args.count) { return UOS_ERROR; }
        const char *arg=p->args.bytes+p->args.offset[a];
        size_t len=0;
        while (arg[len]) { ++len; }
        void *out=c>len ? user_buffer(p,b,len+1,USER_W) : NULL;
        if (!out) { return UOS_EFAULT; }
        memcpy(out,arg,len+1);return (int64_t)len;
    }
    case UOS_SYS_GETCWD: {
        if (p->cwd==BOOT_CWD) { memcpy(path,"/boot",6); }
        else if (p->cwd==DATA_CWD) {
            memcpy(path,"/data",6);
            if (!equals(p->data_cwd,"/")) { memcpy(path+5,p->data_cwd,text_length(p->data_cwd)+1); }
        }
        else if (ramfs_pwd(p->cwd,path,sizeof(path))!=FS_OK) { return UOS_ERROR; }
        size_t length=0;
        while (path[length]) { ++length; }
        void *out=b>length ? user_buffer(p,a,length+1,USER_W) : NULL;
        if (!out) { return UOS_EFAULT; }
        memcpy(out,path,length+1);return (int64_t)length;
    }
    case UOS_SYS_READLINE:case UOS_SYS_READLINE_EDIT: {
        if (p->reader || p->input_file) { return UOS_EOF; }
        char *out=b && b<=4096 ? user_buffer(p,a,(size_t)b,USER_W) : NULL;
        return out ? read_line(p,out,(size_t)b) : UOS_EFAULT;
    }
    case UOS_SYS_READKEY: {
        if (a>UOS_KEY_TIMEOUT_MAX_MS) { return UOS_ERROR; }
        if (p->reader || p->input_file) { return UOS_EAGAIN; }
        uint64_t end=rv_time()+a*(timer_frequency()/1000);
        if (end>p->deadline) { end=p->deadline; }
        for (;;) {
            rv_net_poll();
            unsigned char key=0;
            if (rv_console_poll(&key)) { return key; }
            if (rv_time()>=p->deadline) { return UOS_EINTR; }
            if (!a) { return UOS_EAGAIN; }
            if (rv_time()>=end) { return UOS_ETIMEDOUT; }
        }
    }
    case UOS_SYS_TERMINAL:
        if (a==UOS_TERMINAL_GET_MODE) { return UOS_TTY_DEFAULT; }
        if (a==UOS_TERMINAL_SET_MODE) { return 0; }
        return UOS_ENOTTY;
    case UOS_SYS_NUMBERED_FD: {
        enum { RV_HV_FD=3 };
        if (a==UOS_NFD_OPEN) {
            if ((d&~(uint64_t)(UOS_READ|UOS_WRITE|UOS_CLOEXEC)) || !path_copy(p,b,c,path)) { return UOS_ERROR; }
            if (!equals(path,"/dev/ourhv")) { return UOS_ENOENT; }
            if (!rv_hv_available()) { return UOS_ERROR; }
            if (p->hv_fd) { return UOS_EBUSY; }
            p->hv_fd=true;
            return RV_HV_FD;
        }
        if (a==UOS_NFD_CLOSE) {
            if (b!=RV_HV_FD || !p->hv_fd) { return UOS_EBADF; }
            p->hv_fd=false;
            rv_hv_owner_close((uintptr_t)p);
            return 0;
        }
        if (a==UOS_NFD_IOCTL) {
            uint64_t size=regs[RV_A3+1];
            if (b!=RV_HV_FD || !p->hv_fd) { return UOS_EBADF; }
            void *buf=size ? user_buffer(p,d,(size_t)size,USER_R|USER_W) : NULL;
            if (!buf) { return UOS_EFAULT; }
            uint8_t copy[424];
            if (size>sizeof(copy)) { return UOS_ERROR; }
            memcpy(copy,buf,(size_t)size);
            set_deadline(UINT64_MAX);
            int64_t r=rv_hv_ioctl((uintptr_t)p,(unsigned)c,copy,(size_t)size);
            set_deadline(p->deadline);
            if (!r) { memcpy(buf,copy,(size_t)size); }
            return r;
        }
        return UOS_ERROR;
    }
    case UOS_SYS_ALLOC_PAGES:
        if (a!=1 || p->heap) { return UOS_ENOSPC; }
        p->heap=true;map_page(p,USER_PAGES-1,USER_R|USER_W);
        rv_satp(address_space(p));return USER_TOP;
    case UOS_SYS_FREE_PAGES:
        if (a!=USER_TOP || !p->heap) { return UOS_ERROR; }
        memset((void *)(uintptr_t)(p->backing+(USER_PAGES-1)*RV_PAGE),0,RV_PAGE);
        p->leaf[USER_PAGES-1]=0;p->heap=false;rv_satp(address_space(p));return 0;
    case UOS_SYS_SPAWN:case UOS_SYS_SPAWN_EX:case UOS_SYS_SPAWN_IO:case UOS_SYS_SPAWN_APPEND:
        if (a%_Alignof(struct app_args)) { return UOS_EFAULT; }
        return spawn(p,user_buffer(p,a,sizeof(struct app_args),USER_R),b,
                     call==UOS_SYS_SPAWN ? 0 : c,call==UOS_SYS_SPAWN_EX ? d :
                     call==UOS_SYS_SPAWN_APPEND ? UOS_SPAWN_STDOUT_APPEND : 0);
    case UOS_SYS_FORK:return fork_app(p,regs);
    case UOS_SYS_WAIT:
        if (!a || a!=p->child) { return UOS_ERROR; }
        p->child=0;return p->child_status;
    case UOS_SYS_ENV_GET: {
        if (b!=4) { return UOS_ENOENT; }
        const char *name=user_buffer(p,a,4,USER_R);
        if (!name) { return UOS_EFAULT; }
        if (name[0]!='P' || name[1]!='A' || name[2]!='T' || name[3]!='H') { return UOS_ENOENT; }
        static const char search[]="/boot";
        if (d<sizeof(search)) { return UOS_ENOSPC; }
        char *out=user_buffer(p,c,sizeof(search),USER_W);
        if (!out) { return UOS_EFAULT; }
        memcpy(out,search,sizeof(search));return sizeof(search)-1;
    }
    case UOS_SYS_STAT:case UOS_SYS_READDIR: {
        bool stat=call==UOS_SYS_STAT;
        uint64_t address=stat ? c : d;
        if (address%_Alignof(struct uos_entry)) { return UOS_EFAULT; }
        struct uos_entry *entry=user_buffer(p,address,sizeof(*entry),USER_W);
        if (!entry || !path_copy(p,a,b,path)) { return UOS_EFAULT; }
        if (stat) { return stat_file(p,path,entry); }
        if (c>=UOS_DIRECTORY_ENTRIES) { return UOS_ERROR; }
        struct listing list={.remaining=(unsigned)c};
        const char *fat=boot_path(p,path);
        char relative[RAMFS_PATH_MAX];
        bool data=data_route(p,path);
        if (data && !data_path(p,path,relative)) { return UOS_ERROR; }
        enum fs_result r=data ? persist_list(&data_volume,relative,list_ram,&list) :
            fat ? fat32_list(&boot,fat,list_boot,&list) :
            ramfs_list(p->cwd<0 ? 0 : p->cwd,path,list_ram,&list);
        if (r!=FS_OK) { return UOS_ENOENT; }
        if (list.found) { *entry=list.entry; }
        return list.found;
    }
    case UOS_SYS_CHDIR:
        if (!path_copy(p,a,b,path)) { return UOS_EFAULT; }
        if (equals(path,"/boot") || equals(path,"/boot/")) { p->cwd=BOOT_CWD;return 0; }
        if ((p->cwd==BOOT_CWD || (p->cwd==DATA_CWD && equals(p->data_cwd,"/"))) && equals(path,"..")) {
            p->cwd=0;return 0;
        }
        if (data_route(p,path)) {
            bool directory;
            char relative[RAMFS_PATH_MAX];
            if (!data_path(p,path,relative) || text_length(relative)>=sizeof(path)-5 ||
                persist_stat(&data_volume,relative,&directory)!=FS_OK || !directory) { return UOS_ENOENT; }
            memcpy(p->data_cwd,relative,text_length(relative)+1);p->cwd=DATA_CWD;
            return 0;
        }
        return ramfs_chdir(p->cwd<0 ? 0 : p->cwd,path,&p->cwd)==FS_OK ? 0 : UOS_ENOENT;
    case UOS_SYS_OPEN:
        if (c!=UOS_READ) { return UOS_EACCES; }
        return path_copy(p,a,b,path) ? open_file(p,path) : UOS_EFAULT;
    case UOS_SYS_CLOSE:
        if (!a || a>HANDLES || !p->files[a-1].live) { return UOS_EBADF; }
        p->files[a-1].live=false;return 0;
    case UOS_SYS_READ: {
        if (!a || a>HANDLES || !p->files[a-1].live) { return UOS_EBADF; }
        void *out=c<=4096 ? user_buffer(p,b,(size_t)c,USER_W) : NULL;
        if (!out) { return UOS_EFAULT; }
        return file_read(&p->files[a-1],out,(size_t)c);
    }
    case UOS_SYS_SYNC:return data_volume.ready ? data_error(persist_sync(&data_volume)) : 0;
    case UOS_SYS_REPLACE:case UOS_SYS_MKDIR:case UOS_SYS_REMOVE:case UOS_SYS_RENAME: {
        if (!path_copy(p,a,b,path)) { return UOS_EFAULT; }
        if (!data_route(p,path) || !data_volume.device.write) { return UOS_EACCES; }
        char relative[RAMFS_PATH_MAX];
        if (!data_path(p,path,relative)) { return UOS_ERROR; }
        if (call==UOS_SYS_MKDIR) { return data_error(persist_mkdir(&data_volume,relative)); }
        if (call==UOS_SYS_REMOVE) { return data_error(persist_remove(&data_volume,relative,c!=0)); }
        if (call==UOS_SYS_RENAME) {
            char other[RAMFS_PATH_MAX],target[RAMFS_PATH_MAX];
            if (!path_copy(p,c,d,other)) { return UOS_EFAULT; }
            if (!data_route(p,other)) { return UOS_EXDEV; }
            if (!data_path(p,other,target)) { return UOS_ERROR; }
            return data_error(persist_rename(&data_volume,relative,target));
        }
        const char *bytes=d<=DATA_V5_FILE_BYTES ? user_buffer(p,c,(size_t)d,USER_R) : NULL;
        if (!bytes && d) { return UOS_EFAULT; }
        enum fs_result r=persist_write(&data_volume,relative,bytes,(size_t)d,false);
        return r==FS_OK ? (int64_t)d : data_error(r);
    }
    default:return UOS_ERROR;
    }
}

unsigned rv_runtime_trap(uint64_t *regs,uint64_t cause)
{
    struct app *p=running;
    if (cause==(UINT64_C(1)<<63|5)) {
        if (!p->streaming || rv_time()>=p->deadline) { return finish(p,124); }
    } else {
        if (cause!=8) { rv_print("RV64: user exception\n");return finish(p,125); }
        if (regs[RV_A7]==UOS_SYS_EXIT) { return finish(p,(int)(regs[RV_A0]&255)); }
        regs[RV_SEPC]+=4;
        int64_t result=syscall(p,regs);
        if (p->pipe_wait==PIPE_READY) {
            regs[RV_A0]=(uint64_t)result;return 0;
        }
        regs[RV_SEPC]-=4;
    }
    memcpy(p->context,regs,sizeof(p->context));
    p->entry=regs[RV_SEPC];p->resumed=true;
    rv_satp(rv_kernel_satp);
    return 1;
}
void rv_runtime_boot(const uint64_t *kernel_root,uintptr_t dtb)
{
    struct block_device device;
    if (!platform_storage_attach(&device,dtb)) { rv_print("RV64: no VirtIO block boot disk\n");return; }
    if (fat32_mount(&boot,&device)!=FS_OK) { rv_fail("RV64 FAT32 boot volume"); }
    rv_print("PASS: RV64 VirtIO block mounted read-only FAT32 /boot\n");
    struct memory_map map={.ram={{RV_ARENA,RV_ARENA_BYTES}},.ram_count=1};
    uint64_t work;
    if (!memory_claim_pmm(&map,&work) ||
        !pages_init(&map,(void *)(uintptr_t)work,memory_pmm_workspace_bytes(&map)) ||
        !heap_init() || ramfs_init("qemu-rv64")!=FS_OK) { rv_fail("RV64 shared PMM, heap or RAMFS"); }
    rv_print("PASS: RV64 shared buddy PMM, slab heap and RAMFS initialized\n");
    enum fs_result mounted=persist_mount(&data_volume,&device);
    if (mounted==FS_OK) {
        rv_print("RV64 persistent /data: writable\n");
    } else if (mounted!=FS_UNSUPPORTED) { rv_print("RV64 persistent /data unavailable\n"); }
    (void)rv_net_start();
    struct page_stats before=pages_stats();
    struct heap_stats heap_before=heap_get_stats();
    struct app_args args;
    shared_root=kernel_root;owner_hart=rv_hart();
    if (!app_args_parse("/boot/SHELL.ELF",&args) || !load(apps,&args)) { rv_fail("RV64 load SHELL.ELF"); }
    execute(apps,UINT64_MAX,NULL);
    int result=apps[0].status;
    release(apps);
    if (result || udp_open_count() || pages_stats().free_pages!=before.free_pages ||
        heap_get_stats().objects!=heap_before.objects || !heap_check() ||
        (data_volume.ready && device.write && persist_sync(&data_volume)!=FS_OK) ||
        platform_storage_quiesce()!=BLOCK_OK) { rv_fail("RV64 shell exit or resource cleanup"); }
    if (!rv_net_stop()) { rv_fail("RV64 network shutdown"); }
    rv_print("PASS: RV64 native shell exited and restored allocator baseline\n");
}
